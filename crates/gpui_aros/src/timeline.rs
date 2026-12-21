// SPDX-License-Identifier: MIT
// Copyright (c) 2026 John Knipper

//! The GUI pipeline timeline: when an input event happened, when the run
//! loop parked and woke, when GPUI dispatched the event, built and drew the
//! frame, and when the GPU took, finished and presented it. Each stage is a
//! timestamped mark in a ring buffer on the clock of the kernel's StallTrace
//! (CNTVCT in microseconds on AArch64), so that a capture of both lines up:
//! `analyze.py --gui` puts the marks on the GUI task's track beside the
//! scheduler's wakes and dispatches of the same task.
//!
//! Off unless the program starts with `GPUI_AROS_TIMELINE=<file>`. A writer
//! thread appends the new marks to the file every second, so that a session
//! that freezes leaves its last second on disk; the ring itself, found by
//! its magic or by the address logged at start, holds the marks a writer
//! could not save.

// Only the AROS shell records; the host build compiles the ring for its tests.
#![cfg_attr(not(target_os = "aros"), allow(dead_code))]

use std::fs::File;
use std::io::{BufWriter, Write};
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::Duration;

/// Marks the ring keeps: about half a minute of a busy editor.
pub(crate) const CAPACITY: usize = 1 << 15;
const FORMAT: u32 = 1;

/// One stage of the pipeline. Begin/end pairs bracket an interval.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u32)]
pub(crate) enum Stage {
    /// The run loop parks; arg = the time to the next refresh tick in ms,
    /// rounded up, or `u32::MAX` when the frame clock is paused.
    Park = 1,
    /// The run loop woke; arg = the signals it received (0 = timeout).
    Wake = 2,
    /// An input event happened (input.device time); arg = the event kind.
    Input = 3,
    DispatchBegin = 4,
    DispatchEnd = 5,
    /// GPUI's request-frame callback: layout, prepaint and paint; arg = 0
    /// on a refresh tick, 1 for a key press drawn before the tick.
    FrameBegin = 6,
    FrameEnd = 7,
    /// The platform's draw of the scene, renderer included.
    DrawBegin = 8,
    DrawEnd = 9,
    /// GPU path: the surface texture was acquired; arg = frame sequence.
    Acquired = 10,
    /// GPU path: commands submitted; arg = frame sequence.
    Submitted = 11,
    /// GPU path: the GPU finished the frame; arg = frame sequence.
    GpuDone = 12,
    /// GPU path: queued for presentation; CPU path: the blit began.
    PresentBegin = 13,
    /// CPU path: the blit ended.
    PresentEnd = 14,
    /// A refresh tick of the frame clock; arg = the refreshes skipped
    /// before it because the previous frames ran late.
    Tick = 15,
}

impl Stage {
    pub(crate) fn name(self) -> &'static str {
        match self {
            Stage::Park => "park",
            Stage::Wake => "wake",
            Stage::Input => "input",
            Stage::DispatchBegin => "dispatch_begin",
            Stage::DispatchEnd => "dispatch_end",
            Stage::FrameBegin => "frame_begin",
            Stage::FrameEnd => "frame_end",
            Stage::DrawBegin => "draw_begin",
            Stage::DrawEnd => "draw_end",
            Stage::Acquired => "acquired",
            Stage::Submitted => "submitted",
            Stage::GpuDone => "gpu_done",
            Stage::PresentBegin => "present_begin",
            Stage::PresentEnd => "present_end",
            Stage::Tick => "tick",
        }
    }

    fn from_u32(v: u32) -> Option<Stage> {
        const ALL: [Stage; 15] = [
            Stage::Park,
            Stage::Wake,
            Stage::Input,
            Stage::DispatchBegin,
            Stage::DispatchEnd,
            Stage::FrameBegin,
            Stage::FrameEnd,
            Stage::DrawBegin,
            Stage::DrawEnd,
            Stage::Acquired,
            Stage::Submitted,
            Stage::GpuDone,
            Stage::PresentBegin,
            Stage::PresentEnd,
            Stage::Tick,
        ];
        ALL.into_iter().find(|s| *s as u32 == v)
    }
}

/// One mark. `seq` is the mark's index plus one, stored last: a reader that
/// finds the index it expects before and after copying the fields has a
/// whole mark.
#[repr(C)]
struct Mark {
    seq: AtomicU64,
    us: AtomicU64,
    stage: AtomicU32,
    arg: AtomicU32,
}

/// The ring as it lies in memory, for a reader without the program (a
/// hypervisor memory dump): the magic, then the header fields, then
/// `capacity` marks of `mark_size` bytes.
#[repr(C)]
struct Ring {
    magic: [u8; 8],
    format: u32,
    clock: u32,
    task: u32,
    capacity: u32,
    mark_size: u32,
    reserved: u32,
    next: AtomicU64,
    marks: [Mark; CAPACITY],
}

struct Writer {
    out: BufWriter<File>,
    /// Index of the first mark not yet written.
    written: u64,
    lost: u64,
}

struct Timeline {
    ring: &'static Ring,
    writer: Mutex<Writer>,
    finished: AtomicBool,
}

static TIMELINE: OnceLock<Option<Timeline>> = OnceLock::new();
static WRITER: Mutex<Option<std::thread::JoinHandle<()>>> = Mutex::new(None);

/// 1 when [`now_us`] reads the AArch64 virtual counter, the clock of the
/// kernel's StallTrace; 0 for a monotonic clock of the program's own.
pub(crate) const CLOCK: u32 = if cfg!(target_arch = "aarch64") { 1 } else { 0 };

/// Microseconds on the timeline's clock.
pub(crate) fn now_us() -> u64 {
    #[cfg(target_arch = "aarch64")]
    {
        let ticks: u64;
        let hz: u64;
        // SAFETY: both registers are readable at EL0 (the AROS kernel and
        // macOS set CNTKCTL_EL1.EL0VCTEN); reading them has no side effect.
        unsafe {
            std::arch::asm!("mrs {0}, cntvct_el0", "mrs {1}, cntfrq_el0",
                out(reg) ticks, out(reg) hz, options(nomem, nostack));
        }
        if hz == 0 {
            return 0;
        }
        (ticks / hz) * 1_000_000 + (ticks % hz) * 1_000_000 / hz
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        static START: OnceLock<std::time::Instant> = OnceLock::new();
        START.get_or_init(std::time::Instant::now).elapsed().as_micros() as u64
    }
}

fn timeline() -> Option<&'static Timeline> {
    TIMELINE.get().and_then(|t| t.as_ref())
}

/// Starts the timeline when `GPUI_AROS_TIMELINE` names a file. `task` is the
/// GUI task's Exec ID, the one StallTrace prints. Called once, from the
/// thread that runs the event loop, before the first mark.
pub(crate) fn start(task: u32) {
    let mut created = false;
    let timeline = TIMELINE.get_or_init(|| {
        created = true;
        let path = std::env::var_os("GPUI_AROS_TIMELINE").filter(|v| !v.is_empty())?;
        let file = match File::create(&path) {
            Ok(file) => file,
            Err(error) => {
                log::error!("gpui_aros timeline: cannot create {path:?}: {error}");
                return None;
            }
        };
        log::info!(
            "gpui_aros timeline: file={path:?} task={task} clock={CLOCK} capacity={CAPACITY} mark_size={}",
            std::mem::size_of::<Mark>()
        );
        open(task, file)
    });
    let (true, Some(t)) = (created, timeline) else { return };
    let line = format!(
        "[GPUI] timeline ring={:p} bytes={} task={} clock={CLOCK}",
        t.ring,
        std::mem::size_of::<Ring>(),
        t.ring.task
    );
    log::info!("gpui_aros {line}");
    #[cfg(target_os = "aros")]
    if let Ok(line) = std::ffi::CString::new(line) {
        // SAFETY: FFI; a NUL-terminated string that outlives the call.
        unsafe { crate::glue::gpa_debug_line(line.as_ptr()) };
    }
    let spawned = std::thread::Builder::new()
        .name("gpui timeline".into())
        .spawn(move || {
            while !t.finished.load(Ordering::Acquire) {
                std::thread::park_timeout(Duration::from_secs(1));
                drain(t);
            }
        });
    match spawned {
        Ok(handle) => *WRITER.lock().unwrap_or_else(|e| e.into_inner()) = Some(handle),
        Err(error) => {
            log::error!("gpui_aros timeline: no writer thread ({error}); marks are written at exit")
        }
    }
}

fn open(task: u32, file: File) -> Option<Timeline> {
    // The ring stays for the life of the program: the writer thread and a
    // memory dump may read it until the end.
    let ring: &'static mut Ring = Box::leak(unsafe {
        // SAFETY: every field is an integer or an atomic integer; zero is a
        // valid value for all of them.
        Box::<Ring>::new_zeroed().assume_init()
    });
    ring.magic = *b"GPUITL01";
    ring.format = FORMAT;
    ring.clock = CLOCK;
    ring.task = task;
    ring.capacity = CAPACITY as u32;
    ring.mark_size = std::mem::size_of::<Mark>() as u32;
    let mut out = BufWriter::new(file);
    writeln!(
        out,
        "gpui-timeline {FORMAT} clock={CLOCK} task={task} capacity={CAPACITY}"
    )
    .ok()?;
    out.flush().ok()?;
    Some(Timeline {
        ring,
        writer: Mutex::new(Writer {
            out,
            written: 0,
            lost: 0,
        }),
        finished: AtomicBool::new(false),
    })
}

/// Records `stage` now.
#[inline]
pub(crate) fn mark(stage: Stage, arg: u32) {
    if let Some(t) = timeline() {
        record(t.ring, stage, arg, now_us());
    }
}

/// Records `stage` at `us` on the timeline's clock (an event that happened
/// before this program saw it).
#[inline]
pub(crate) fn mark_at(stage: Stage, arg: u32, us: u64) {
    if let Some(t) = timeline() {
        record(t.ring, stage, arg, us);
    }
}

/// Whether the timeline records: callers skip work that only feeds it.
#[inline]
pub(crate) fn enabled() -> bool {
    timeline().is_some()
}

fn record(ring: &Ring, stage: Stage, arg: u32, us: u64) {
    let index = ring.next.fetch_add(1, Ordering::Relaxed);
    let mark = &ring.marks[index as usize % CAPACITY];
    // Invalidate first, so a reader never pairs the new fields with the old
    // sequence number.
    mark.seq.store(0, Ordering::Relaxed);
    std::sync::atomic::fence(Ordering::Release);
    mark.us.store(us, Ordering::Relaxed);
    mark.stage.store(stage as u32, Ordering::Relaxed);
    mark.arg.store(arg, Ordering::Relaxed);
    mark.seq.store(index + 1, Ordering::Release);
}

/// Copies mark `index` if it is whole and still in the ring.
fn read(ring: &Ring, index: u64) -> Option<(u64, u32, u32)> {
    let mark = &ring.marks[index as usize % CAPACITY];
    if mark.seq.load(Ordering::Acquire) != index + 1 {
        return None;
    }
    let value = (
        mark.us.load(Ordering::Relaxed),
        mark.stage.load(Ordering::Relaxed),
        mark.arg.load(Ordering::Relaxed),
    );
    std::sync::atomic::fence(Ordering::Acquire);
    (mark.seq.load(Ordering::Relaxed) == index + 1).then_some(value)
}

/// Appends the marks recorded since the last call to the file.
fn drain(t: &Timeline) {
    let Ok(mut w) = t.writer.lock() else { return };
    if !t.finished.load(Ordering::Acquire) {
        write_new(t.ring, &mut w);
    }
}

fn write_new(ring: &Ring, w: &mut Writer) {
    let next = ring.next.load(Ordering::Acquire);
    let oldest = next.saturating_sub(CAPACITY as u64);
    if w.written < oldest {
        w.lost += oldest - w.written;
        writeln!(w.out, "lost {} {}", w.written, oldest - w.written).ok();
        w.written = oldest;
    }
    while w.written < next {
        match read(ring, w.written) {
            Some((us, stage, arg)) => {
                let name = Stage::from_u32(stage).map_or("unknown", Stage::name);
                writeln!(w.out, "{us} {name} {arg}").ok();
            }
            // A mark still being written: the next pass takes it.
            None if ring.next.load(Ordering::Acquire) < w.written + CAPACITY as u64 => break,
            // Overwritten while we read: gone.
            None => {
                w.lost += 1;
                writeln!(w.out, "lost {} 1", w.written).ok();
            }
        }
        w.written += 1;
    }
    w.out.flush().ok();
}

/// Writes the remaining marks and stops the writer. Called when the event
/// loop ends.
pub(crate) fn finish() {
    let Some(t) = timeline() else { return };
    t.finished.store(true, Ordering::Release);
    // The writer ends before the program does: no thread outlives the
    // event loop on its account.
    let handle = WRITER.lock().unwrap_or_else(|e| e.into_inner()).take();
    if let Some(handle) = handle {
        handle.thread().unpark();
        handle.join().ok();
    }
    let Ok(mut w) = t.writer.lock() else { return };
    write_new(t.ring, &mut w);
    let next = t.ring.next.load(Ordering::Acquire);
    let lost = w.lost;
    writeln!(w.out, "end marks={next} lost={lost}").ok();
    w.out.flush().ok();
    log::info!("gpui_aros timeline: {next} marks, {lost} lost");
}

#[cfg(test)]
mod tests {
    use super::*;

    fn text(f: impl FnOnce(&Ring, &mut Writer)) -> String {
        let dir = std::env::temp_dir().join(format!("gpui-timeline-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join(format!("{:?}.txt", std::thread::current().id()));
        let t = open(7, File::create(&path).unwrap()).unwrap();
        f(t.ring, &mut t.writer.lock().unwrap());
        drop(t);
        std::fs::read_to_string(&path).unwrap()
    }

    #[test]
    fn header_and_marks_round_trip() {
        let out = text(|ring, w| {
            record(ring, Stage::Input, 7, 100);
            record(ring, Stage::Wake, 0x10, 140);
            write_new(ring, w);
            record(ring, Stage::FrameBegin, 0, 150);
            write_new(ring, w);
        });
        let lines: Vec<&str> = out.lines().collect();
        assert_eq!(
            lines,
            [
                format!("gpui-timeline 1 clock={CLOCK} task=7 capacity={CAPACITY}").as_str(),
                "100 input 7",
                "140 wake 16",
                "150 frame_begin 0",
            ]
        );
    }

    #[test]
    fn a_writer_that_falls_behind_reports_the_loss() {
        let out = text(|ring, w| {
            for i in 0..CAPACITY as u64 + 3 {
                record(ring, Stage::Park, i as u32, i);
            }
            write_new(ring, w);
        });
        let mut lines = out.lines().skip(1);
        assert_eq!(lines.next(), Some("lost 0 3"));
        assert_eq!(lines.next(), Some("3 park 3"));
        assert_eq!(out.lines().count(), 2 + CAPACITY);
    }

    #[test]
    fn a_mark_in_progress_waits_for_the_next_pass() {
        let out = text(|ring, w| {
            record(ring, Stage::DrawBegin, 0, 5);
            // A writer that took index 1 and has not stored its sequence yet.
            ring.next.fetch_add(1, Ordering::Relaxed);
            write_new(ring, w);
            assert_eq!(w.written, 1);
            ring.marks[1].us.store(6, Ordering::Relaxed);
            ring.marks[1].stage.store(Stage::DrawEnd as u32, Ordering::Relaxed);
            ring.marks[1].seq.store(2, Ordering::Release);
            write_new(ring, w);
        });
        assert!(out.ends_with("5 draw_begin 0\n6 draw_end 0\n"), "{out}");
    }

    #[test]
    fn the_clock_does_not_go_backwards() {
        let a = now_us();
        let b = now_us();
        assert!(b >= a);
        if CLOCK == 1 {
            assert!(a > 0);
        }
    }
}
