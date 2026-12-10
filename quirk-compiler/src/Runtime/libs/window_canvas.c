// Canvases: images a program draws into (render targets), then draws in
// the window as often as it likes — what doesn't change each frame (a
// minimap, a list's rows) drawn once. Included by window.c, after the
// images (a canvas is an image slot: qimgs, drawn by Window_image_draw_raw).
//
// A canvas is made at the window's scale (its texture `sc` pixels per
// logical one), so what's drawn into it is as sharp as the window. While
// it's drawn into, the renderer's view is the canvas's: SDL keeps the
// window's own scale, viewport and clip and puts them back after.
//
// The GPU can lose what canvases hold (Direct3D after a lock screen or a
// display change: SDL's RENDER_TARGETS_RESET): qwin_targets_gen counts
// those, and a canvas made or drawn before is to be drawn again.

static struct {
    int loaded;
    int (*SetRenderTarget)(void*, void*);
    int (*RenderTargetSupported)(void*);
} qcv;

#define QSDL_TEXTUREACCESS_TARGET 2

static int qcv_load(void) {
    if (qcv.loaded) return qcv.loaded == 1;
    qcv.loaded = -1;
    if (qsdl.loaded != 1) return 0;
    *(void**)&qcv.SetRenderTarget = dlsym(qsdl.lib, "SDL_SetRenderTarget");
    *(void**)&qcv.RenderTargetSupported = dlsym(qsdl.lib, "SDL_RenderTargetSupported");
    if (qcv.SetRenderTarget && qcv.RenderTargetSupported) qcv.loaded = 1;
    return qcv.loaded == 1;
}

// Back to drawing in the window.
static void qwin_canvas_end(QWin* w) {
    if (!w->target) return;
    w->target = 0;
    if (qcv_load()) qcv.SetRenderTarget(w->ren, NULL);
}

// A canvas of `width` x `height` logical pixels for window `h`: its image
// handle, or -1 (the renderer can't draw into images; too many images).
int64_t Window_canvas_new_raw(int64_t h, int64_t width, int64_t height) {
    QWin* w = qwin_get(h);
    if (!w) return -1;
    if (!qcv_load() || !qcv.RenderTargetSupported(w->ren)) { qwin_set_err("this renderer can't draw into images"); return -1; }
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    float sc = w->scale > 0 ? w->scale : 1.0f;
    int pw = (int)ceilf((float)width * sc), ph = (int)ceilf((float)height * sc);
    void* tex = qsdl.CreateTexture(w->ren, QSDL_PIXELFORMAT_ARGB8888, QSDL_TEXTUREACCESS_TARGET, pw, ph);
    if (!tex) { qwin_set_err("can't make a canvas that size"); return -1; }
    int slot = -1;
    for (int i = 0; i < QIMG_MAX && slot < 0; i++) if (!qimgs[i].used) slot = i;
    if (slot < 0) { qsdl.DestroyTexture(tex); snprintf(qwin_err, sizeof qwin_err, "too many images"); return -1; }
    qimgs[slot].used = 1;
    qimgs[slot].win = h;
    qimgs[slot].tex = tex;
    qimgs[slot].w = (int)width;
    qimgs[slot].h = (int)height;
    qimgs[slot].sc = sc;
    qimgs[slot].target = 1;
    qsdl.SetTextureBlendMode(tex, QSDL_BLENDMODE_BLEND);
    return qimg_handle(slot);
}

// Draw into canvas `img` from now on (`clear`: made transparent first);
// img -1: into the window again. 1 ok, 0 not a canvas of this window.
int64_t Window_canvas_target_raw(int64_t h, int64_t img, int64_t clear) {
    QWin* w = qwin_get(h);
    if (!w) return 0;
    if (img < 0) { qwin_canvas_end(w); return 1; }
    img = qimg_slot(img);
    if (img < 0 || !qimgs[img].target || qimgs[img].win != h || !qcv_load()) return 0;
    if (qcv.SetRenderTarget(w->ren, qimgs[img].tex) != 0) return 0;
    w->target = (int)img + 1;
    float sc = qimgs[img].sc;
    if (qsdl.RenderSetScale) qsdl.RenderSetScale(w->ren, sc, sc);
    qsdl.RenderSetClipRect(w->ren, NULL);
    if (clear) {
        qsdl.SetRenderDrawBlendMode(w->ren, 0);
        qsdl.SetRenderDrawColor(w->ren, 0, 0, 0, 0);
        qsdl.RenderClear(w->ren);
        qsdl.SetRenderDrawBlendMode(w->ren, QSDL_BLENDMODE_BLEND);
        qsdl.SetRenderDrawColor(w->ren, w->r, w->g, w->b, w->a);
    }
    return 1;
}

// How many times the GPU has lost what canvases held (see the top).
int64_t Window_canvas_gen_raw(void) {
    return qwin_targets_gen;
}
