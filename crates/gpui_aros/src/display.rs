//! The single synthetic AROS display.

use anyhow::Result;
use std::time::Duration;

use gpui::{Bounds, DisplayId, Pixels, PlatformDisplay, Point, Size, px};
use uuid::Uuid;

use crate::glue;

// Stable identifier for the one display we report.
const AROS_DISPLAY_UUID: Uuid = Uuid::from_u128(0xa2050d15_91a4_0000_0000_000000000001);

#[derive(Debug)]
pub(crate) struct ArosDisplay {
    id: DisplayId,
    refresh: Duration,
}

impl ArosDisplay {
    /// `refresh` is the frame clock's period (frame_clock::refresh_period).
    pub(crate) fn new(refresh: Duration) -> Self {
        Self {
            id: DisplayId::new(1),
            refresh,
        }
    }
}

impl PlatformDisplay for ArosDisplay {
    fn id(&self) -> DisplayId {
        self.id
    }

    /// The period the frame clock ticks at: exec's VBlank frequency (see
    /// frame_clock.rs), the rate the system drives its displays at.
    fn refresh_interval(&self) -> Option<Duration> {
        Some(self.refresh)
    }

    fn uuid(&self) -> Result<Uuid> {
        Ok(AROS_DISPLAY_UUID)
    }

    /// The public screen in logical pixels, read each time: its mode and its
    /// scale can change while the program runs.
    fn bounds(&self) -> Bounds<Pixels> {
        let (mut w, mut h) = (0i32, 0i32);
        // SAFETY: gpa_screen_size writes both out-params or returns nonzero.
        let ok = unsafe { glue::gpa_screen_size(&mut w, &mut h) } == 0;
        let (width, height) = if ok && w > 0 && h > 0 {
            // SAFETY: FFI; reads the public screen's scale.
            let scale = unsafe { glue::gpa_screen_scale() }.max(100) as f32 / 100.0;
            (w as f32 / scale, h as f32 / scale)
        } else {
            (1280.0, 800.0)
        };
        Bounds {
            origin: Point::default(),
            size: Size {
                width: px(width),
                height: px(height),
            },
        }
    }
}
