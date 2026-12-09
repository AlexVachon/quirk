// The window's frame: its size and place on the screen, the least and most
// it can be resized to, full screen, always on top, resizable, and the
// displays. Included by window.c (it uses its qsdl, QWin and event queue).
//
// Sizes are logical pixels (what the program draws in: QUIRK_UI_SCALE and
// zoom divided out), places are the screen's own coordinates. Every SDL call
// here is looked up when first needed, so an older SDL without one only
// makes that call answer false.

static struct {
    int loaded;
    void (*SetWindowSize)(void*, int, int);
    void (*SetWindowPosition)(void*, int, int);
    void (*SetWindowMinimumSize)(void*, int, int);
    void (*SetWindowMaximumSize)(void*, int, int);
    int  (*SetWindowFullscreen)(void*, uint32_t);
    void (*SetWindowAlwaysOnTop)(void*, int);           // SDL 2.0.16
    void (*SetWindowResizable)(void*, int);             // SDL 2.0.5
    int  (*GetNumVideoDisplays)(void);
    int  (*GetDisplayBounds)(int, QSdlRect*);
    const char* (*GetDisplayName)(int);
} qframe;

#define QSDL_WINDOW_FULLSCREEN_DESKTOP 0x00001001u
#define QSDL_WINDOW_ALWAYS_ON_TOP      0x00008000u

static int qframe_load(void) {
    if (qsdl.loaded != 1) return 0;
    if (!qframe.loaded) {
        *(void**)&qframe.SetWindowSize = dlsym(qsdl.lib, "SDL_SetWindowSize");
        *(void**)&qframe.SetWindowPosition = dlsym(qsdl.lib, "SDL_SetWindowPosition");
        *(void**)&qframe.SetWindowMinimumSize = dlsym(qsdl.lib, "SDL_SetWindowMinimumSize");
        *(void**)&qframe.SetWindowMaximumSize = dlsym(qsdl.lib, "SDL_SetWindowMaximumSize");
        *(void**)&qframe.SetWindowFullscreen = dlsym(qsdl.lib, "SDL_SetWindowFullscreen");
        *(void**)&qframe.SetWindowAlwaysOnTop = dlsym(qsdl.lib, "SDL_SetWindowAlwaysOnTop");
        *(void**)&qframe.SetWindowResizable = dlsym(qsdl.lib, "SDL_SetWindowResizable");
        *(void**)&qframe.GetNumVideoDisplays = dlsym(qsdl.lib, "SDL_GetNumVideoDisplays");
        *(void**)&qframe.GetDisplayBounds = dlsym(qsdl.lib, "SDL_GetDisplayBounds");
        *(void**)&qframe.GetDisplayName = dlsym(qsdl.lib, "SDL_GetDisplayName");
        qframe.loaded = 1;
    }
    return 1;
}

// Logical pixels → the window system's (QUIRK_UI_SCALE and zoom put back).
static int qframe_to_window(QWin* w, int64_t v) {
    return (int)((float)v * w->ui + 0.5f);
}

static List* qframe_ints(const int64_t* v, int n) {
    List* res = (List*)quirk_alloc(QT_LIST, sizeof(List));
    Core_Collections_List_List___init(res);
    for (int i = 0; i < n; i++) Core_Collections_List_List_append(res, quirk_int_to_opaque(v[i]));
    return res;
}

// The window's logical size now, queued as a "resize" event — SDL's own
// doesn't come for a size the program set (nor at all headless).
static void qframe_resized(QWin* w) {
    int ww = 0, wh = 0;
    qsdl.GetWindowSize(w->win, &ww, &wh);
    QWinEvent ev;
    memset(&ev, 0, sizeof ev);
    ev.kind = QEV_RESIZE;
    ev.a = qwin_to_logical(w, ww);
    ev.b = qwin_to_logical(w, wh);
    qwin_push(w, &ev);
}

// Resize to width x height logical pixels. 1 if it could.
int64_t Window_set_size_raw(int64_t h, int64_t width, int64_t height) {
    QWin* w = qwin_get(h);
    if (!w || !qframe_load() || !qframe.SetWindowSize || width < 1 || height < 1) return 0;
    qframe.SetWindowSize(w->win, qframe_to_window(w, width), qframe_to_window(w, height));
    qwin_rescale(w);
    qframe_resized(w);
    return 1;
}

// [x, y]: the window's top-left corner on the screen.
List* Window_position_raw(int64_t h) {
    int64_t v[2] = { 0, 0 };
    QWin* w = qwin_get(h);
    if (w && qsdl.GetWindowPosition) {
        int x = 0, y = 0;
        qsdl.GetWindowPosition(w->win, &x, &y);
        v[0] = x; v[1] = y;
    }
    return qframe_ints(v, 2);
}

// Move its top-left corner to (x, y) on the screen; `center` 1: centred on
// its display instead. 1 if it could.
int64_t Window_move_raw(int64_t h, int64_t x, int64_t y, int64_t center) {
    QWin* w = qwin_get(h);
    if (!w || !qframe_load() || !qframe.SetWindowPosition) return 0;
    if (center) qframe.SetWindowPosition(w->win, QSDL_WINDOWPOS_CENTERED, QSDL_WINDOWPOS_CENTERED);
    else qframe.SetWindowPosition(w->win, (int)x, (int)y);
    return 1;
}

// The least and most the user can resize it to, logical pixels (0: no
// limit). 1 if it could.
int64_t Window_set_size_limits_raw(int64_t h, int64_t min_w, int64_t min_h, int64_t max_w, int64_t max_h) {
    QWin* w = qwin_get(h);
    if (!w || !qframe_load() || !qframe.SetWindowMinimumSize || !qframe.SetWindowMaximumSize) return 0;
    int lw = min_w > 0 ? qframe_to_window(w, min_w) : 1, lh = min_h > 0 ? qframe_to_window(w, min_h) : 1;
    // SDL has no "no maximum": 0 x 0 clears it.
    int mw = max_w > 0 ? qframe_to_window(w, max_w) : 0, mh = max_h > 0 ? qframe_to_window(w, max_h) : 0;
    if ((mw > 0) != (mh > 0)) { if (mw == 0) mw = 1 << 24; else mh = 1 << 24; }
    qframe.SetWindowMinimumSize(w->win, lw, lh);
    qframe.SetWindowMaximumSize(w->win, mw, mh);
    // Already outside them: brought inside, as the user's next resize would.
    int ww = 0, wh = 0;
    qsdl.GetWindowSize(w->win, &ww, &wh);
    int nw = ww < lw ? lw : ww, nh = wh < lh ? lh : wh;
    if (mw > 0 && nw > mw) nw = mw;
    if (mh > 0 && nh > mh) nh = mh;
    if ((nw != ww || nh != wh) && qframe.SetWindowSize) {
        qframe.SetWindowSize(w->win, nw, nh);
        qwin_rescale(w);
        qframe_resized(w);
    }
    return 1;
}

// Full screen (the desktop's resolution, no mode change) on 1, back to a
// window on 0. 1 if it could.
int64_t Window_set_fullscreen_raw(int64_t h, int64_t on) {
    QWin* w = qwin_get(h);
    if (!w || !qframe_load() || !qframe.SetWindowFullscreen) return 0;
    if (qframe.SetWindowFullscreen(w->win, on ? QSDL_WINDOW_FULLSCREEN_DESKTOP : 0) != 0) return 0;
    qwin_rescale(w);
    qframe_resized(w);
    return 1;
}

// Kept over other windows on 1. 1 if it could (SDL 2.0.16+, not headless).
int64_t Window_set_on_top_raw(int64_t h, int64_t on) {
    QWin* w = qwin_get(h);
    if (!w || qwin_headless || !qframe_load() || !qframe.SetWindowAlwaysOnTop) return 0;
    qframe.SetWindowAlwaysOnTop(w->win, on ? 1 : 0);
    return 1;
}

// Whether the user can resize it. 1 if it is now as asked (a window
// system that can't change it after the window is made — SDL's dummy
// driver — leaves it as it was: 0).
int64_t Window_set_resizable_raw(int64_t h, int64_t on) {
    QWin* w = qwin_get(h);
    if (!w || !qframe_load() || !qframe.SetWindowResizable || !qsdl.GetWindowFlags) return 0;
    qframe.SetWindowResizable(w->win, on ? 1 : 0);
    int now = (qsdl.GetWindowFlags(w->win) & QSDL_WINDOW_RESIZABLE) != 0;
    w->resizable = now;
    return now == (on != 0);
}

// Bits beyond Window_state_raw's: 1 always on top, 2 resizable.
int64_t Window_frame_state_raw(int64_t h) {
    QWin* w = qwin_get(h);
    if (!w || !qsdl.GetWindowFlags) return 0;
    uint32_t f = qsdl.GetWindowFlags(w->win);
    return ((f & QSDL_WINDOW_ALWAYS_ON_TOP) ? 1 : 0) | ((f & QSDL_WINDOW_RESIZABLE) ? 2 : 0);
}

// The display the window is mostly on (0 the first), or -1.
int64_t Window_display_raw(int64_t h) {
    QWin* w = qwin_get(h);
    if (!w || !qsdl.GetWindowDisplayIndex) return -1;
    return qsdl.GetWindowDisplayIndex(w->win);
}

// How many displays (screens) there are; 0 before a window is opened.
int64_t Window_display_count_raw(void) {
    if (!qsdl.inited || !qframe_load() || !qframe.GetNumVideoDisplays) return 0;
    int n = qframe.GetNumVideoDisplays();
    return n > 0 ? n : 0;
}

// Display `i`: [x, y, width, height, usable x, usable y, usable width,
// usable height] in the screen's coordinates (usable: without the taskbar
// / dock / menu bar). All 0 when there's no such display.
List* Window_display_bounds_raw(int64_t i) {
    int64_t v[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
    if (qsdl.inited && qframe_load() && qframe.GetDisplayBounds && i >= 0) {
        QSdlRect b = { 0, 0, 0, 0 }, u = { 0, 0, 0, 0 };
        if (qframe.GetDisplayBounds((int)i, &b) == 0) {
            v[0] = b.x; v[1] = b.y; v[2] = b.w; v[3] = b.h;
            if (qsdl.GetDisplayUsableBounds && qsdl.GetDisplayUsableBounds((int)i, &u) == 0 && u.w > 0) {
                v[4] = u.x; v[5] = u.y; v[6] = u.w; v[7] = u.h;
            } else {
                v[4] = b.x; v[5] = b.y; v[6] = b.w; v[7] = b.h;
            }
        }
    }
    return qframe_ints(v, 8);
}

// Display `i`'s name ("" when it has none).
String* Window_display_name_raw(int64_t i) {
    const char* n = NULL;
    if (qsdl.inited && qframe_load() && qframe.GetDisplayName && i >= 0) n = qframe.GetDisplayName((int)i);
    return make_String((char*)(n ? n : ""));
}
