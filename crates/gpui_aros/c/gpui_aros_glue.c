/*
 * gpui_aros_glue.c - flat C wrapper around AROS Intuition/CyberGraphics for
 * the gpui_aros platform backend.
 *
 * Compiled by build.rs (cc-rs) only when targeting AROS, against the native
 * SDK named by AROS_SDK, with the consumer's target C flags (ELF triple, large
 * code model, no PIC). Native AROS treats x18 as an ordinary register.
 */

#include <proto/exec.h>
#include <proto/intuition.h>
#include <proto/cybergraphics.h>
#include <proto/keymap.h>
#include <proto/gadtools.h>
#include <proto/asl.h>
#include <proto/dos.h>
#include <proto/timer.h>
#include <proto/openurl.h>
#include <proto/workbench.h>
#include <proto/icon.h>

#include <intuition/intuition.h>
#include <intuition/pointerclass.h>
#include <cybergraphx/cybergraphics.h>
#include <devices/clipboard.h>
#include <devices/inputevent.h>
#include <devices/timer.h>
#include <exec/execbase.h>
#include <exec/io.h>
#include <exec/libraries.h>
#include <graphics/gfx.h>
#include <libraries/asl.h>
#include <libraries/gadtools.h>
#include <workbench/startup.h>
#include <workbench/workbench.h>
#include <dos/dostags.h>

#include <string.h>
#include <stdio.h>
#include <unistd.h>

/* Library bases. The proto headers declare these extern; this module owns
 * them and opens the libraries lazily on first window open. */
struct IntuitionBase *IntuitionBase;
struct Library *CyberGfxBase;
/* keymap.library drives rawkey -> character translation (MapRawKey). Opened
 * lazily like the others but non-fatal when missing: windows still work,
 * typing just produces no characters (named keys keep working from codes). */
struct Library *KeymapBase;
/* gadtools builds the menu strips; asl serves the file requesters. Both are
 * lazily opened and non-fatal when missing: without gadtools there are no
 * pulldowns, without asl the path prompts return "cancelled". */
struct Library *GadToolsBase;
/* workbench.library delivers the icons dropped on a window; without it there
 * is no dropping. */
struct Library *WorkbenchBase;
/* DOSBase comes from the C startup the final binary always links. */

/* Queued MENUPICK actions: an Intuition menu drag can select several items
 * in one message (NextSelect chain); poll_event hands them out one by one. */
#define GPA_PICK_QUEUE 32

typedef struct GpaWindow {
    struct Window *win;
    char *title; /* AllocVec'd copy; WA_Title does not copy the string */
    int shown; /* gpa_show_window has been called */

    /* Menu strip state (gpa_set_menus). GadTools does not copy label
     * strings, so `menu_strs` keeps the copies alive until FreeMenus. */
    struct Menu *menustrip;
    APTR vi; /* GetVisualInfo of the window's screen */
    char **menu_strs;
    int menu_str_count;
    int picks[GPA_PICK_QUEUE];
    int pick_head, pick_tail;

    /* While the window is full screen `win` is a borderless one of the size
     * of the screen, and the framed window waits here, open, underneath. */
    struct Window *framed;
    /* The window `win` replaced, until the renderer has left it. */
    struct Window *retired;

    /* Icons dropped on the window (gpa_take_drop): NUL-separated paths. */
    struct AppWindow *appwin;
    /* The window is hidden and this icon on the desktop brings it back. */
    struct AppIcon *appicon;
    struct DiskObject *appicon_image;
    char appicon_name[128]; /* Workbench keeps the pointer, not the text */
    UBYTE *drop;
    ULONG drop_len;
    int drop_x, drop_y;
    int drop_told; /* the event is out, the paths are not taken yet */
} GpaWindow;

/* Workbench's messages for all windows; it raises the main task's wake
 * signal, on which the run loop polls the windows. */
static struct MsgPort gpa_app_port;
static int gpa_app_port_ready;

void gpa_wake_main(void);
static void gpa_restore(GpaWindow *w, int show);

/* Event kinds, mirrored by GpaEvent in src/window.rs. */
enum {
    GPA_EVENT_CLOSE = 1,
    GPA_EVENT_DROP = 12,
    GPA_EVENT_NEWSIZE = 2,
    GPA_EVENT_REFRESH = 3,
    GPA_EVENT_MOUSEMOVE = 4,
    GPA_EVENT_MOUSEDOWN = 5,
    GPA_EVENT_MOUSEUP = 6,
    GPA_EVENT_RAWKEY = 7,
    GPA_EVENT_MENUPICK = 8, /* code = the item id passed to gpa_set_menus */
    GPA_EVENT_MOVED = 10,
    GPA_EVENT_ACTIVATE = 9, /* code = 1 window activated, 0 deactivated */
    GPA_EVENT_SCALE = 11,   /* code = the screen's new scale in percent */
};

typedef struct GpaEvent {
    int kind;
    int code;
    int qualifier;
    int x;
    int y;
    /* RAWKEY only, else empty. keymap.library translation of the key in the
     * system charset (ISO-8859-1 on stock AROS), NUL-terminated.
     * `chars` uses the message's real qualifiers (what the user typed);
     * `base_chars` uses qualifier 0 (the unmodified key, for the
     * keybinding name — shift-A must still bind as "a"). */
    char chars[8];
    char base_chars[8];
    /* Microseconds between the input event (input.device's time stamp) and
     * its translation here; 0 unless gpa_timeline_enable was called. */
    unsigned age_us;
} GpaEvent;

static int gpa_init(void)
{
    if (!IntuitionBase) {
        IntuitionBase =
            (struct IntuitionBase *)OpenLibrary("intuition.library", 0);
    }
    if (!CyberGfxBase) {
        CyberGfxBase = OpenLibrary("cybergraphics.library", 0);
    }
    if (!KeymapBase) {
        KeymapBase = OpenLibrary("keymap.library", 0);
    }
    if (!GadToolsBase) {
        GadToolsBase = OpenLibrary("gadtools.library", 0);
    }
    if (!WorkbenchBase) {
        WorkbenchBase = OpenLibrary("workbench.library", 0);
    }
    /* KeymapBase/GadToolsBase deliberately not required (see their
     * comments). */
    return (IntuitionBase && CyberGfxBase) ? 0 : -1;
}

/* The last two keys pressed, for dead keys: keymap.library composes "e" after
 * the acute accent into the accented letter from the codes of the keys before
 * it. Kept as input.device keeps them (down strokes, modifiers excluded).
 * The same codes travel in the message behind IAddress, but not on every
 * input path (see gpa_map_rawkey). Main thread only, like the event loop. */
static struct {
    UBYTE code[2];
    UBYTE qualifier[2];
} gpa_prev_keys;

static void gpa_note_key_down(int code, int qualifier)
{
    if (code >= 0x60 && code <= 0x67) /* shift, caps lock, ctrl, alt, amiga */
        return;
    gpa_prev_keys.code[1] = gpa_prev_keys.code[0];
    gpa_prev_keys.qualifier[1] = gpa_prev_keys.qualifier[0];
    gpa_prev_keys.code[0] = (UBYTE)code;
    gpa_prev_keys.qualifier[0] = (UBYTE)qualifier;
}

/* Translate a rawkey through the active keymap into `buf`
 * (NUL-terminated; empty on failure or when the code produces nothing, e.g.
 * a dead key waiting for its successor). `qualifier` lets the caller ask for
 * the typed characters (real qualifiers) or the unmodified key (0). */
static void gpa_map_rawkey(int code, int qualifier, char *buf, int buf_len)
{
    buf[0] = 0;
    if (!KeymapBase)
        return;

    struct InputEvent ie;
    memset(&ie, 0, sizeof(ie));
    ie.ie_Class = IECLASS_RAWKEY;
    ie.ie_Code = code;
    ie.ie_Qualifier = qualifier;
    /* Classic Amiga lore says IAddress points at a pointer to the previous
     * keys' codes. An injected-input path (cocoametal control FIFO ->
     * keyboard HIDD) delivers RAWKEY messages whose IAddress is NOT a
     * dereferenceable pointer, and chasing it crashed in the field (fault
     * addr 0x28): the codes come from our own record instead. */
    ie.ie_Prev1DownCode = gpa_prev_keys.code[0];
    ie.ie_Prev1DownQual = gpa_prev_keys.qualifier[0];
    ie.ie_Prev2DownCode = gpa_prev_keys.code[1];
    ie.ie_Prev2DownQual = gpa_prev_keys.qualifier[1];

    LONG n = MapRawKey(&ie, (STRPTR)buf, buf_len - 1, NULL);
    if (n > 0)
        buf[n] = 0;
    else
        buf[0] = 0;
}

/* Main-task wakeup: the run loop parks in gpa_wait_timeout_us; the
 * dispatcher's worker and timer threads nudge it with a dedicated exec
 * signal so main-thread work starts at once, whatever the frame clock. */
static struct Task *gpa_main_task;
static LONG gpa_wake_sigbit = -1;

/* One long-lived timer for the run loop's refresh tick (gpa_wait_timeout_us).
 * Owned by the main task: CreateMsgPort() allocates a signal bit for the
 * calling task, and only the main task ever waits on it. */
static struct MsgPort      *gpa_timer_port;
static struct timerequest  *gpa_timer_req;

/* The GUI pipeline timeline (timeline.rs) asks for the age of each input
 * event: the system time now minus the IntuiMessage's time, which Intuition
 * copies from input.device's time stamp. */
static int gpa_timeline_on;

void gpa_timeline_enable(int on)
{
    gpa_timeline_on = on;
}

static unsigned gpa_event_age_us(const struct IntuiMessage *im)
{
    struct Device *TimerBase;
    struct timeval now;
    ULONG secs, micros;

    if (!gpa_timeline_on || !gpa_timer_req || FindTask(NULL) != gpa_main_task)
        return 0;
    TimerBase = gpa_timer_req->tr_node.io_Device;
    GetSysTime(&now);
    secs = im->Seconds;
    micros = im->Micros;
    if (now.tv_secs < secs || (now.tv_secs == secs && now.tv_micro < micros))
        return 0;
    if (now.tv_secs - secs > 4000)
        return 4000000000u;
    return (now.tv_secs - secs) * 1000000u + now.tv_micro - micros;
}

/* One line on the debug console (RawPutChar): a hypervisor transcript keeps
 * it when the system freezes before any file is written. */
void gpa_debug_line(const char *text)
{
    for (; text && *text; ++text)
        RawPutChar(*text);
    RawPutChar('\n');
}

/* This task's Exec ID, the one the kernel's StallTrace prints. */
unsigned gpa_task_id(void)
{
    struct ETask *et = GetETask(FindTask(NULL));
    return et ? (unsigned)et->et_UniqueID : 0;
}

/* Called once from the platform's main thread before the run loop starts. */
void gpa_init_main(void)
{
    gpa_main_task = FindTask(NULL);
    if (gpa_wake_sigbit < 0)
        gpa_wake_sigbit = AllocSignal(-1);
    if (!gpa_app_port_ready && gpa_wake_sigbit >= 0) {
        memset(&gpa_app_port, 0, sizeof(gpa_app_port));
        gpa_app_port.mp_Node.ln_Type = NT_MSGPORT;
        gpa_app_port.mp_Flags = PA_SIGNAL;
        gpa_app_port.mp_SigBit = gpa_wake_sigbit;
        gpa_app_port.mp_SigTask = gpa_main_task;
        NEWLIST(&gpa_app_port.mp_MsgList);
        gpa_app_port_ready = 1;
    }

    /* Open the timer ONCE. posixc's usleep()/nanosleep() does a full
     * CreateMsgPort + CreateIORequest + OpenDevice + CloseDevice + delete
     * cycle per call (upstream even FIXMEs it), so the old poll loop's
     * usleep(2000) burned ~500 device open/close cycles a second and
     * contended timer.device against every worker task doing the same. */
    if (!gpa_timer_port && (gpa_timer_port = CreateMsgPort())) {
        gpa_timer_req = (struct timerequest *)CreateIORequest(
            gpa_timer_port, sizeof(struct timerequest));
        if (gpa_timer_req) {
            if (OpenDevice("timer.device", UNIT_MICROHZ,
                           (struct IORequest *)gpa_timer_req, 0) != 0) {
                DeleteIORequest((struct IORequest *)gpa_timer_req);
                gpa_timer_req = NULL;
            }
        }
        if (!gpa_timer_req) {
            DeleteMsgPort(gpa_timer_port);
            gpa_timer_port = NULL;
        }
    }
}

/* Tasks inside gpa_wake_main() right now: shutdown waits for them before it
 * frees the bit, since one may already have read it. */
static LONG gpa_wake_users;

/* Called once from the main thread when the run loop has ended: gives back
 * the wake signal and the timer's port, which belong to the main task (dos
 * otherwise reports them as unfreed signals at exit). The dispatcher's
 * workers may still run (its Drop closes the queues but does not join them),
 * so the bit is retired first and then every gpa_wake_main() already past
 * its read of the bit is waited for, a millisecond at a time on our own
 * timer: a worker that starts later reads -1 and signals nothing, and none
 * signals a bit after it is freed. Both sides use sequentially consistent
 * atomics, so the retiring store and a worker's count are seen in one
 * order. The timer request is never in flight here: gpa_wait_timeout_us
 * always waits for it before returning. */
void gpa_shutdown_main(void)
{
    LONG sigbit = gpa_wake_sigbit;

    /* No window is open any more, so Workbench does not know the port; what
     * came last goes back unread. */
    if (gpa_app_port_ready) {
        struct Message *m;

        gpa_app_port.mp_Flags = PA_IGNORE;
        while ((m = GetMsg(&gpa_app_port)))
            ReplyMsg(m);
        gpa_app_port_ready = 0;
    }
    __atomic_store_n(&gpa_wake_sigbit, -1, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&gpa_wake_users, __ATOMIC_SEQ_CST) != 0) {
        if (!gpa_timer_req) {
            /* No timer to wait on, and spinning would starve a worker of
             * lower priority: keep the bit allocated rather than free it
             * under a Signal. */
            sigbit = -1;
            break;
        }
        gpa_timer_req->tr_node.io_Command = TR_ADDREQUEST;
        gpa_timer_req->tr_time.tv_secs = 0;
        gpa_timer_req->tr_time.tv_micro = 1000;
        DoIO((struct IORequest *)gpa_timer_req);
    }
    if (gpa_timer_req) {
        CloseDevice((struct IORequest *)gpa_timer_req);
        DeleteIORequest((struct IORequest *)gpa_timer_req);
        gpa_timer_req = NULL;
    }
    if (gpa_timer_port) {
        DeleteMsgPort(gpa_timer_port);
        gpa_timer_port = NULL;
    }
    if (sigbit >= 0)
        FreeSignal(sigbit);
}

unsigned gpa_wake_sigmask(void)
{
    return gpa_wake_sigbit >= 0 ? (1u << gpa_wake_sigbit) : 0;
}

/* Drop the calling task's priority. Background workers inherit the parent's
 * priority via pthread_attr_init() (it copies tc_Node.ln_Pri), so they land at
 * pri 0 -- the same as the UI task. Every AROS task shares ONE host CPU here,
 * and exec only round-robins equal priorities, so a busy worker starves the UI
 * outright: task dumps during a "freeze" show C:Feraille sitting in READY with
 * its wakeup signal already delivered while a worker holds the CPU. Running
 * background work below the UI means the UI preempts it the moment it has
 * something to do, which is the behaviour every other Amiga app expects. */
void gpa_lower_task_pri(int pri)
{
    struct Task *me = FindTask(NULL);
    if (me)
        SetTaskPri(me, pri);
}

/* This task's exec Task pointer -- the kernel's task dump prints the same
 * value, so logging it at thread start maps 'pthread thread #N' back to the
 * role that spawned it. Diagnostic only. */
unsigned long gpa_task_ptr(void)
{
    return (unsigned long)FindTask(NULL);
}

/* Callable from any task/thread; no-op before gpa_init_main. */
void gpa_wake_main(void)
{
    LONG sigbit;

    __atomic_add_fetch(&gpa_wake_users, 1, __ATOMIC_SEQ_CST);
    sigbit = __atomic_load_n(&gpa_wake_sigbit, __ATOMIC_SEQ_CST);
    if (gpa_main_task && sigbit >= 0)
        Signal(gpa_main_task, 1u << sigbit);
    __atomic_sub_fetch(&gpa_wake_users, 1, __ATOMIC_SEQ_CST);
}

static char *gpa_strdup(const char *s)
{
    if (!s)
        return NULL;
    size_t len = strlen(s) + 1;
    char *copy = AllocVec(len, MEMF_ANY);
    if (copy)
        memcpy(copy, s, len);
    return copy;
}

/* The scale of a screen in percent, 100 where the system has none. */
static int gpa_scale_of(struct Screen *screen)
{
#ifdef SA_Scale
    IPTR percent = 0;

    if (GetAttr(SA_Scale, (Object *)screen, &percent) && percent >= 100
        && percent <= 400)
        return (int)percent;
#endif
    (void)screen;
    return 100;
}

/* The scale of the (public) screen the windows open on, in percent. */
int gpa_screen_scale(void)
{
    int percent = 100;
    struct Screen *screen;

    if (gpa_init() != 0 || !(screen = LockPubScreen(NULL)))
        return 100;
    percent = gpa_scale_of(screen);
    UnlockPubScreen(NULL, screen);
    return percent;
}

/* Smallest interior the size gadget allows, in points. */
#define GPA_MIN_WIDTH 320
#define GPA_MIN_HEIGHT 200

#ifdef WA_ScaleAware
#define GPA_IDCMP_SCALE IDCMP_CHANGESCALE
#else
#define GPA_IDCMP_SCALE 0
#endif
#define GPA_IDCMP (IDCMP_CLOSEWINDOW | IDCMP_NEWSIZE | IDCMP_REFRESHWINDOW | IDCMP_CHANGEWINDOW \
    | IDCMP_MOUSEBUTTONS | IDCMP_MOUSEMOVE | IDCMP_RAWKEY | IDCMP_MENUPICK \
    | IDCMP_ACTIVEWINDOW | IDCMP_INACTIVEWINDOW | GPA_IDCMP_SCALE)

/* The window is scale-aware where the system scales screens: its pixels are
 * the screen's, GPUI draws at the screen's scale, and all sizes here are in
 * pixels. Intuition gives every other window a private bitmap and copies each
 * frame of it to the screen on the input.device task, also at 100 %. */
void *gpa_open_window(int x, int y, int inner_w, int inner_h,
                      const char *title)
{
    if (gpa_init() != 0)
        return NULL;

    GpaWindow *w = AllocVec(sizeof(GpaWindow), MEMF_ANY | MEMF_CLEAR);
    if (!w)
        return NULL;

    w->title = gpa_strdup(title);
    int scale = gpa_screen_scale();

    /* The zoom gadget switches to the whole screen below its title bar. */
    struct IBox zoom = { 0, 0, 0x7FFF, 0x7FFF };
    struct Screen *screen = LockPubScreen(NULL);
    if (screen) {
        zoom.Top = screen->BarHeight + 1;
        zoom.Width = screen->Width;
        zoom.Height = screen->Height - zoom.Top;
        UnlockPubScreen(NULL, screen);
    }

    w->win = OpenWindowTags(NULL,
        WA_Left, x,
        WA_Top, y,
        WA_InnerWidth, inner_w,
        WA_InnerHeight, inner_h,
        WA_Title, (IPTR)(w->title ? w->title : ""),
        WA_Flags, WFLG_DRAGBAR | WFLG_DEPTHGADGET | WFLG_CLOSEGADGET
            | WFLG_SIZEGADGET | WFLG_SMART_REFRESH,
        /* Seen when its first frame is in it, not filled with the system's
           background until then: gpa_show_window. */
        WA_Hidden, TRUE,
        /* Without these, Intuition pins min and max to the opening size and the
           size gadget cannot move. Intuition clamps the maxima to the screen. */
        WA_MinWidth, GPA_MIN_WIDTH * scale / 100,
        WA_MinHeight, GPA_MIN_HEIGHT * scale / 100,
        WA_MaxWidth, 0xFFFF,
        WA_MaxHeight, 0xFFFF,
        WA_IDCMP, GPA_IDCMP,
        WA_Zoom, (IPTR)&zoom,
        WA_ReportMouse, TRUE,
        /* A size saved on a larger screen, or at a smaller scale, still opens. */
        WA_AutoAdjust, TRUE,
#ifdef WA_ScaleAware
        WA_ScaleAware, TRUE,
#endif
        TAG_DONE);

    if (!w->win) {
        FreeVec(w->title);
        FreeVec(w);
        return NULL;
    }
    if (WorkbenchBase && gpa_app_port_ready)
        w->appwin = AddAppWindowA(0, (IPTR)w, w->win, &gpa_app_port, NULL);
    return w;
}

static void gpa_free_menus(GpaWindow *w)
{
    if (w->menustrip) {
        if (w->win)
            ClearMenuStrip(w->win);
        FreeMenus(w->menustrip);
        w->menustrip = NULL;
    }
    if (w->vi) {
        FreeVisualInfo(w->vi);
        w->vi = NULL;
    }
    if (w->menu_strs) {
        for (int i = 0; i < w->menu_str_count; i++)
            FreeVec(w->menu_strs[i]);
        FreeVec(w->menu_strs);
        w->menu_strs = NULL;
        w->menu_str_count = 0;
    }
    w->pick_head = w->pick_tail = 0;
}

/* Borrow the native window; the GpaWindow remains its sole owner. */
void *gpa_native_window(void *handle)
{
    GpaWindow *w = handle;
    return w ? w->win : NULL;
}

void gpa_close_window(void *handle)
{
    GpaWindow *w = handle;
    if (!w)
        return;
    gpa_restore(w, 0);
    if (w->appwin) {
        struct Node *node, *next;

        RemoveAppWindow(w->appwin);
        /* Messages of this window that nobody read. Its own task closes it,
         * so none is being read now. */
        Forbid();
        ForeachNodeSafe(&gpa_app_port.mp_MsgList, node, next) {
            if (((struct AppMessage *)node)->am_UserData == (IPTR)w) {
                Remove(node);
                ReplyMsg((struct Message *)node);
            }
        }
        Permit();
    }
    gpa_free_menus(w);
    if (w->win)
        CloseWindow(w->win);
    if (w->framed)
        CloseWindow(w->framed);
    if (w->retired)
        CloseWindow(w->retired);
    FreeVec(w->drop);
    FreeVec(w->title);
    FreeVec(w);
}

/* Full screen: a borderless window of the size of the screen takes the place
 * of the framed one, which has borders and a title bar for life. Returns 0
 * when the window is in the asked state and `win` is a new one: the caller
 * moves its surface there, then calls gpa_leave_retired. */
int gpa_set_fullscreen(void *handle, int on)
{
    GpaWindow *w = handle;
    struct Window *old, *full;

    if (!w || !w->win || !w->framed == !on)
        return -1;
    old = w->win;
    if (on) {
        struct Screen *screen = old->WScreen;

        full = OpenWindowTags(NULL,
            WA_Left, 0,
            WA_Top, 0,
            WA_Width, screen->Width,
            WA_Height, screen->Height,
            WA_PubScreen, (IPTR)screen,
            WA_Flags, WFLG_BORDERLESS | WFLG_ACTIVATE | WFLG_SMART_REFRESH,
            WA_IDCMP, GPA_IDCMP,
            WA_ReportMouse, TRUE,
#ifdef WA_ScaleAware
            WA_ScaleAware, TRUE,
#endif
            TAG_DONE);
        if (!full)
            return -1;
        w->framed = old;
        w->win = full;
    } else {
        w->win = w->framed;
        w->framed = NULL;
        w->retired = old;
        ActivateWindow(w->win);
    }
    if (w->menustrip) {
        ClearMenuStrip(old);
        SetMenuStrip(w->win, w->menustrip);
    }
    return 0;
}

/* Nothing draws into the replaced window any more. */
void gpa_leave_retired(void *handle)
{
    GpaWindow *w = handle;

    if (w && w->retired) {
        CloseWindow(w->retired);
        w->retired = NULL;
    }
}

int gpa_is_zoomed(void *handle)
{
    GpaWindow *w = handle;
    return w && w->win && (w->win->Flags & WFLG_ZOOMED) != 0;
}

/* The zoom gadget's action; Intuition answers with IDCMP_NEWSIZE. */
void gpa_zoom(void *handle)
{
    GpaWindow *w = handle;
    if (w && w->win && !w->framed)
        ZipWindow(w->win);
}

static void gpa_restore(GpaWindow *w, int show)
{
    struct Library *IconBase;

    if (!w->appicon)
        return;
    RemoveAppIcon(w->appicon);
    w->appicon = NULL;
    if ((IconBase = OpenLibrary("icon.library", 0))) {
        FreeDiskObject(w->appicon_image);
        CloseLibrary(IconBase);
    }
    w->appicon_image = NULL;
    if (show) {
        ShowWindow(w->win, WINDOW_FRONTMOST);
        ActivateWindow(w->win);
    }
}

/* Puts the window away as an icon on the desktop, with the image of the
 * program's own icon; a double click on it brings the window back. Without a
 * desktop to show the icon the window stays. */
void gpa_minimize(void *handle, const char *program, const char *name)
{
    GpaWindow *w = handle;
    struct Library *IconBase;

    if (!w || !w->win || w->appicon || !WorkbenchBase || !gpa_app_port_ready)
        return;
    if (!(IconBase = OpenLibrary("icon.library", 0)))
        return;
    w->appicon_image = GetDiskObjectNew((STRPTR)program);
    if (w->appicon_image) {
        w->appicon_image->do_CurrentX = NO_ICON_POSITION;
        w->appicon_image->do_CurrentY = NO_ICON_POSITION;
        strlcpy(w->appicon_name, name, sizeof(w->appicon_name));
        w->appicon = AddAppIconA(0, (IPTR)w, (STRPTR)w->appicon_name, &gpa_app_port, BNULL,
                                 w->appicon_image, NULL);
        if (w->appicon) {
            HideWindow(w->win);
        } else {
            FreeDiskObject(w->appicon_image);
            w->appicon_image = NULL;
        }
    }
    CloseLibrary(IconBase);
}

/* The paths of the icons in a message of Workbench's, for its window. */
static void gpa_app_message(struct AppMessage *am)
{
    GpaWindow *w = (GpaWindow *)am->am_UserData;
    ULONG used = 0, cap = 0;
    UBYTE *buf = NULL;
    char path[1024];
    LONG i;

    for (i = 0; i < am->am_NumArgs; i++) {
        struct WBArg *arg = &am->am_ArgList[i];
        ULONG len;

        if (!arg->wa_Lock || !NameFromLock(arg->wa_Lock, (STRPTR)path, sizeof(path)))
            continue;
        if (arg->wa_Name && arg->wa_Name[0]
            && !AddPart((STRPTR)path, (CONST_STRPTR)arg->wa_Name, sizeof(path)))
            continue;
        len = strlen(path) + 1;
        if (used + len > cap) {
            ULONG ncap = (used + len) * 2;
            UBYTE *nbuf = AllocVec(ncap, MEMF_ANY);

            if (!nbuf)
                break;
            if (used)
                CopyMem(buf, nbuf, used);
            FreeVec(buf);
            buf = nbuf;
            cap = ncap;
        }
        memcpy(buf + used, path, len);
        used += len;
    }
    if (!used)
        return;
    FreeVec(w->drop);
    w->drop = buf;
    w->drop_len = used;
    w->drop_x = am->am_MouseX;
    w->drop_y = am->am_MouseY;
    w->drop_told = 0;
}

/* Hands out the paths of the last GPA_EVENT_DROP, NUL-separated, as an
 * AllocVec'd buffer (free with gpa_free). Returns 0 on success. */
int gpa_take_drop(void *handle, void **out, int *out_len)
{
    GpaWindow *w = handle;

    if (!w || !w->drop)
        return -1;
    *out = w->drop;
    *out_len = (int)w->drop_len;
    w->drop = NULL;
    w->drop_len = 0;
    return 0;
}

/* Blit the (x, y, width, height) subrect of a tightly rowed RGBA8888
 * full-framebuffer into the window's inner area at the same (x, y) — the
 * dirty-rect path hands the whole buffer plus the damaged rect.
 * RECTFMT_RGBA matches tiny-skia's RGBA byte order directly. */
void gpa_blit(void *handle, const void *rgba, int src_stride_bytes, int x,
              int y, int width, int height)
{
    GpaWindow *w = handle;
    if (!w || !w->win || width <= 0 || height <= 0)
        return;

    WritePixelArray((APTR)rgba, x, y, src_stride_bytes, w->win->RPort,
                    w->win->BorderLeft + x, w->win->BorderTop + y, width,
                    height, RECTFMT_RGBA);
}

/* Nonblocking: translate at most one queued IntuiMessage. Returns 1 when an
 * event was written to *out, 0 when the port is empty. */
int gpa_poll_event(void *handle, GpaEvent *out)
{
    GpaWindow *w = handle;
    if (!w || !w->win || !w->win->UserPort || !out)
        return 0;

    /* Deliver queued menu picks (a NextSelect chain from an earlier
     * MENUPICK message) before touching the port. */
    if (w->pick_head != w->pick_tail) {
        memset(out, 0, sizeof(*out));
        out->kind = GPA_EVENT_MENUPICK;
        out->code = w->picks[w->pick_head];
        w->pick_head = (w->pick_head + 1) % GPA_PICK_QUEUE;
        return 1;
    }

    if (gpa_app_port_ready) {
        struct AppMessage *am;

        while ((am = (struct AppMessage *)GetMsg(&gpa_app_port))) {
            if (am->am_UserData) {
                /* Icons can be dropped on the window's icon, too. */
                gpa_app_message(am);
                if (am->am_Type == AMTYPE_APPICON) {
                    GpaWindow *target = (GpaWindow *)am->am_UserData;

                    ReplyMsg((struct Message *)am);
                    gpa_restore(target, 1);
                    if (target != w)
                        gpa_wake_main();
                    continue;
                }
                /* The loop may have polled that window already. */
                if ((GpaWindow *)am->am_UserData != w)
                    gpa_wake_main();
            }
            ReplyMsg((struct Message *)am);
        }
        if (w->drop && !w->drop_told) {
            memset(out, 0, sizeof(*out));
            out->kind = GPA_EVENT_DROP;
            out->x = w->drop_x - w->win->BorderLeft;
            out->y = w->drop_y - w->win->BorderTop;
            w->drop_told = 1;
            return 1;
        }
    }

    struct IntuiMessage *im;
    while ((im = (struct IntuiMessage *)GetMsg(w->win->UserPort))) {
        int kind = 0;
        unsigned age_us = gpa_event_age_us(im);
        int code = im->Code;
        int qualifier = im->Qualifier;
        int mx = im->MouseX - w->win->BorderLeft;
        int my = im->MouseY - w->win->BorderTop;
        out->chars[0] = 0;
        out->base_chars[0] = 0;

        switch (im->Class) {
        case IDCMP_CLOSEWINDOW:
            kind = GPA_EVENT_CLOSE;
            break;
        case IDCMP_CHANGEWINDOW:
            kind = GPA_EVENT_MOVED;
            mx = w->win->LeftEdge;
            my = w->win->TopEdge;
            break;
        case IDCMP_NEWSIZE:
            kind = GPA_EVENT_NEWSIZE;
            break;
#ifdef WA_ScaleAware
        case IDCMP_CHANGESCALE:
            /* Several changes may be queued: the screen has the last one. */
            kind = GPA_EVENT_SCALE;
            code = gpa_scale_of(w->win->WScreen);
            WindowLimits(w->win, GPA_MIN_WIDTH * code / 100,
                         GPA_MIN_HEIGHT * code / 100, 0, 0);
            break;
#endif
        case IDCMP_ACTIVEWINDOW:
            kind = GPA_EVENT_ACTIVATE;
            code = 1;
            break;
        case IDCMP_INACTIVEWINDOW:
            kind = GPA_EVENT_ACTIVATE;
            code = 0;
            break;
        case IDCMP_REFRESHWINDOW:
            /* Intuition requires the Begin/EndRefresh pair even though we
             * repaint the whole inner area on the next frame anyway. */
            BeginRefresh(w->win);
            EndRefresh(w->win, TRUE);
            kind = GPA_EVENT_REFRESH;
            break;
        case IDCMP_MOUSEMOVE:
            kind = GPA_EVENT_MOUSEMOVE;
            break;
        case IDCMP_MOUSEBUTTONS:
            switch (im->Code) {
            case SELECTDOWN:
                kind = GPA_EVENT_MOUSEDOWN;
                code = 0;
                break;
            case SELECTUP:
                kind = GPA_EVENT_MOUSEUP;
                code = 0;
                break;
            case MENUDOWN:
                kind = GPA_EVENT_MOUSEDOWN;
                code = 1;
                break;
            case MENUUP:
                kind = GPA_EVENT_MOUSEUP;
                code = 1;
                break;
            case MIDDLEDOWN:
                kind = GPA_EVENT_MOUSEDOWN;
                code = 2;
                break;
            case MIDDLEUP:
                kind = GPA_EVENT_MOUSEUP;
                code = 2;
                break;
            default:
                break;
            }
            break;
        case IDCMP_MENUPICK: {
            /* Queue every selection of the drag (NextSelect chain); the
             * first one is returned below, the rest on later polls. */
            UWORD sel = im->Code;
            while (sel != MENUNULL && w->menustrip) {
                struct MenuItem *item = ItemAddress(w->menustrip, sel);
                if (!item)
                    break;
                int next = (w->pick_tail + 1) % GPA_PICK_QUEUE;
                if (next == w->pick_head)
                    break; /* queue full; drop the tail of the chain */
                w->picks[w->pick_tail] =
                    (int)(IPTR)GTMENUITEM_USERDATA(item);
                w->pick_tail = next;
                sel = item->NextSelect;
            }
            if (w->pick_head != w->pick_tail) {
                kind = GPA_EVENT_MENUPICK;
                code = w->picks[w->pick_head];
                w->pick_head = (w->pick_head + 1) % GPA_PICK_QUEUE;
            }
            break;
        }
        case IDCMP_RAWKEY: {

            kind = GPA_EVENT_RAWKEY;
            /* Key-ups (IECODE_UP_PREFIX) map the corresponding down code so the
             * release still carries a key name; typed characters are only
             * meaningful on the down stroke. */
            int down_code = im->Code & ~IECODE_UP_PREFIX;
            if (!(im->Code & IECODE_UP_PREFIX)) {
                gpa_map_rawkey(down_code, im->Qualifier, out->chars,
                               sizeof(out->chars));
            }
            gpa_map_rawkey(down_code, 0, out->base_chars,
                           sizeof(out->base_chars));
            if (!(im->Code & IECODE_UP_PREFIX))
                gpa_note_key_down(down_code, im->Qualifier);
            break;
        }
        default:
            break;
        }

        ReplyMsg((struct Message *)im);

        if (kind != 0) {
            out->kind = kind;
            out->code = code;
            out->qualifier = qualifier;
            out->x = mx;
            out->y = my;
            out->age_us = age_us;
            return 1;
        }
        /* Unhandled class: keep draining. */
    }
    return 0;
}

unsigned gpa_window_sigmask(void *handle)
{
    GpaWindow *w = handle;
    if (!w || !w->win || !w->win->UserPort)
        return 0;
    return 1u << w->win->UserPort->mp_SigBit;
}

/* Shutdown uses only the existing owner signal. No deadline timer is needed;
 * every joined worker publishes completion before signalling this task. */
int gpa_wait_dispatcher_shutdown(void)
{
    if (FindTask(NULL) != gpa_main_task || gpa_wake_sigbit < 0)
        return -1;
    Wait(1ul << gpa_wake_sigbit);
    return 0;
}

/* Park the run loop until one of `mask`'s signals arrives or `us`
 * microseconds pass; a negative `us` waits for the signals alone (the frame
 * clock is paused, nothing is due). Returns the signals of `mask` that ended
 * the wait, 0 after the timeout.
 *
 * This is the app's idle path, so it is a real exec Wait(), never a poll:
 * zero timer traffic while idle, an instant wake on IDCMP and dispatcher
 * signals, and one long-lived timer request (opened in gpa_init_main) for
 * the refresh tick. (An earlier loop polled with usleep(), which opens and
 * closes timer.device on every call in posixc: it pinned the CPU and lost
 * timer replies, leaving the UI asleep with input queued.) The request is always collected before returning, so
 * none is in flight while GPUI code runs: a program that ends abnormally
 * leaves no reply aimed at its freed port.
 *
 * Main task only (the timer port's signal bit belongs to that task). */
unsigned gpa_wait_timeout_us(unsigned mask, long long us)
{
    ULONG timer_sig, got;

    /* Already signalled: consume and go (test-and-clear) so a busy frame
     * never touches the timer at all. */
    if (mask && (got = SetSignal(0, mask) & mask))
        return got;

    if (us == 0)
        return 0;

    if (us < 0)
        return mask ? Wait(mask) & mask : 0;

    if (!gpa_timer_req) {
        /* No timer (OpenDevice failed): sleep in DOS ticks rather than spin
         * or wait for a signal that may never come. Coarse, but frames
         * still advance. */
        Delay((ULONG)((us + 19999) / 20000));
        return mask ? SetSignal(0, mask) & mask : 0;
    }

    timer_sig = 1u << gpa_timer_port->mp_SigBit;
    SetSignal(0, timer_sig);            /* drop any stale reply signal */

    gpa_timer_req->tr_node.io_Command = TR_ADDREQUEST;
    gpa_timer_req->tr_time.tv_secs    = (ULONG)(us / 1000000);
    gpa_timer_req->tr_time.tv_micro   = (ULONG)(us % 1000000);
    SendIO((struct IORequest *)gpa_timer_req);

    got = Wait(mask | timer_sig) & mask;

    /* Cancel if it hasn't fired, then always reap so the request is reusable
     * (AbortIO on a completed request is a no-op, but WaitIO must still
     * collect the reply either way). */
    if (!CheckIO((struct IORequest *)gpa_timer_req))
        AbortIO((struct IORequest *)gpa_timer_req);
    WaitIO((struct IORequest *)gpa_timer_req);
    SetSignal(0, timer_sig);
    return got;
}

/* The display refresh rate the system works with: exec's VBlank frequency,
 * the rate of the INTB_VERTB heartbeat (60 Hz on Apple Silicon, where it is
 * a timer, not a scanout signal). 0 when exec reports none. */
unsigned gpa_refresh_hz(void)
{
    return SysBase ? SysBase->VBlankFrequency : 0;
}

void gpa_inner_size(void *handle, int *out_w, int *out_h)
{
    GpaWindow *w = handle;
    int width = 0;
    int height = 0;
    if (w && w->win) {
        width = w->win->Width - w->win->BorderLeft - w->win->BorderRight;
        height = w->win->Height - w->win->BorderTop - w->win->BorderBottom;
    }
    if (out_w)
        *out_w = width;
    if (out_h)
        *out_h = height;
}

/* The window's top left corner on its screen, as GPA_EVENT_MOVED reports it. */
void gpa_window_origin(void *handle, int *out_x, int *out_y)
{
    GpaWindow *w = handle;
    int have = w && w->win;

    *out_x = have ? w->win->LeftEdge : 0;
    *out_y = have ? w->win->TopEdge : 0;
}

/* Route the right mouse button to the app instead of Intuition's menus.
 *
 * Intuition decides per input event whether the right button opens the window's
 * menu strip or is delivered as MENUDOWN/MENUUP, and it decides purely on
 * WFLG_RMBTRAP in the window (rom/intuition/inputhandler.c reads
 * `w->Flags & WFLG_RMBTRAP` on the event itself, not at OpenWindow time). So
 * flipping the bit while a qualifier is held is enough to get context-menu
 * clicks without giving up the native menu strip.
 *
 * AROS has no SetWindowAttrs()/WA_RMBTrap, so the bit is written directly --
 * the same thing Amiga applications have always done, but atomically:
 * Intuition's input handler sets and clears other bits of the same word
 * (WFLG_WINDOWACTIVE, WFLG_ZOOMED, WFLG_WINDOWTICKED) with atomic
 * operations, from the input.device task, which may run on another CPU.
 * Forbid() stops task switches on this CPU only, so a plain read-modify-
 * write would undo such a change made between its read and its write. */
void gpa_set_rmb_trap(void *handle, int on)
{
    GpaWindow *w = handle;
    if (!w || !w->win)
        return;

    if (on)
        __atomic_fetch_or(&w->win->Flags, (ULONG)WFLG_RMBTRAP, __ATOMIC_SEQ_CST);
    else
        __atomic_fetch_and(&w->win->Flags, ~(ULONG)WFLG_RMBTRAP, __ATOMIC_SEQ_CST);
}

void gpa_set_title(void *handle, const char *title)
{
    GpaWindow *w = handle;
    if (!w || !w->win)
        return;
    char *copy = gpa_strdup(title);
    if (!copy)
        return;
    SetWindowTitles(w->win, copy, (CONST_STRPTR)~0ul);
    FreeVec(w->title);
    w->title = copy;
}

/* ---- Clipboard (clipboard.device unit 0, IFF FTXT) ---------------------
 *
 * The Amiga clipboard is an IFF stream on clipboard.device: text lives in a
 * FORM FTXT containing CHRS chunks (system charset — ISO-8859-1 on stock
 * AROS; the Rust side converts to/from UTF-8). Reads and writes are the
 * classic RKM sequences: sequential CMD_READs until io_Actual == 0, and
 * CMD_WRITEs finished by CMD_UPDATE to publish the clip. Main-thread only
 * (called from GPUI's Platform methods); one lazily-created IORequest. */

static struct MsgPort *clip_port;
static struct IOClipReq *clip_req;

static int clip_open(void)
{
    if (clip_req)
        return 0;
    clip_port = CreateMsgPort();
    if (!clip_port)
        return -1;
    clip_req =
        (struct IOClipReq *)CreateIORequest(clip_port, sizeof(struct IOClipReq));
    if (!clip_req) {
        DeleteMsgPort(clip_port);
        clip_port = NULL;
        return -1;
    }
    if (OpenDevice("clipboard.device", PRIMARY_CLIP,
                   (struct IORequest *)clip_req, 0) != 0) {
        DeleteIORequest((struct IORequest *)clip_req);
        clip_req = NULL;
        DeleteMsgPort(clip_port);
        clip_port = NULL;
        return -1;
    }
    return 0;
}

static ULONG clip_io(UWORD cmd, void *data, ULONG len)
{
    clip_req->io_Command = cmd;
    clip_req->io_Data = (STRPTR)data;
    clip_req->io_Length = len;
    DoIO((struct IORequest *)clip_req);
    return clip_req->io_Actual;
}

static void be32(UBYTE *out, ULONG v)
{
    out[0] = (v >> 24) & 0xff;
    out[1] = (v >> 16) & 0xff;
    out[2] = (v >> 8) & 0xff;
    out[3] = v & 0xff;
}

static ULONG rd32(const UBYTE *p)
{
    return ((ULONG)p[0] << 24) | ((ULONG)p[1] << 16) | ((ULONG)p[2] << 8)
        | (ULONG)p[3];
}

/* Write `len` bytes as FORM FTXT / CHRS. Returns 0 on success. */
int gpa_clipboard_write_text(const void *bytes, int len)
{
    if (len < 0 || clip_open() != 0)
        return -1;

    ULONG chrs_len = (ULONG)len;
    ULONG pad = chrs_len & 1;
    /* FORM length counts everything after its own length field. */
    ULONG form_len = 4 + 8 + chrs_len + pad;

    UBYTE header[20];
    memcpy(header, "FORM", 4);
    be32(header + 4, form_len);
    memcpy(header + 8, "FTXT", 4);
    memcpy(header + 12, "CHRS", 4);
    be32(header + 16, chrs_len);

    clip_req->io_Offset = 0;
    clip_req->io_Error = 0;
    clip_req->io_ClipID = 0;
    clip_io(CMD_WRITE, header, sizeof(header));
    if (chrs_len)
        clip_io(CMD_WRITE, (void *)bytes, chrs_len);
    if (pad) {
        UBYTE zero = 0;
        clip_io(CMD_WRITE, &zero, 1);
    }
    /* Publish. */
    clip_io(CMD_UPDATE, NULL, 0);
    return clip_req->io_Error ? -1 : 0;
}

/* Read the first CHRS chunk of a FORM FTXT clip. On success returns 0 and
 * hands out an AllocVec'd, NUL-terminated buffer (free with gpa_free). */
int gpa_clipboard_read_text(void **out, int *out_len)
{
    *out = NULL;
    *out_len = 0;
    if (clip_open() != 0)
        return -1;

    clip_req->io_Offset = 0;
    clip_req->io_Error = 0;
    clip_req->io_ClipID = 0;

    UBYTE hdr[12];
    if (clip_io(CMD_READ, hdr, sizeof(hdr)) == sizeof(hdr)
        && memcmp(hdr, "FORM", 4) == 0 && memcmp(hdr + 8, "FTXT", 4) == 0) {
        for (;;) {
            UBYTE ch[8];
            if (clip_io(CMD_READ, ch, sizeof(ch)) != sizeof(ch))
                break;
            ULONG clen = rd32(ch + 4);
            if (memcmp(ch, "CHRS", 4) == 0) {
                UBYTE *buf = AllocVec(clen + 1, MEMF_ANY);
                if (buf && clip_io(CMD_READ, buf, clen) == clen) {
                    buf[clen] = 0;
                    *out = buf;
                    *out_len = (int)clen;
                } else {
                    FreeVec(buf); /* FreeVec(NULL) is a no-op */
                }
                break;
            }
            /* Skip a foreign chunk (+ IFF pad byte). */
            ULONG skip = clen + (clen & 1);
            UBYTE sink[256];
            while (skip) {
                ULONG n = skip > sizeof(sink) ? sizeof(sink) : skip;
                if (clip_io(CMD_READ, sink, n) != n)
                    goto drain;
                skip -= n;
            }
        }
    }

drain:
    /* RKM convention: keep reading until io_Actual == 0 so the device knows
     * this read sequence is over (otherwise the clip stays locked). */
    {
        UBYTE sink[256];
        while (clip_io(CMD_READ, sink, sizeof(sink)) > 0) {}
    }
    return *out ? 0 : -1;
}

void gpa_free(void *p)
{
    if (p)
        FreeVec(p);
}

/* Size of the (public) screen the windows open on. Returns 0 on success. */
int gpa_screen_size(int *out_w, int *out_h)
{
    if (gpa_init() != 0)
        return -1;
    struct Screen *screen = LockPubScreen(NULL);
    if (!screen)
        return -1;
    if (out_w)
        *out_w = screen->Width;
    if (out_h)
        *out_h = screen->Height;
    UnlockPubScreen(NULL, screen);
    return 0;
}

/* Programmatic resize (PlatformWindow::resize / automation). Intuition
 * answers asynchronously with IDCMP_NEWSIZE, which drives the usual
 * renderer/GPUI resize path. */
void gpa_set_box(void *handle, int left, int top, int inner_w, int inner_h)
{
    GpaWindow *w = handle;
    if (!w || !w->win || inner_w < 1 || inner_h < 1)
        return;
    ChangeWindowBox(w->win, left, top,
                    inner_w + w->win->BorderLeft + w->win->BorderRight,
                    inner_h + w->win->BorderTop + w->win->BorderBottom);
}

void gpa_set_size(void *handle, int inner_w, int inner_h)
{
    GpaWindow *w = handle;
    if (w && w->win)
        gpa_set_box(w, w->win->LeftEdge, w->win->TopEdge, inner_w, inner_h);
}

/* ---- Menus (gadtools NewMenu -> SetMenuStrip) --------------------------
 *
 * The Rust side flattens gpui's menu tree into a level/id/label array; this
 * builds the strip the native way: gadtools CreateMenus + LayoutMenus with
 * the screen's visual info, then SetMenuStrip. Item ids travel in
 * nm_UserData and come back on IDCMP_MENUPICK (queued, NextSelect-aware).
 * The menu bar is per window on Amiga (right mouse on the title bar), so
 * the platform applies the same spec to every window. */

typedef struct GpaMenuSpec {
    int level;           /* 0 = menu title, 1 = item, 2 = sub-item */
    int id;              /* action id; -1 = separator (label ignored) */
    const char *label;   /* system charset */
    const char *commkey; /* single-char Amiga command key or NULL */
    int disabled;
    int checked;
} GpaMenuSpec;

/* PlatformWindow::activate: make this the active Intuition window. */
void gpa_activate_window(void *handle)
{
    GpaWindow *w = handle;
    if (w && w->win && w->shown)
        ActivateWindow(w->win);
}

/* The window has its first frame: put it on the screen, in front and active.
 * Further calls do nothing. */
void gpa_show_window(void *handle)
{
    GpaWindow *w = handle;
    if (!w || !w->win || w->shown)
        return;
    w->shown = 1;
    ShowWindow(w->win, WINDOW_FRONTMOST);
    ActivateWindow(w->win);
}

int gpa_set_menus(void *handle, const GpaMenuSpec *specs, int count)
{
    GpaWindow *w = handle;
    if (!w || !w->win || !GadToolsBase || count < 0)
        return -1;

    gpa_free_menus(w);
    if (count == 0)
        return 0;

    struct NewMenu *nm =
        AllocVec(sizeof(struct NewMenu) * (count + 1), MEMF_ANY | MEMF_CLEAR);
    /* Worst case two strings (label + commkey) per entry. */
    char **strs = AllocVec(sizeof(char *) * count * 2, MEMF_ANY | MEMF_CLEAR);
    if (!nm || !strs) {
        FreeVec(nm);
        FreeVec(strs);
        return -1;
    }
    int nstrs = 0;

    for (int i = 0; i < count; i++) {
        const GpaMenuSpec *s = &specs[i];
        struct NewMenu *n = &nm[i];
        n->nm_Type = (s->level <= 0) ? NM_TITLE
                     : (s->level == 1) ? NM_ITEM
                                       : NM_SUB;
        if (s->id == -1 && s->level > 0) {
            /* -1 is a separator; a submenu header arrives as -2 with its label. */
            n->nm_Label = NM_BARLABEL;
        } else {
            char *copy = gpa_strdup(s->label ? s->label : "");
            if (copy)
                strs[nstrs++] = copy;
            n->nm_Label = copy ? copy : (char *)"";
        }
        if (s->commkey && s->commkey[0]) {
            char *ck = gpa_strdup(s->commkey);
            if (ck)
                strs[nstrs++] = ck;
            n->nm_CommKey = ck;
        }
        if (s->disabled)
            n->nm_Flags |= (s->level <= 0) ? NM_MENUDISABLED : NM_ITEMDISABLED;
        if (s->checked && s->level > 0)
            n->nm_Flags |= CHECKIT | CHECKED;
        n->nm_UserData = (APTR)(IPTR)s->id;
    }
    nm[count].nm_Type = NM_END;

    /* Menus of a scale-aware window are laid out in the screen's pixels. */
    struct TagItem vi_tags[] = { { TAG_DONE, 0 }, { TAG_DONE, 0 } };
#if defined(SA_RenderContext) && defined(GTVI_RenderContext)
    IPTR context = 0;
    if (GetAttr(SA_RenderContext, (Object *)w->win->WScreen, &context)
        && context) {
        vi_tags[0].ti_Tag = GTVI_RenderContext;
        vi_tags[0].ti_Data = context;
    }
#endif
    w->vi = GetVisualInfoA(w->win->WScreen, vi_tags);
    struct Menu *strip = w->vi ? CreateMenusA(nm, NULL) : NULL;
    int ok = 0;
    if (strip && LayoutMenusA(strip, w->vi, NULL)
        && SetMenuStrip(w->win, strip)) {
        w->menustrip = strip;
        w->menu_strs = strs;
        w->menu_str_count = nstrs;
        ok = 1;
    }
    FreeVec(nm);
    if (!ok) {
        if (strip)
            FreeMenus(strip);
        if (w->vi) {
            FreeVisualInfo(w->vi);
            w->vi = NULL;
        }
        for (int i = 0; i < nstrs; i++)
            FreeVec(strs[i]);
        FreeVec(strs);
        return -1;
    }
    return 0;
}

/* ---- Pointer styles (Intuition pointerclass) ---------------------------
 *
 * This AROS has no named POINTERTYPE_* set — custom pointers are 16x16,
 * 2-bitplane images on pointerclass objects. A small hand-drawn set covers
 * gpui's CursorStyle groups; style 0 restores the Intuition default via
 * ClearPointer. Objects are built lazily and shared by every window. */

enum {
    GPA_PTR_DEFAULT = 0,
    GPA_PTR_IBEAM = 1,
    GPA_PTR_CROSS = 2,
    GPA_PTR_HAND = 3,
    GPA_PTR_SIZEH = 4,
    GPA_PTR_SIZEV = 5,
    GPA_PTR_SIZED1 = 6, /* up-left / down-right */
    GPA_PTR_SIZED2 = 7, /* up-right / down-left */
    GPA_PTR_NO = 8,
    GPA_PTR_COUNT = 9,
};

/* Row-per-UWORD plane data. Plane 1 alone = outline pen, planes 1+2 = the
 * solid body pen — both visible on light and dark screens. Hotspots below. */
static UWORD gpa_ptr_img[GPA_PTR_COUNT][2][16] = {
    [GPA_PTR_IBEAM] = {
        { 0x6300, 0x1C00, 0x0800, 0x0800, 0x0800, 0x0800, 0x0800, 0x0800,
          0x0800, 0x0800, 0x0800, 0x0800, 0x0800, 0x1C00, 0x6300, 0x0000 },
        { 0x6300, 0x1C00, 0x0800, 0x0800, 0x0800, 0x0800, 0x0800, 0x0800,
          0x0800, 0x0800, 0x0800, 0x0800, 0x0800, 0x1C00, 0x6300, 0x0000 },
    },
    [GPA_PTR_CROSS] = {
        { 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0xFFFC, 0x0200,
          0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0000, 0x0000, 0x0000 },
        { 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0xFFFC, 0x0200,
          0x0200, 0x0200, 0x0200, 0x0200, 0x0200, 0x0000, 0x0000, 0x0000 },
    },
    [GPA_PTR_HAND] = {
        { 0x0C00, 0x1200, 0x1200, 0x1200, 0x13C0, 0x1278, 0x124E, 0x724A,
          0x9A4A, 0x8A4A, 0x4002, 0x2002, 0x2004, 0x1004, 0x0FF8, 0x0000 },
        { 0x0C00, 0x1E00, 0x1E00, 0x1E00, 0x1FC0, 0x1E78, 0x1FCE, 0x7FFA,
          0xFFFA, 0xFFFA, 0x7FFE, 0x3FFE, 0x3FFC, 0x1FFC, 0x0FF8, 0x0000 },
    },
    [GPA_PTR_SIZEH] = {
        { 0x0000, 0x0000, 0x0000, 0x0810, 0x1818, 0x381C, 0x7FFE, 0x381C,
          0x1818, 0x0810, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000 },
        { 0x0000, 0x0000, 0x0000, 0x0810, 0x1818, 0x381C, 0x7FFE, 0x381C,
          0x1818, 0x0810, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000 },
    },
    [GPA_PTR_SIZEV] = {
        { 0x0100, 0x0380, 0x07C0, 0x0FE0, 0x0100, 0x0100, 0x0100, 0x0100,
          0x0100, 0x0100, 0x0100, 0x0FE0, 0x07C0, 0x0380, 0x0100, 0x0000 },
        { 0x0100, 0x0380, 0x07C0, 0x0FE0, 0x0100, 0x0100, 0x0100, 0x0100,
          0x0100, 0x0100, 0x0100, 0x0FE0, 0x07C0, 0x0380, 0x0100, 0x0000 },
    },
    [GPA_PTR_SIZED1] = {
        { 0x7C00, 0x7000, 0x6800, 0x4400, 0x0200, 0x0100, 0x0080, 0x0040,
          0x0020, 0x0110, 0x008A, 0x0046, 0x002E, 0x003E, 0x0000, 0x0000 },
        { 0x7C00, 0x7000, 0x6800, 0x4400, 0x0200, 0x0100, 0x0080, 0x0040,
          0x0020, 0x0110, 0x008A, 0x0046, 0x002E, 0x003E, 0x0000, 0x0000 },
    },
    [GPA_PTR_SIZED2] = {
        { 0x003E, 0x000E, 0x0016, 0x0022, 0x0040, 0x0080, 0x0100, 0x0200,
          0x0400, 0x8800, 0x5100, 0x6200, 0x7400, 0x7C00, 0x0000, 0x0000 },
        { 0x003E, 0x000E, 0x0016, 0x0022, 0x0040, 0x0080, 0x0100, 0x0200,
          0x0400, 0x8800, 0x5100, 0x6200, 0x7400, 0x7C00, 0x0000, 0x0000 },
    },
    [GPA_PTR_NO] = {
        { 0x0FE0, 0x3018, 0x4C04, 0x8602, 0x8302, 0x8182, 0x80C2, 0x8062,
          0x4034, 0x3018, 0x0FE0, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000 },
        { 0x0FE0, 0x3FF8, 0x7C7C, 0xFE3E, 0xFF3E, 0xFFBE, 0xFFDE, 0xFFEE,
          0x7FF4, 0x3FF8, 0x0FE0, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000 },
    },
};

static const struct { int x, y; } gpa_ptr_hot[GPA_PTR_COUNT] = {
    [GPA_PTR_IBEAM] = { 4, 7 },  [GPA_PTR_CROSS] = { 6, 6 },
    [GPA_PTR_HAND] = { 5, 0 },   [GPA_PTR_SIZEH] = { 7, 6 },
    [GPA_PTR_SIZEV] = { 7, 7 },  [GPA_PTR_SIZED1] = { 7, 7 },
    [GPA_PTR_SIZED2] = { 7, 7 }, [GPA_PTR_NO] = { 5, 5 },
};

static struct BitMap gpa_ptr_bm[GPA_PTR_COUNT];
static Object *gpa_ptr_obj[GPA_PTR_COUNT];

static Object *gpa_pointer_object(int style)
{
    if (style <= GPA_PTR_DEFAULT || style >= GPA_PTR_COUNT)
        return NULL;
    if (gpa_ptr_obj[style])
        return gpa_ptr_obj[style];

    struct BitMap *bm = &gpa_ptr_bm[style];
    bm->BytesPerRow = 2;
    bm->Rows = 16;
    bm->Depth = 2;
    bm->Planes[0] = (PLANEPTR)gpa_ptr_img[style][0];
    bm->Planes[1] = (PLANEPTR)gpa_ptr_img[style][1];

    gpa_ptr_obj[style] = (Object *)NewObject(NULL, "pointerclass",
        POINTERA_BitMap, (IPTR)bm,
        POINTERA_XOffset, -gpa_ptr_hot[style].x,
        POINTERA_YOffset, -gpa_ptr_hot[style].y,
        POINTERA_WordWidth, 1,
        POINTERA_XResolution, POINTERXRESN_SCREENRES,
        POINTERA_YResolution, POINTERYRESN_SCREENRES,
        TAG_DONE);
    return gpa_ptr_obj[style];
}

void gpa_set_pointer(void *handle, int style)
{
    GpaWindow *w = handle;
    if (!w || !w->win)
        return;
    Object *obj = gpa_pointer_object(style);
    if (obj)
        SetWindowPointer(w->win, WA_Pointer, (IPTR)obj, TAG_DONE);
    else
        ClearPointer(w->win); /* default arrow (and unknown styles) */
}

/* ---- File requesters (asl.library) -------------------------------------
 *
 * Called on an owned requester worker. Its library reference and request
 * storage live until the blocking inner loop returns; the GPUI thread keeps
 * processing its own window events. Returns 0 with an AllocVec'd path list,
 * 1 on cancellation, and -1 on failure. */

int gpa_asl_request_paths(int save_mode, int drawers_only, int multiselect,
                          const char *initial_drawer,
                          const char *initial_file, const char *title,
                          void **out, int *out_len)
{
    *out = NULL;
    *out_len = 0;
    struct Library *AslBase = OpenLibrary("asl.library", 0);
    if (!AslBase)
        return -1;

    struct FileRequester *fr = AllocAslRequestTags(ASL_FileRequest,
        ASLFR_TitleText, (IPTR)(title ? title : "Select"),
        ASLFR_InitialDrawer, (IPTR)(initial_drawer ? initial_drawer : ""),
        ASLFR_InitialFile, (IPTR)(initial_file ? initial_file : ""),
        ASLFR_DoSaveMode, save_mode ? TRUE : FALSE,
        ASLFR_DrawersOnly, drawers_only ? TRUE : FALSE,
        ASLFR_DoMultiSelect, (multiselect && !drawers_only) ? TRUE : FALSE,
        TAG_DONE);
    if (!fr) {
        CloseLibrary(AslBase);
        return -1;
    }

    int rc = 1;
    if (AslRequestTags(fr, TAG_DONE)) {
        rc = -1;
        /* Assemble "drawer/file" paths with AddPart into one buffer. */
        ULONG cap = 4096;
        UBYTE *buf = AllocVec(cap, MEMF_ANY);
        ULONG used = 0;
        char path[1024];

        int nargs = (multiselect && fr->fr_ArgList && fr->fr_NumArgs > 0)
            ? fr->fr_NumArgs
            : 1;
        for (int i = 0; buf && i < nargs; i++) {
            const char *leaf = (nargs > 1 || (multiselect && fr->fr_ArgList))
                ? (const char *)fr->fr_ArgList[i].wa_Name
                : (const char *)fr->fr_File;
            path[0] = 0;
            if (fr->fr_Drawer) {
                if (strlen((const char *)fr->fr_Drawer) >= sizeof(path)) {
                    FreeVec(buf);
                    buf = NULL;
                    break;
                }
                strncpy(path, (const char *)fr->fr_Drawer, sizeof(path) - 1);
                path[sizeof(path) - 1] = 0;
            }
            if (!drawers_only && leaf && leaf[0]) {
                if (!AddPart((STRPTR)path, (CONST_STRPTR)leaf, sizeof(path))) {
                    FreeVec(buf);
                    buf = NULL;
                    break;
                }
            }
            ULONG plen = strlen(path) + 1;
            if (used + plen + 1 > cap) {
                ULONG ncap = cap * 2 + plen;
                UBYTE *nbuf = AllocVec(ncap, MEMF_ANY);
                if (!nbuf) {
                    FreeVec(buf);
                    buf = NULL;
                    break;
                }
                memcpy(nbuf, buf, used);
                FreeVec(buf);
                buf = nbuf;
                cap = ncap;
            }
            memcpy(buf + used, path, plen);
            used += plen;
        }
        if (buf && used) {
            buf[used++] = 0; /* double-NUL terminator */
            *out = buf;
            *out_len = (int)used;
            rc = 0;
        } else {
            FreeVec(buf);
        }
    }
    FreeAslRequest(fr);
    CloseLibrary(AslBase);
    return rc;
}

/* ---------------------------------------------------------------------- */
/* Sampling profiler of the main task.
 *
 * A separate process at a higher priority wakes every interval, and while
 * it runs the main task is switched out, its registers saved in its
 * ETask's register frame: the sampler reads the program counter and the
 * link register from there, and whether the task was waiting. Samples go
 * to a buffer; gpa_profile_stop writes them to a file with a header that
 * names the runtime address of gpa_profile_start, so a host can translate
 * every sample to a symbol of the unstripped binary (the loader relocates
 * .text as one block). Nothing here touches the main task's state. */
#include <aros/aarch64/cpucontext.h>
#include <exec/tasks.h>
#include <dos/dostags.h>

#include <proto/debug.h>
#include <exec/resident.h>
#include <exec/execbase.h>
#include <libraries/debug.h>
#include <utility/tagitem.h>

#define GPA_FRAMES 8
/* pc, lr, the frame-pointer chain's return addresses (0 when the chain
 * leaves the task's stack or has no frame pointers), and the wait flag. */
struct gpa_sample { unsigned long long pc, lr, frames[GPA_FRAMES]; unsigned int waiting, nframes; };

#define GPA_PROFILE_MAX 200000

static struct gpa_sample *gpa_prof_buf;
static volatile unsigned long gpa_prof_count;
static volatile int gpa_prof_stop;
static struct Task *gpa_prof_task;
static unsigned long gpa_prof_interval_us;

static void gpa_profile_sampler(void)
{
    struct MsgPort *port = CreateMsgPort();
    struct timerequest *req = port ? (struct timerequest *)CreateIORequest(port, sizeof(*req)) : NULL;
    if (!req || OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)req, 0) != 0) {
        gpa_prof_stop = 2;
        return;
    }
    while (!gpa_prof_stop) {
        struct ETask *et;
        req->tr_node.io_Command = TR_ADDREQUEST;
        req->tr_time.tv_secs = gpa_prof_interval_us / 1000000u;
        req->tr_time.tv_micro = gpa_prof_interval_us % 1000000u;
        DoIO((struct IORequest *)req);
        if (!gpa_main_task || gpa_prof_count >= GPA_PROFILE_MAX)
            continue;
        et = GetETask(gpa_main_task);
        if (et && et->et_RegFrame) {
            struct ExceptionContext *ctx = (struct ExceptionContext *)et->et_RegFrame;
            struct gpa_sample *s = &gpa_prof_buf[gpa_prof_count];
            unsigned long long fp = ctx->fp;
            unsigned long long lo = (unsigned long long)(IPTR)gpa_main_task->tc_SPLower;
            unsigned long long hi = (unsigned long long)(IPTR)gpa_main_task->tc_SPUpper;
            unsigned n = 0;
            s->pc = ctx->pc;
            s->lr = ctx->lr;
            s->waiting = gpa_main_task->tc_State == TS_WAIT;
            /* Walk the frame records while they stay inside the task's
             * stack and move upwards; the saved task cannot run meanwhile. */
            while (n < GPA_FRAMES && fp >= lo && fp + 16 <= hi && (fp & 7) == 0) {
                unsigned long long *rec = (unsigned long long *)(IPTR)fp;
                unsigned long long next = rec[0], ret = rec[1];
                if (!ret)
                    break;
                s->frames[n++] = ret;
                if (next <= fp)
                    break;
                fp = next;
            }
            s->nframes = n;
            while (n < GPA_FRAMES)
                s->frames[n++] = 0;
            gpa_prof_count++;
        }
    }
    CloseDevice((struct IORequest *)req);
    DeleteIORequest((struct IORequest *)req);
    DeleteMsgPort(port);
    gpa_prof_stop = 3;
}

/* Start sampling the main task every interval_us microseconds. */
int gpa_profile_start(unsigned long interval_us)
{
    if (gpa_prof_task || !gpa_main_task)
        return 0;
    gpa_prof_buf = AllocVec(sizeof(struct gpa_sample) * GPA_PROFILE_MAX, MEMF_ANY | MEMF_CLEAR);
    if (!gpa_prof_buf)
        return 0;
    gpa_prof_count = 0;
    gpa_prof_stop = 0;
    gpa_prof_interval_us = interval_us < 200 ? 200 : interval_us;
    gpa_prof_task = (struct Task *)CreateNewProcTags(NP_Entry, (IPTR)gpa_profile_sampler,
        NP_Name, (IPTR)"gpui_aros profiler", NP_Priority, 10, NP_StackSize, 32768, TAG_DONE);
    return gpa_prof_task != NULL;
}

/* Name every distinct address of the samples through debug.library and
 * append "sym <addr> <module> <symbol>+<offset>" lines after the samples:
 * the kernel's and the libraries' code has no symbols the host could read. */
static void gpa_profile_write_symbols(BPTR fh, unsigned long n)
{
    struct Library *DebugBase = OpenLibrary("debug.library", 0);
    unsigned long long *seen;
    unsigned long nseen = 0, i, j;
    const unsigned long cap = 8192;
    if (!DebugBase)
        return;
    seen = AllocVec(sizeof(*seen) * cap, MEMF_ANY);
    if (!seen) {
        CloseLibrary(DebugBase);
        return;
    }
    for (i = 0; i < n && nseen < cap; i++) {
        unsigned k;
        for (k = 0; k < 2 + gpa_prof_buf[i].nframes && nseen < cap; k++) {
            unsigned long long a = k == 0 ? gpa_prof_buf[i].pc : k == 1 ? gpa_prof_buf[i].lr : gpa_prof_buf[i].frames[k - 2];
            unsigned long long key = a & ~0xfULL; /* 16-byte buckets keep the table small */
            int dup = 0;
            if (!a)
                continue;
            for (j = 0; j < nseen; j++)
                if (seen[j] == key) { dup = 1; break; }
            if (dup)
                continue;
            seen[nseen++] = key;
            {
                STRPTR module = NULL, symbol = NULL;
                APTR start = NULL;
                struct TagItem tags[] = {
                    { DL_ModuleName, (IPTR)&module },
                    { DL_SymbolName, (IPTR)&symbol },
                    { DL_SymbolStart, (IPTR)&start },
                    { TAG_DONE, 0 }
                };
                char line[320];
                int len;
                DecodeLocationA((void *)(IPTR)key, tags);
                len = snprintf(line, sizeof line, "sym %llx %s %s+%llx\n", key,
                               module ? (const char *)module : "?",
                               symbol ? (const char *)symbol : "?",
                               start ? key - (unsigned long long)(IPTR)start : 0ULL);
                Write(fh, line, len);
            }
        }
    }
    FreeVec(seen);
    CloseLibrary(DebugBase);
}

/* The resident modules with their code ranges, "mod <name> <start> <end>":
 * exec, the kernel and the ROM libraries are not known to debug.library,
 * but each Resident tag sits at the start of its module image and names
 * the end. The host maps an address to the module and its offset to a
 * symbol of the module's ELF from the build tree. */
static void gpa_profile_write_modules(BPTR fh)
{
    IPTR *list = (IPTR *)SysBase->ResModules;
    int guard = 0;
    while (list && *list && guard++ < 4096) {
        if (*list & 1) {
            list = (IPTR *)(*list & ~(IPTR)1);
            continue;
        }
        {
            struct Resident *r = (struct Resident *)*list;
            char line[200];
            int len = snprintf(line, sizeof line, "mod %s %llx %llx\n",
                               r->rt_Name ? (const char *)r->rt_Name : "?",
                               (unsigned long long)(IPTR)r->rt_MatchTag,
                               (unsigned long long)(IPTR)r->rt_EndSkip);
            Write(fh, line, len);
        }
        list++;
    }
}

/* "lvo <module> <n> <addr>": the runtime address of jump vector n of a
 * ROM library or resource. The module's ELF names that function
 * <Prefix>_<n>_<Name>, so the host anchors the module's code from it;
 * the Resident tags only span their own structure. */
static void gpa_profile_write_lvos(BPTR fh)
{
    static const char *const libraries[] = {
        "exec.library", "dos.library", "utility.library", "graphics.library",
        "intuition.library", "cybergraphics.library", "layers.library",
        "keymap.library", "stdc.library", "posixc.library", "stdcio.library",
        "expansion.library", "debug.library", NULL
    };
    static const char *const resources[] = { "kernel.resource", NULL };
    int i;
    for (i = 0; libraries[i]; i++) {
        struct Library *lib = OpenLibrary(libraries[i], 0);
        if (!lib)
            continue;
        {
            char line[160];
            int len = snprintf(line, sizeof line, "lvo %s 5 %llx\n", libraries[i],
                               (unsigned long long)(IPTR)__AROS_GETVECADDR(lib, 5));
            Write(fh, line, len);
        }
        CloseLibrary(lib);
    }
    for (i = 0; resources[i]; i++) {
        APTR res = OpenResource(resources[i]);
        char line[160];
        int len;
        if (!res)
            continue;
        len = snprintf(line, sizeof line, "lvo %s 10 %llx\n", resources[i],
                       (unsigned long long)(IPTR)__AROS_GETVECADDR(res, 10));
        Write(fh, line, len);
    }
}

static unsigned long gpa_profile_write(const char *path, int with_symbols)
{
    BPTR fh;
    unsigned long n = gpa_prof_count;
    fh = Open(path, MODE_NEWFILE);
    if (fh) {
        char header[160];
        int len = snprintf(header, sizeof header,
            "gpui-aros-profile-v2 start=%llx interval_us=%lu samples=%lu frames=%d\n",
            (unsigned long long)(IPTR)&gpa_profile_start, gpa_prof_interval_us, n, GPA_FRAMES);
        Write(fh, header, len);
        Write(fh, gpa_prof_buf, sizeof(struct gpa_sample) * n);
        gpa_profile_write_modules(fh);
        gpa_profile_write_lvos(fh);
        if (with_symbols)
            gpa_profile_write_symbols(fh, n);
        Close(fh);
    }
    return n;
}

/* Write the samples so far to path and keep sampling: the file is usable
 * at any moment, not only after a clean exit. */
unsigned long gpa_profile_flush(const char *path)
{
    if (!gpa_prof_task || !gpa_prof_buf)
        return 0;
    return gpa_profile_write(path, 0);
}

/* Stop sampling and write the samples to path. Returns the sample count. */
unsigned long gpa_profile_stop(const char *path)
{
    unsigned long n;
    if (!gpa_prof_task)
        return 0;
    gpa_prof_stop = 1;
    while (gpa_prof_stop < 2)
        Delay(1);
    gpa_prof_task = NULL;
    n = gpa_profile_write(path, 1);
    FreeVec(gpa_prof_buf);
    gpa_prof_buf = NULL;
    return n;
}

/* ---- The CPUs this process runs on ------------------------------------
 *
 * A native AROS system keeps every task it starts on the boot CPU until the
 * program declares that it may run anywhere: Forbid() only holds off the
 * tasks of its own CPU, so code that counts on it to keep other tasks out
 * must run on one. GPUI programs keep their own state under locks and reach
 * the system through libraries that take their own; they run on every CPU.
 *
 * The bases go under names of this module's own: the C runtime the binary
 * links may define the usual ones. */
#define TaskResBase gpa_TaskResBase
#define KernelBase gpa_KernelBase
#include <resources/task.h>
#include <proto/task.h>
#include <proto/kernel.h>
#include <stdlib.h>
static APTR gpa_TaskResBase;
static APTR gpa_KernelBase;
#ifndef KrnGetCPUAttr
/* kernel.resource LVO 71, missing from older SDK headers. */
#define KrnGetCPUAttr(id, cpu) \
    AROS_LC2(intptr_t, KrnGetCPUAttr, \
        AROS_LCA(uint32_t, (id), D0), \
        AROS_LCA(uint32_t, (cpu), D1), \
        APTR, gpa_KernelBase, 71, Kernel)
#endif
#ifndef KATTR_CPUCapacity
/* Newer than the SDK the Rust SDK was made from; a kernel without it
 * answers -1 and "performance" then changes nothing. */
#define KATTR_CPUCapacity (KATTR_Private + 5)
#endif
#ifndef SetTaskChildAffinity
/* task.resource 4 (LVO 28): newer than the SDK the Rust SDK was made from.
 * gpa_set_process_cpus() checks the resource version before calling it. */
#define SetTaskChildAffinity(task, affinity) \
    AROS_LC2(BOOL, SetTaskChildAffinity, \
        AROS_LCA(struct Task *, (task), A0), \
        AROS_LCA(APTR, (affinity), A1), \
        APTR, gpa_TaskResBase, 28, Task)
#endif

/* The most capable CPUs, as the kernel rates them (KATTR_CPUCapacity): on
 * the M1 the four Firestorm cores, on a machine of equal cores all of them.
 * 0 when the kernel does not rate its CPUs. */
static int gpa_performance_cpus(ULONG *bits)
{
    unsigned n = KrnGetCPUCount(), c;
    intptr_t capacity, top = 0;

    *bits = 0;
    for (c = 0; c < n && c < 32; c++) {
        capacity = KrnGetCPUAttr(KATTR_CPUCapacity, c);
        if (capacity <= 0)
            return 0;
        if (capacity > top) {
            top = capacity;
            *bits = 0;
        }
        if (capacity == top)
            *bits |= 1U << c;
    }
    return *bits != 0;
}

static int gpa_parse_cpus(const char *s, ULONG *bits, int *any)
{
    *bits = 0;
    *any = 0;
    if (!strcmp(s, "any") || !strcmp(s, "all")) {
        *any = 1;
        return 1;
    }
    if (!strcmp(s, "performance"))
        return gpa_performance_cpus(bits);
    while (*s) {
        char *e;
        long a = strtol(s, &e, 10), b;
        if (e == s || a < 0 || a > 31)
            return 0;
        b = a;
        if (*e == '-') {
            s = e + 1;
            b = strtol(s, &e, 10);
            if (e == s || b < a || b > 31)
                return 0;
        }
        for (; a <= b; a++)
            *bits |= 1U << a;
        s = e;
        if (*s == ',')
            s++;
        else if (*s)
            return 0;
    }
    return *bits != 0;
}

/* Is `t` the calling process or one of its threads? Walked under the task
 * list lock, so no task on the way can go. */
static int gpa_in_process(struct Task *t, struct Task *self)
{
    int depth;
    for (depth = 0; t && depth < 64; depth++) {
        struct ETask *et;
        if (t == self)
            return 1;
        et = (t->tc_Flags & TF_ETASK) ? t->tc_UnionETask.tc_ETask : NULL;
        t = et ? (struct Task *)et->et_Parent : NULL;
    }
    return 0;
}

/* Send the threads of the calling process to the CPUs of `spec` ("any",
 * "performance", or a list such as "4-7" or "0,4-7"): those started so far,
 * every thread started later through the main task's child mask
 * (task.resource 4), and the main task itself, which opens the windows,
 * draws and runs GL. (Kept on the boot CPU until kernel f864b0ea19: a
 * thread exit raced the memory lock there and halted a CPU, which looked
 * like a GL start-up freeze.) The number of tasks changed, -1 if the system
 * has no affinity (single-CPU build, no task.resource 4) or `spec` is
 * invalid. */
int gpa_set_process_cpus(const char *spec)
{
    struct Task *self = FindTask(NULL), *t;
    struct TaskList *tl;
    ULONG bits;
    int any, changed = 0, c;
    APTR mask;

    if (!spec)
        return -1;
    if (!gpa_TaskResBase)
        gpa_TaskResBase = OpenResource("task.resource");
    if (!gpa_KernelBase)
        gpa_KernelBase = OpenResource("kernel.resource");
    if (!gpa_TaskResBase || !gpa_KernelBase ||
        ((struct Library *)gpa_TaskResBase)->lib_Version < 4 ||
        !gpa_parse_cpus(spec, &bits, &any))
        return -1;
    if (any)
        mask = (APTR)TASKAFFINITY_ANY;
    else {
        if (!(mask = KrnAllocCPUMask()))
            return -1;
        KrnClearCPUMask(mask);
        for (c = 0; c < 32; c++)
            if (bits & (1U << c))
                KrnGetCPUMask(c, mask);
    }
    if (!SetTaskChildAffinity(self, mask)) {
        if (!any)
            KrnFreeCPUMask(mask);
        return -1;
    }
    tl = LockTaskList(LTF_ALL);
    if (tl) {
        while ((t = NextTaskEntry(tl, LTF_ALL)) != NULL)
            if (t != self && gpa_in_process(t, self) && SetTaskAffinity(t, mask))
                changed++;
        UnLockTaskList(tl, LTF_ALL);
        /* Last and outside the task list lock: the main task may leave
         * this CPU as soon as its own mask changes. */
        if (SetTaskAffinity(self, mask))
            changed++;
    }
    if (!any)
        KrnFreeCPUMask(mask);
    return tl ? changed : -1;
}

/* A URL for the user's browser: openurl.library starts or reuses the one
 * chosen in the OpenURL preferences, as every AROS program that opens links
 * does. Opened per call, so any task may call it and nothing stays open. */
int gpa_open_url(const char *url)
{
    struct Library *OpenURLBase = OpenLibrary("openurl.library", 0);
    ULONG taken;

    if (!OpenURLBase)
        return 0;
    taken = URL_OpenA((STRPTR)url, NULL);
    CloseLibrary(OpenURLBase);
    return taken != 0;
}

/* A drawer, a program or a file as if its icon was double-clicked. May start
 * a program: not for the main task. */
int gpa_open_object(const char *path)
{
    struct Library *WorkbenchBase = OpenLibrary("workbench.library", 0);
    int opened;

    if (!WorkbenchBase)
        return 0;
    opened = OpenWorkbenchObjectA((STRPTR)path, NULL) != 0;
    CloseLibrary(WorkbenchBase);
    return opened;
}

/* Starts a command line in the background, with no console. */
int gpa_launch(const char *command, unsigned long stack)
{
    BPTR in = Open("NIL:", MODE_OLDFILE), out = Open("NIL:", MODE_NEWFILE);

    if (in && out && SystemTags(command, SYS_Asynch, TRUE, SYS_Input, (IPTR)in,
            SYS_Output, (IPTR)out, NP_StackSize, (IPTR)stack, TAG_DONE) != -1)
        return 1;
    if (in)
        Close(in);
    if (out)
        Close(out);
    return 0;
}

/* Waits, at most `ticks` fiftieths of a second, until the task with this
 * Exec ID (gpa_task_id) is gone. */
void gpa_wait_task_end(unsigned id, int ticks)
{
    for (; ticks > 0; ticks -= 5) {
        struct Task *task;

        Forbid();
        task = FindTaskByPID(id);
        Permit();
        if (!task)
            return;
        Delay(5);
    }
}
