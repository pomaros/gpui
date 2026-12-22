//! Path coverage on the CPU.
//!
//! GPUI hands a path to its renderer as tiles: rectangles of the window,
//! each with a backdrop winding and the list of the monotone curves near it
//! (`gpui::path_winding`). This module computes the coverage of one pixel of
//! a tile, the same way the `fs_path_tile` fragment shader of `gpui_renderer_wgpu`
//! does, so the CPU renderer and the GPU renderer fill the same pixels.
//!
//! Pure Rust, no OS dependency: unit-tested on the host.

use gpui::{PaintedPath, PathCurve, PathPaint, PathTile, Point};

/// One painted path unpacked into the three arrays the renderers consume.
/// The vectors are reused from one path to the next.
#[derive(Default)]
pub(crate) struct PathGeometry {
    paints: Vec<PathPaint>,
    pub curves: Vec<PathCurve>,
    pub tiles: Vec<PathTile>,
}

impl PathGeometry {
    /// Replaces the content with `path`'s and returns its paint.
    pub fn load(&mut self, path: &PaintedPath) -> PathPaint {
        self.paints.clear();
        self.curves.clear();
        self.tiles.clear();
        path.append_to(&mut self.paints, &mut self.curves, &mut self.tiles);
        self.paints[0]
    }

    /// The curves `tile` lists, ordered by their left edge.
    pub fn curves_of(&self, tile: &PathTile) -> &[PathCurve] {
        let start = tile.curve_start as usize;
        &self.curves[start..start + tile.curve_count as usize]
    }
}

/// The first and one-past-last pixel whose centre lies in `[low, high)`,
/// which is the set of pixels a GPU rasterizes for that edge pair.
pub(crate) fn pixel_span(low: f32, high: f32) -> (i32, i32) {
    ((low - 0.5).ceil() as i32, (high - 0.5).ceil() as i32)
}

/// Coverage, in 0..=1, of the pixel centred on `center` inside `tile`.
pub(crate) fn coverage(
    tile: &PathTile,
    curves: &[PathCurve],
    even_odd: bool,
    center: Point<f32>,
) -> f32 {
    // A tile is trimmed to the pixels its path fills, except near its
    // curves: away from all of them the pixel is fully covered. A tile
    // without curves has an empty box and takes this branch everywhere.
    if center.x < tile.curves_top_left.x
        || center.y < tile.curves_top_left.y
        || center.x > tile.curves_bottom_right.x
        || center.y > tile.curves_bottom_right.y
    {
        return 1.0;
    }

    let mut winding = Rays::splat(tile.backdrop as f32);
    let mut weight = Rays::splat(0.0);
    for curve in curves {
        if curve.p0.x.min(curve.p1.x) >= center.x + 0.5 {
            break;
        }
        if curve.p0.y < center.y + 0.5 {
            add_curve_winding(curve, center, &mut winding, &mut weight);
            correct_for_endpoint(curve.p0, curve.sign, tile.reference, center, &mut winding);
            correct_for_endpoint(curve.p1, -curve.sign, tile.reference, center, &mut winding);
        }
    }

    // Each ray's winding is weighted by how close its nearest crossing is
    // to the pixel centre (Slug's technique).
    let blended = (winding.left * weight.left + winding.up * weight.up).abs()
        / (weight.left + weight.up).max(1.0 / 65536.0);
    let coverage = blended.max(winding.left.abs().min(winding.up.abs()));
    if even_odd {
        1.0 - (1.0 - (coverage * 0.5).fract() * 2.0).abs()
    } else {
        saturate(coverage)
    }
}

/// A value along the pixel's leftward ray and along its upward ray.
#[derive(Clone, Copy)]
struct Rays {
    left: f32,
    up: f32,
}

impl Rays {
    fn splat(value: f32) -> Self {
        Self { left: value, up: value }
    }
}

fn saturate(value: f32) -> f32 {
    value.clamp(0.0, 1.0)
}

/// Solves a*t^2 + b*t + c = 0 for the root in [0, 1] on a monotone piece.
fn monotone_quadratic_root(a: f32, b: f32, c: f32, direction: f32) -> f32 {
    let discriminant = (b * b - 4.0 * a * c).max(0.0);
    let denominator = b + direction * discriminant.sqrt();
    if denominator == 0.0 {
        return 0.0;
    }
    saturate(-2.0 * c / denominator)
}

// Coverage estimate adapted from https://github.com/EricLengyel/Slug/blob/be3c13eb7d63f9e8aa5c583e42d92c374cb91d98/SlugPixelShader.hlsl
// Copyright (c) 2017 Eric Lengyel.
// Licensed under the MIT license.

/// Accumulates the curve's winding along the pixel's leftward and upward
/// rays. A crossing within half a pixel of the centre counts fractionally.
fn add_curve_winding(curve: &PathCurve, center: Point<f32>, winding: &mut Rays, weight: &mut Rays) {
    let min_x = curve.p0.x.min(curve.p1.x);
    let max_x = curve.p0.x.max(curve.p1.x);

    if curve.p0.y <= center.y && center.y < curve.p1.y {
        if max_x <= center.x - 0.5 {
            winding.left += curve.sign;
        } else {
            let t = monotone_quadratic_root(curve.a.y, curve.b.y, curve.p0.y - center.y, 1.0);
            let x = (curve.a.x * t + curve.b.x) * t + curve.p0.x;
            let distance = center.x - x;
            winding.left += curve.sign * saturate(distance + 0.5);
            weight.left = weight.left.max(saturate(1.0 - 2.0 * distance.abs()));
        }
    }

    if min_x <= center.x && center.x < max_x {
        let direction = if curve.p1.x > curve.p0.x { 1.0 } else { -1.0 };
        if curve.p1.y <= center.y - 0.5 {
            winding.up -= curve.sign * direction;
        } else if curve.p0.y < center.y + 0.5 {
            let t = monotone_quadratic_root(curve.a.x, curve.b.x, curve.p0.x - center.x, direction);
            let y = (curve.a.y * t + curve.b.y) * t + curve.p0.y;
            let distance = center.y - y;
            winding.up -= curve.sign * direction * saturate(distance + 0.5);
            weight.up = weight.up.max(saturate(1.0 - 2.0 * distance.abs()));
        }
    }
}

/// The backdrop is the winding of the unlisted curves along a leftward ray
/// from the tile's reference corner. Paths are closed, so a chain of
/// unlisted curves can only begin or end where a listed curve does: the
/// winding at the pixel follows from the backdrop by correcting it for each
/// listed endpoint lying between that ray and the pixel.
fn correct_for_endpoint(
    endpoint: Point<f32>,
    step: f32,
    reference: Point<f32>,
    center: Point<f32>,
    winding: &mut Rays,
) {
    if endpoint.x <= reference.x {
        let below_center = (endpoint.y <= center.y) as u8 as f32;
        let below_reference = (endpoint.y <= reference.y) as u8 as f32;
        winding.left -= step * (below_center - below_reference);
    }
    if endpoint.y <= reference.y && endpoint.x <= center.x {
        winding.up += step;
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use gpui::{Background, Bounds, ContentMask, Hsla, PathBuilder, Pixels, point, px, size};

    const SIZE: usize = 64;

    /// Coverage of every pixel of a `SIZE`×`SIZE` window for the filled
    /// polygon `points`, at the given display scale.
    fn rasterize(points: &[(f32, f32)], scale: f32) -> Vec<f32> {
        let mut builder = PathBuilder::fill();
        let points: Vec<Point<Pixels>> = points.iter().map(|&(x, y)| point(px(x), px(y))).collect();
        builder.add_polygon(&points, true);
        let path = builder.build().expect("polygon builds");
        let mask = ContentMask {
            bounds: Bounds {
                origin: point(px(0.0), px(0.0)),
                size: size(px(SIZE as f32), px(SIZE as f32)),
            },
        };
        let painted = PaintedPath::new(path, scale, mask, Background::from(Hsla::black()));

        let mut geometry = PathGeometry::default();
        let paint = geometry.load(&painted);
        let mut out = vec![0.0f32; SIZE * SIZE];
        for tile in &geometry.tiles {
            let (x0, x1) = pixel_span(tile.top_left.x, tile.bottom_right.x);
            let (y0, y1) = pixel_span(tile.top_left.y, tile.bottom_right.y);
            for y in y0.max(0)..y1.min(SIZE as i32) {
                for x in x0.max(0)..x1.min(SIZE as i32) {
                    let center = point(x as f32 + 0.5, y as f32 + 0.5);
                    let slot = &mut out[y as usize * SIZE + x as usize];
                    assert_eq!(*slot, 0.0, "pixel ({x}, {y}) belongs to two tiles");
                    *slot = coverage(tile, geometry.curves_of(tile), paint.even_odd.as_bool(), center);
                }
            }
        }
        out
    }

    fn area(coverage: &[f32]) -> f32 {
        coverage.iter().sum()
    }

    #[test]
    fn pixel_aligned_rectangle_is_exact() {
        let coverage = rasterize(&[(8.0, 10.0), (40.0, 10.0), (40.0, 30.0), (8.0, 30.0)], 1.0);
        for y in 0..SIZE {
            for x in 0..SIZE {
                let expected = if (8..40).contains(&x) && (10..30).contains(&y) { 1.0 } else { 0.0 };
                assert_eq!(coverage[y * SIZE + x], expected, "pixel ({x}, {y})");
            }
        }
    }

    #[test]
    fn half_covered_edge_pixels() {
        let coverage = rasterize(&[(8.5, 10.0), (40.0, 10.0), (40.0, 30.5), (8.5, 30.5)], 1.0);
        let at = |x: usize, y: usize| coverage[y * SIZE + x];
        assert!((at(8, 20) - 0.5).abs() < 1e-3, "left edge: {}", at(8, 20));
        assert!((at(20, 30) - 0.5).abs() < 1e-3, "bottom edge: {}", at(20, 30));
        assert_eq!(at(20, 20), 1.0);
        assert_eq!(at(7, 20), 0.0);
        assert_eq!(at(20, 31), 0.0);
    }

    #[test]
    fn triangle_area_matches_geometry() {
        // Half of a 40×40 square: 800 pixels.
        let coverage = rasterize(&[(10.0, 10.0), (50.0, 10.0), (10.0, 50.0)], 1.0);
        assert!((area(&coverage) - 800.0).abs() < 2.0, "area {}", area(&coverage));
        let at = |x: usize, y: usize| coverage[y * SIZE + x];
        assert_eq!(at(12, 12), 1.0);
        assert_eq!(at(48, 48), 0.0);
        // The diagonal runs through pixel centres: half covered.
        assert!((at(30, 29) - 0.5).abs() < 0.1, "diagonal: {}", at(30, 29));
    }

    #[test]
    fn display_scale_scales_the_area() {
        let coverage = rasterize(&[(4.0, 4.0), (24.0, 4.0), (24.0, 14.0), (4.0, 14.0)], 2.0);
        assert!((area(&coverage) - 800.0).abs() < 1e-2, "area {}", area(&coverage));
    }

    #[test]
    fn large_shape_keeps_its_interior() {
        // Wide enough for the binner to emit interior tiles without curves.
        let coverage = rasterize(&[(1.0, 1.0), (63.0, 1.0), (63.0, 63.0), (1.0, 63.0)], 1.0);
        assert!((area(&coverage) - 62.0 * 62.0).abs() < 1e-2, "area {}", area(&coverage));
    }
}
