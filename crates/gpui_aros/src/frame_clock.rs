// SPDX-License-Identifier: MIT
// Copyright (c) 2026 John Knipper

//! Frame pacing: one refresh clock for the display, frame demand per window.
//!
//! The design follows GPUI's macOS backend (a `CADisplayLink` per window that
//! pauses itself, `DisplayLinkFrames` in `gpui_apple`) and Wayland's frame
//! callbacks: frames are drawn on refresh ticks only, and input never draws
//! by itself.
//!
//! - **One clock per display.** [`RefreshClock`] ticks once per refresh
//!   period on a fixed grid. The run loop sleeps in exec `Wait()` until the
//!   next tick or a signal, whichever comes first; the tick is a
//!   `timer.device` request that the loop collects before it does anything
//!   else, so no request is left outstanding while GPUI code runs.
//! - **Demand, not polling.** GPUI's frame waker and `schedule_frame` mark a
//!   window's [`FrameDemand`] and start a paused clock. On a tick, only the
//!   windows with demand get GPUI's request-frame callback. After a tick in
//!   which a window neither presented nor asked again, it stops ticking; when
//!   no window ticks, the clock pauses and the loop sleeps until a signal.
//! - **Input coalesces.** Events are dispatched to GPUI as they arrive (GPUI
//!   keeps its own state current) but they only mark the window dirty: every
//!   event between two ticks is drawn by the next tick. A key press may draw
//!   at once, as on macOS, if the window has not presented since the last
//!   tick, so typing on an idle or animating window gets no added latency and
//!   still presents at most once per period plus once per tick.
//! - **Late frames.** A frame that ends after the next grid point starts the
//!   following frame at once if it is less than a quarter period late (the
//!   correction GPUI's own frame pacer applies); otherwise the clock skips the
//!   missed refreshes and stays on its grid. Missed refreshes are never made
//!   up: no burst of catch-up frames after a stall.
//! - **Resuming.** A paused clock restarts with a tick right away, unless the
//!   window presented less than one period ago, in which case it waits for
//!   the rest of that period.

use std::cell::Cell;
use std::time::{Duration, Instant};

/// The refresh rate assumed when the system reports none.
pub(crate) const DEFAULT_REFRESH_HZ: u32 = 60;
const MIN_REFRESH_HZ: u32 = 10;
const MAX_REFRESH_HZ: u32 = 480;

/// A tick this close ahead counts as due: the timer's wakeup and the
/// monotonic clock round differently, and waiting again for a few
/// microseconds would cost another timer round trip.
const TICK_SLACK: Duration = Duration::from_micros(250);

/// The refresh period: `GPUI_AROS_REFRESH_HZ` when set to a usable rate,
/// otherwise the rate the system reports (`SysBase->VBlankFrequency`),
/// otherwise [`DEFAULT_REFRESH_HZ`]. Rates outside 10 to 480 Hz are refused.
pub(crate) fn refresh_period(system_hz: u32, override_hz: Option<&str>) -> Duration {
    let usable = |hz: u32| (MIN_REFRESH_HZ..=MAX_REFRESH_HZ).contains(&hz).then_some(hz);
    let hz = override_hz
        .and_then(|value| value.trim().parse::<u32>().ok())
        .and_then(usable)
        .or_else(|| usable(system_hz))
        .unwrap_or(DEFAULT_REFRESH_HZ);
    Duration::from_nanos(1_000_000_000 / hz as u64)
}

/// The display's refresh clock: when the next tick is due, if any.
#[derive(Clone, Copy, Debug)]
pub(crate) struct RefreshClock {
    period: Duration,
    /// The scheduled time of the next tick; `None` while paused.
    next_tick: Option<Instant>,
    /// When a window last presented.
    last_present: Option<Instant>,
}

impl RefreshClock {
    pub(crate) fn new(period: Duration) -> Self {
        Self {
            period,
            next_tick: None,
            last_present: None,
        }
    }

    #[cfg(test)]
    fn is_running(&self) -> bool {
        self.next_tick.is_some()
    }

    /// Frame demand arrived. A paused clock ticks at once, or one period
    /// after the last present if that is later; a running one is unchanged.
    pub(crate) fn resume(&mut self, now: Instant) {
        if self.next_tick.is_none() {
            let earliest = self.last_present.map_or(now, |at| at + self.period);
            self.next_tick = Some(earliest.max(now));
        }
    }

    pub(crate) fn did_present(&mut self, at: Instant) {
        self.last_present = Some(at);
    }

    /// The scheduled time of the tick due at `now`, if one is.
    pub(crate) fn due(&self, now: Instant) -> Option<Instant> {
        self.next_tick.filter(|&tick| tick <= now + TICK_SLACK)
    }

    /// How long the run loop may sleep: until the next tick, or `None` (until
    /// a signal) while paused.
    pub(crate) fn wait(&self, now: Instant) -> Option<Duration> {
        self.next_tick.map(|tick| tick.saturating_duration_since(now))
    }

    /// Ends the tick scheduled at `scheduled` once its frames ran, at `now`.
    /// `keep_running` is whether any window presented or asked for another
    /// frame during the tick; otherwise the clock pauses. Returns the
    /// refreshes skipped because the frames ran late.
    pub(crate) fn end_tick(&mut self, scheduled: Instant, now: Instant, keep_running: bool) -> u32 {
        if !keep_running {
            self.next_tick = None;
            return 0;
        }
        let mut next = scheduled + self.period;
        let mut skipped = 0;
        if now > next + self.period / 4 {
            let behind = now.duration_since(next).as_nanos();
            let period = self.period.as_nanos().max(1);
            skipped = u32::try_from(behind / period + 1).unwrap_or(u32::MAX);
            next += self.period * skipped;
        }
        self.next_tick = Some(next);
        skipped
    }
}

/// One window's frame demand, shared with GPUI's frame waker.
#[derive(Default, Debug)]
pub(crate) struct FrameDemand {
    /// The window takes part in refresh ticks.
    ticking: Cell<bool>,
    /// GPUI asked for a frame since the current tick began.
    woken: Cell<bool>,
    /// The window presented since the current tick began.
    presented: Cell<bool>,
    /// The next frame must present even if GPUI has nothing new to draw
    /// (Intuition damaged the window).
    presentation_required: Cell<bool>,
    closed: Cell<bool>,
}

impl FrameDemand {
    /// GPUI wants a frame. Returns whether the clock must run for it.
    pub(crate) fn wake(&self) -> bool {
        if self.closed.get() {
            return false;
        }
        self.woken.set(true);
        self.ticking.set(true);
        true
    }

    /// The window lost its contents: present on the next tick.
    pub(crate) fn require_presentation(&self) -> bool {
        self.presentation_required.set(true);
        self.wake()
    }

    pub(crate) fn take_presentation_required(&self) -> bool {
        self.presentation_required.replace(false)
    }

    pub(crate) fn is_ticking(&self) -> bool {
        self.ticking.get() && !self.closed.get()
    }

    pub(crate) fn begin_frame(&self) {
        self.woken.set(false);
        self.presented.set(false);
    }

    /// Ends a tick: the window keeps ticking only if it presented or asked
    /// for another frame meanwhile. Returns whether it keeps ticking.
    pub(crate) fn end_frame(&self) -> bool {
        let keep = !self.closed.get() && (self.presented.get() || self.woken.get());
        self.ticking.set(keep);
        keep
    }

    pub(crate) fn did_present(&self) {
        self.presented.set(true);
    }

    /// Whether a key press may draw before the next tick: GPUI asked for a
    /// frame and the window has not presented since the last tick.
    pub(crate) fn can_draw_early(&self) -> bool {
        self.is_ticking() && self.woken.get() && !self.presented.get()
    }

    /// The early draw serves the pending request.
    pub(crate) fn clear_wake(&self) {
        self.woken.set(false);
    }

    pub(crate) fn close(&self) {
        self.closed.set(true);
        self.ticking.set(false);
        self.woken.set(false);
    }
}

/// The clock shared by the platform's run loop and every window's waker.
/// A `Cell` rather than a `RefCell`: wakers run from inside GPUI's frame
/// callbacks, and nothing here may be borrowed across one.
pub(crate) struct FrameScheduler {
    clock: Cell<RefreshClock>,
}

impl FrameScheduler {
    pub(crate) fn new(period: Duration) -> Self {
        Self {
            clock: Cell::new(RefreshClock::new(period)),
        }
    }

    fn update<R>(&self, f: impl FnOnce(&mut RefreshClock) -> R) -> R {
        let mut clock = self.clock.get();
        let result = f(&mut clock);
        self.clock.set(clock);
        result
    }

    /// GPUI wants a frame of the window whose demand this is.
    pub(crate) fn wake(&self, demand: &FrameDemand, now: Instant) {
        if demand.wake() {
            self.update(|clock| clock.resume(now));
        }
    }

    /// Intuition damaged the window: present it on the next tick.
    pub(crate) fn require_presentation(&self, demand: &FrameDemand, now: Instant) {
        if demand.require_presentation() {
            self.update(|clock| clock.resume(now));
        }
    }

    pub(crate) fn did_present(&self, demand: &FrameDemand, at: Instant) {
        demand.did_present();
        self.update(|clock| clock.did_present(at));
    }

    pub(crate) fn due(&self, now: Instant) -> Option<Instant> {
        self.clock.get().due(now)
    }

    pub(crate) fn wait(&self, now: Instant) -> Option<Duration> {
        self.clock.get().wait(now)
    }

    pub(crate) fn end_tick(&self, scheduled: Instant, now: Instant, keep_running: bool) -> u32 {
        self.update(|clock| clock.end_tick(scheduled, now, keep_running))
    }

    #[cfg(test)]
    fn is_running(&self) -> bool {
        self.clock.get().is_running()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const HZ60: Duration = Duration::from_nanos(1_000_000_000 / 60);

    fn ms(value: f64) -> Duration {
        Duration::from_nanos((value * 1_000_000.0).round() as u64)
    }

    fn assert_starts(actual: &[f64], expected: &[f64]) {
        assert_eq!(actual.len(), expected.len(), "{actual:?} against {expected:?}");
        for (a, e) in actual.iter().zip(expected) {
            assert!((a - e).abs() < 0.001, "{actual:?} against {expected:?}");
        }
    }

    /// The run loop of platform.rs over virtual time, for one window:
    /// sleep until the next tick or input, dispatch input (which only wakes
    /// the window), run a tick's frame, end the tick.
    struct Sim {
        start: Instant,
        now: Instant,
        frames: FrameScheduler,
        demand: FrameDemand,
        /// GPUI's dirty flag.
        dirty: bool,
        /// Request an animation frame from every frame (GuiFreeze).
        animating: bool,
        /// Time GPUI takes to draw and present one frame.
        frame_cost: Duration,
        /// Key presses may draw before the tick (macOS rule).
        keys: bool,
        /// Frame start times, relative to `start`.
        drawn: Vec<Duration>,
        ticks: usize,
    }

    impl Sim {
        fn new(period: Duration) -> Self {
            let start = Instant::now();
            Self {
                start,
                now: start,
                frames: FrameScheduler::new(period),
                demand: FrameDemand::default(),
                dirty: false,
                animating: false,
                frame_cost: ms(4.0),
                keys: false,
                drawn: Vec::new(),
                ticks: 0,
            }
        }

        fn invalidate(&mut self) {
            if !self.dirty {
                self.dirty = true;
                self.frames.wake(&self.demand, self.now);
            }
        }

        /// GPUI's request-frame callback, reduced to what pacing sees.
        fn request_frame(&mut self) {
            if self.dirty {
                self.dirty = false;
                self.drawn.push(self.now - self.start);
                self.now += self.frame_cost;
                self.frames.did_present(&self.demand, self.now);
            }
            if self.animating {
                // request_animation_frame: a next-frame callback that
                // notifies the view, and the waker GPUI calls for it.
                self.dirty = true;
                self.frames.wake(&self.demand, self.now);
            }
        }

        fn tick(&mut self, scheduled: Instant) {
            self.ticks += 1;
            let mut keep = false;
            if self.demand.is_ticking() {
                self.demand.begin_frame();
                self.request_frame();
                keep = self.demand.end_frame();
            }
            self.frames.end_tick(scheduled, self.now, keep);
        }

        /// Runs until `end`, with input events at the given offsets.
        fn run(&mut self, end: Duration, inputs: &[Duration]) {
            let end = self.start + end;
            let start = self.start;
            let mut inputs = inputs.iter().map(move |d| start + *d).peekable();
            loop {
                let tick_at = self.frames.wait(self.now).map(|d| self.now + d);
                let next = match (tick_at, inputs.peek().copied()) {
                    (Some(t), Some(i)) => t.min(i),
                    (Some(t), None) => t,
                    (None, Some(i)) => i,
                    (None, None) => break,
                };
                if next >= end {
                    break;
                }
                self.now = self.now.max(next);
                let mut key = false;
                while inputs.peek().is_some_and(|&at| at <= self.now) {
                    inputs.next();
                    self.invalidate();
                    key = true;
                }
                if let Some(scheduled) = self.frames.due(self.now) {
                    self.tick(scheduled);
                } else if key && self.keys && self.demand.can_draw_early() {
                    self.demand.clear_wake();
                    self.request_frame();
                }
            }
        }

        fn starts(&self) -> Vec<f64> {
            self.drawn.iter().map(|d| d.as_secs_f64() * 1000.0).collect()
        }
    }

    fn every(interval: Duration, until: Duration) -> Vec<Duration> {
        let mut out = Vec::new();
        let mut at = interval;
        while at < until {
            out.push(at);
            at += interval;
        }
        out
    }

    #[test]
    fn refresh_period_prefers_a_valid_override_then_the_system_rate() {
        assert_eq!(refresh_period(60, None), Duration::from_nanos(16_666_666));
        assert_eq!(refresh_period(50, None), Duration::from_millis(20));
        assert_eq!(refresh_period(60, Some("120")), Duration::from_nanos(8_333_333));
        assert_eq!(refresh_period(60, Some(" 144 ")), Duration::from_nanos(6_944_444));
        assert_eq!(refresh_period(50, Some("fast")), Duration::from_millis(20));
        assert_eq!(refresh_period(50, Some("5")), Duration::from_millis(20));
        assert_eq!(refresh_period(0, None), HZ60);
        assert_eq!(refresh_period(100_000, Some("0")), HZ60);
    }

    #[test]
    fn an_animation_runs_at_the_refresh_rate() {
        let mut sim = Sim::new(HZ60);
        sim.animating = true;
        sim.run(Duration::from_secs(2), &[Duration::ZERO]);
        let frames = sim.drawn.len();
        assert!((119..=121).contains(&frames), "{frames} frames in 2 s");
        for pair in sim.starts().windows(2) {
            let gap = pair[1] - pair[0];
            assert!((16.0..17.4).contains(&gap), "frame gap {gap} ms");
        }
    }

    #[test]
    fn input_during_an_animation_adds_no_frames() {
        // GuiFreeze with a real mouse: 1000 motion events a second.
        let mut sim = Sim::new(HZ60);
        sim.animating = true;
        let mut inputs = vec![Duration::ZERO];
        inputs.extend(every(Duration::from_millis(1), Duration::from_secs(2)));
        sim.run(Duration::from_secs(2), &inputs);
        let frames = sim.drawn.len();
        assert!((119..=121).contains(&frames), "{frames} frames in 2 s");
    }

    #[test]
    fn input_on_an_idle_window_is_drawn_at_most_once_per_refresh() {
        // Hover effects at a 125 Hz mouse rate, nothing animating.
        let mut sim = Sim::new(HZ60);
        let inputs = every(Duration::from_millis(8), Duration::from_secs(1));
        sim.run(Duration::from_secs(1), &inputs);
        let frames = sim.drawn.len();
        assert!((58..=61).contains(&frames), "{frames} frames in 1 s");
        for pair in sim.starts().windows(2) {
            assert!(pair[1] - pair[0] >= 16.0, "two frames {} ms apart", pair[1] - pair[0]);
        }
    }

    #[test]
    fn the_first_frame_after_idle_is_not_delayed() {
        let mut sim = Sim::new(HZ60);
        sim.run(Duration::from_secs(1), &[ms(300.0)]);
        assert_starts(&sim.starts(), &[300.0]);
    }

    #[test]
    fn an_idle_window_stops_the_clock_after_one_idle_tick() {
        let mut sim = Sim::new(HZ60);
        sim.run(Duration::from_secs(5), &[ms(10.0)]);
        assert_eq!(sim.drawn.len(), 1);
        // The tick that drew and the one that found nothing to do.
        assert_eq!(sim.ticks, 2);
        assert!(!sim.frames.is_running());
        assert_eq!(sim.frames.wait(sim.now), None, "paused: sleep until a signal");
    }

    #[test]
    fn a_resumed_clock_waits_out_the_period_of_the_last_present() {
        let mut sim = Sim::new(HZ60);
        // Drawn at 0 and presented at 4; the idle tick at 16.7 pauses the
        // clock; the input at 17 draws one period after that present...
        sim.run(ms(30.0), &[Duration::ZERO, ms(17.0)]);
        assert_starts(&sim.starts(), &[0.0, 4.0 + 1000.0 / 60.0]);
        // ...and one long after it draws at once.
        let mut sim = Sim::new(HZ60);
        sim.run(ms(200.0), &[Duration::ZERO, ms(100.0)]);
        assert_starts(&sim.starts(), &[0.0, 100.0]);
        let mut clock = RefreshClock::new(HZ60);
        let t0 = Instant::now();
        clock.did_present(t0);
        clock.resume(t0 + ms(4.0));
        assert_eq!(clock.wait(t0 + ms(4.0)), Some(HZ60 - ms(4.0)));
    }

    #[test]
    fn slow_frames_stay_on_the_refresh_grid_without_catching_up() {
        let mut sim = Sim::new(HZ60);
        sim.animating = true;
        sim.frame_cost = ms(40.0);
        // 40 ms is 2.4 periods: every third refresh, 20 frames a second.
        sim.run(ms(990.0), &[Duration::ZERO]);
        let period = HZ60.as_secs_f64() * 1000.0;
        for start in sim.starts() {
            let ticks = start / period;
            assert!((ticks - ticks.round()).abs() < 1e-6, "frame at {start} ms is off the grid");
        }
        for pair in sim.starts().windows(2) {
            assert!(pair[1] - pair[0] >= 40.0, "frames {} ms apart", pair[1] - pair[0]);
        }
        assert_eq!(sim.drawn.len(), 20, "{:?}", sim.starts());
    }

    #[test]
    fn a_frame_slightly_over_budget_costs_an_occasional_refresh_not_half() {
        let mut sim = Sim::new(HZ60);
        sim.animating = true;
        sim.frame_cost = ms(17.0);
        sim.run(Duration::from_secs(1), &[Duration::ZERO]);
        let frames = sim.drawn.len();
        assert!((50..=59).contains(&frames), "{frames} frames of 17 ms in 1 s");
    }

    #[test]
    fn a_stall_skips_the_missed_refreshes() {
        let mut clock = RefreshClock::new(HZ60);
        let t0 = Instant::now();
        clock.resume(t0);
        let tick = clock.due(t0).expect("due at once");
        // The frame took 100 ms: six refreshes went by.
        let skipped = clock.end_tick(tick, t0 + ms(100.0), true);
        assert_eq!(skipped, 6);
        assert_eq!(clock.wait(t0 + ms(100.0)), Some(HZ60 * 7 - ms(100.0)));
        assert_eq!(clock.due(t0 + ms(100.0)), None, "no catch-up tick");
    }

    #[test]
    fn a_tick_slightly_late_keeps_the_grid() {
        let mut clock = RefreshClock::new(HZ60);
        let t0 = Instant::now();
        clock.resume(t0);
        assert_eq!(clock.end_tick(t0, t0 + ms(18.0), true), 0);
        assert_eq!(clock.due(t0 + ms(18.0)), Some(t0 + HZ60));
        assert_eq!(clock.end_tick(t0 + HZ60, t0 + ms(20.0), true), 0);
        assert_eq!(clock.wait(t0 + ms(20.0)), Some(HZ60 * 2 - ms(20.0)));
    }

    #[test]
    fn a_key_press_draws_early_once_per_refresh() {
        let mut sim = Sim::new(HZ60);
        sim.keys = true;
        sim.animating = true;
        // An animation keeps the clock running; keys arrive between ticks.
        sim.run(ms(60.0), &[Duration::ZERO, ms(5.0), ms(6.0), ms(40.0)]);
        // Ticks at 0, 16.7, 33.3, 50 draw; the key at 5 does not, since the
        // tick at 0 presented; neither does 40 (presented at 33.3).
        let starts = sim.starts();
        assert_eq!(starts.len(), 4, "{starts:?}");

        let demand = FrameDemand::default();
        assert!(!demand.can_draw_early(), "nothing asked for a frame");
        demand.wake();
        assert!(demand.can_draw_early());
        demand.did_present();
        assert!(!demand.can_draw_early(), "a second key before the tick waits for it");
        demand.begin_frame();
        demand.wake();
        assert!(demand.can_draw_early(), "the next tick allows one early draw again");
    }

    #[test]
    fn demand_pauses_only_when_a_tick_neither_presented_nor_asked_again() {
        let demand = FrameDemand::default();
        demand.wake();
        demand.begin_frame();
        demand.did_present();
        assert!(demand.end_frame(), "a frame that presented keeps ticking");
        demand.begin_frame();
        demand.wake();
        assert!(demand.end_frame(), "a request during the tick keeps ticking");
        demand.wake();
        demand.begin_frame();
        assert!(!demand.end_frame(), "a request before the tick was served by it");
        assert!(!demand.is_ticking());
    }

    #[test]
    fn a_closed_window_never_ticks_again() {
        let frames = FrameScheduler::new(HZ60);
        let demand = FrameDemand::default();
        demand.close();
        frames.wake(&demand, Instant::now());
        assert!(!demand.is_ticking());
        assert!(!frames.is_running(), "a closed window does not start the clock");
        frames.require_presentation(&demand, Instant::now());
        assert!(!frames.is_running());
    }

    #[test]
    fn damage_forces_one_presentation() {
        let frames = FrameScheduler::new(HZ60);
        let demand = FrameDemand::default();
        let now = Instant::now();
        frames.require_presentation(&demand, now);
        assert!(frames.due(now).is_some());
        assert!(demand.take_presentation_required());
        assert!(!demand.take_presentation_required());
    }
}
