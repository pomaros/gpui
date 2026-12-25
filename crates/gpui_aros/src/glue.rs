//! Rust declarations for the flat C glue in `c/gpui_aros_glue.c`.
//!
//! The glue object is compiled by `build.rs` when targeting AROS with the SDK
//! headers present, otherwise linked in at final-link time by collect-aros.
//! `cargo check` never links, so these unresolved externs are fine for the
//! check milestone.

use std::os::raw::{c_char, c_int, c_uint, c_ulong, c_void};

/// Mirrors `struct GpaEvent` in the C glue. Event kinds below.
#[repr(C)]
#[derive(Clone, Copy, Default)]
pub(crate) struct GpaEvent {
    pub kind: c_int,
    pub code: c_int,
    pub qualifier: c_int,
    pub x: c_int,
    pub y: c_int,
    /// RAWKEY only: keymap.library translation of the key, NUL-terminated,
    /// system charset (ISO-8859-1 on stock AROS). `chars` = with the real
    /// qualifiers (what was typed); `base_chars` = with qualifier 0 (the
    /// unmodified key, for the keybinding name).
    pub chars: [u8; 8],
    pub base_chars: [u8; 8],
    /// Microseconds from the input event to its translation; 0 unless
    /// `gpa_timeline_enable` was called.
    pub age_us: c_uint,
}

pub(crate) const GPA_EVENT_CLOSE: c_int = 1;
pub(crate) const GPA_EVENT_NEWSIZE: c_int = 2;
pub(crate) const GPA_EVENT_REFRESH: c_int = 3;
pub(crate) const GPA_EVENT_MOUSEMOVE: c_int = 4;
pub(crate) const GPA_EVENT_MOUSEDOWN: c_int = 5;
pub(crate) const GPA_EVENT_MOUSEUP: c_int = 6;
pub(crate) const GPA_EVENT_RAWKEY: c_int = 7;
/// `code` = the item id passed to `gpa_set_menus` (an index into the
/// platform's action registry).
pub(crate) const GPA_EVENT_MENUPICK: c_int = 8;
/// code = 1 when Intuition activated the window, 0 when it deactivated it.
pub(crate) const GPA_EVENT_ACTIVATE: c_int = 9;
pub(crate) const GPA_EVENT_MOVED: c_int = 10;
/// code = the screen's new scale in percent.
pub(crate) const GPA_EVENT_SCALE: c_int = 11;
/// Icons were dropped on the window; their paths come from `gpa_take_drop`.
pub(crate) const GPA_EVENT_DROP: c_int = 12;

/// Mouse-button codes carried in `GpaEvent::code` for mousedown/up.
pub(crate) const GPA_BUTTON_LEFT: c_int = 0;
pub(crate) const GPA_BUTTON_RIGHT: c_int = 1;
pub(crate) const GPA_BUTTON_MIDDLE: c_int = 2;

unsafe extern "C" {
    pub(crate) fn gpa_open_window(
        x: c_int,
        y: c_int,
        inner_w: c_int,
        inner_h: c_int,
        title: *const c_char,
    ) -> *mut c_void;

    pub(crate) fn gpa_close_window(handle: *mut c_void);
    pub(crate) fn gpa_native_window(handle: *mut c_void) -> *mut c_void;

    pub(crate) fn gpa_blit(
        handle: *mut c_void,
        rgba: *const c_void,
        src_stride_bytes: c_int,
        x: c_int,
        y: c_int,
        width: c_int,
        height: c_int,
    );

    pub(crate) fn gpa_poll_event(handle: *mut c_void, out: *mut GpaEvent) -> c_int;
    pub(crate) fn gpa_activate_window(handle: *mut c_void);
    pub(crate) fn gpa_show_window(handle: *mut c_void);

    pub(crate) fn gpa_window_sigmask(handle: *mut c_void) -> c_uint;

    /// Park until a signal of `mask` or `us` microseconds; `us < 0` waits
    /// for the signals alone. The signals of `mask` that ended the wait; 0
    /// after the timeout. Main task only.
    pub(crate) fn gpa_wait_timeout_us(mask: c_uint, us: std::os::raw::c_longlong) -> c_uint;
    /// Exec's VBlank frequency (the INTB_VERTB heartbeat), 0 if unknown.
    pub(crate) fn gpa_refresh_hz() -> c_uint;
    pub(crate) fn gpa_wait_dispatcher_shutdown() -> c_int;
    /// Hands a NUL-terminated URL to openurl.library: 1 when it took it,
    /// 0 when the library is missing or refused it. Any task.
    pub(crate) fn gpa_open_url(url: *const std::os::raw::c_char) -> c_int;
    /// Opens a drawer, program or file as a double click on its icon does.
    /// 1 when Workbench took it. May wait for the disk: not the main task.
    pub(crate) fn gpa_open_object(path: *const c_char) -> c_int;
    /// Starts a command line in the background; 1 when it was started.
    pub(crate) fn gpa_launch(command: *const c_char, stack: c_ulong) -> c_int;
    /// Waits at most `ticks` fiftieths of a second for the end of the task
    /// with this `gpa_task_id`.
    pub(crate) fn gpa_wait_task_end(id: c_uint, ticks: c_int);

    /// Puts a borderless window of the size of the screen in the place of the
    /// framed one, or the framed one back. 0 when the native window changed:
    /// move the surface to it, then call `gpa_leave_retired`.
    pub(crate) fn gpa_set_fullscreen(handle: *mut c_void, on: c_int) -> c_int;
    pub(crate) fn gpa_leave_retired(handle: *mut c_void);
    pub(crate) fn gpa_zoom(handle: *mut c_void);
    pub(crate) fn gpa_is_zoomed(handle: *mut c_void) -> c_int;
    /// Hides the window behind an icon on the desktop.
    pub(crate) fn gpa_minimize(handle: *mut c_void, program: *const c_char, name: *const c_char);
    /// The NUL-separated paths of the last `GPA_EVENT_DROP`; 0 on success,
    /// the buffer goes back with `gpa_free`.
    pub(crate) fn gpa_take_drop(handle: *mut c_void, out: *mut *mut c_void, out_len: *mut c_int)
    -> c_int;

    pub(crate) fn gpa_inner_size(handle: *mut c_void, out_w: *mut c_int, out_h: *mut c_int);

    pub(crate) fn gpa_set_title(handle: *mut c_void, title: *const c_char);

    /// Route the right button to the app (`on != 0`) instead of Intuition's
    /// menu strip. Intuition consults `WFLG_RMBTRAP` per input event, so this
    /// can be toggled while a qualifier is held — see the C side.
    pub(crate) fn gpa_set_rmb_trap(handle: *mut c_void, on: c_int);

    /// The window's top left corner on its screen, in pixels.
    pub(crate) fn gpa_window_origin(handle: *mut c_void, out_x: *mut c_int, out_y: *mut c_int);

    /// The scale of the screen the windows open on, in percent (100 = 1:1).
    pub(crate) fn gpa_screen_scale() -> c_int;

    pub(crate) fn gpa_screen_size(out_w: *mut c_int, out_h: *mut c_int) -> c_int;

    /// Record the main task + allocate the wake signal. Main thread, once,
    /// before the run loop.
    pub(crate) fn gpa_init_main();
    /// Give back the wake signal and the run loop's timer. Main thread, once,
    /// after the run loop.
    pub(crate) fn gpa_shutdown_main();
    /// Sampling profiler of the main task (see the glue): start at
    /// `interval_us`, stop and write the samples to `path`.
    pub(crate) fn gpa_profile_start(interval_us: std::os::raw::c_ulong) -> c_int;
    pub(crate) fn gpa_profile_stop(path: *const std::os::raw::c_char) -> std::os::raw::c_ulong;
    pub(crate) fn gpa_profile_flush(path: *const std::os::raw::c_char) -> std::os::raw::c_ulong;

    /// The wake signal's mask (0 before `gpa_init_main`); OR it into the
    /// run loop's park mask.
    pub(crate) fn gpa_wake_sigmask() -> c_uint;

    /// Let this process and its threads run on the CPUs of `spec` ("any", or
    /// a list such as "4-7"); later threads inherit. The number of tasks
    /// changed, -1 without affinity support or for an invalid `spec`.
    pub(crate) fn gpa_set_process_cpus(spec: *const c_char) -> c_int;

    /// Nudge the run loop out of its park. Any thread; no-op before init.
    pub(crate) fn gpa_wake_main();

    /// Lower the *calling* task's exec priority (see gpa_lower_task_pri).
    pub(crate) fn gpa_lower_task_pri(pri: c_int);

    /// Time-stamp each input event with its age (see `GpaEvent::age_us`).
    pub(crate) fn gpa_timeline_enable(on: c_int);
    /// Write one line to the debug console.
    pub(crate) fn gpa_debug_line(text: *const c_char);
    /// This task's Exec ID, as the kernel's StallTrace prints it.
    pub(crate) fn gpa_task_id() -> c_uint;

    /// This task's exec Task pointer (matches the kernel task dump).
    pub(crate) fn gpa_task_ptr() -> c_ulong;

    /// Write `len` bytes to clipboard.device unit 0 as FORM FTXT / CHRS
    /// (system charset). Main thread. Returns 0 on success.
    pub(crate) fn gpa_clipboard_write_text(bytes: *const c_void, len: c_int) -> c_int;

    /// Read the first CHRS chunk of the current FTXT clip into an
    /// AllocVec'd NUL-terminated buffer (`gpa_free` it). Main thread.
    /// Returns 0 on success.
    pub(crate) fn gpa_clipboard_read_text(out: *mut *mut c_void, out_len: *mut c_int) -> c_int;

    /// Free a buffer handed out by the glue (AllocVec-backed).
    pub(crate) fn gpa_free(p: *mut c_void);

    /// Programmatic inner-size change (ChangeWindowBox); Intuition answers
    /// asynchronously with a NEWSIZE event.
    pub(crate) fn gpa_set_size(handle: *mut c_void, inner_w: c_int, inner_h: c_int);

    /// The same with a new position of the window's top left corner.
    pub(crate) fn gpa_set_box(
        handle: *mut c_void,
        left: c_int,
        top: c_int,
        inner_w: c_int,
        inner_h: c_int,
    );

    /// Replace the window's menu strip with the flattened spec (gadtools
    /// NewMenu built + laid out natively). Empty count clears the strip.
    pub(crate) fn gpa_set_menus(
        handle: *mut c_void,
        specs: *const GpaMenuSpec,
        count: c_int,
    ) -> c_int;

    /// Set one of the shared pointerclass pointers (GPA_PTR_* in the glue);
    /// 0 restores the Intuition default arrow.
    pub(crate) fn gpa_set_pointer(handle: *mut c_void, style: c_int);

    /// Blocking asl.library file requester. On success (0) hands out an
    /// AllocVec'd NUL-separated, double-NUL-terminated path list
    /// (`gpa_free` it). Cancellation returns 1; failure returns -1.
    pub(crate) fn gpa_asl_request_paths(
        save_mode: c_int,
        drawers_only: c_int,
        multiselect: c_int,
        initial_drawer: *const c_char,
        initial_file: *const c_char,
        title: *const c_char,
        out: *mut *mut c_void,
        out_len: *mut c_int,
    ) -> c_int;
}

/// Mirrors `struct GpaMenuSpec` in the C glue: one flattened menu entry.
#[repr(C)]
pub(crate) struct GpaMenuSpec {
    /// 0 = menu title, 1 = item, 2 = sub-item.
    pub level: c_int,
    /// Action-registry index; -1 = separator / not pickable.
    pub id: c_int,
    /// System charset (ISO-8859-1), NUL-terminated.
    pub label: *const c_char,
    /// Single-char Amiga command key, or null.
    pub commkey: *const c_char,
    pub disabled: c_int,
    pub checked: c_int,
}
