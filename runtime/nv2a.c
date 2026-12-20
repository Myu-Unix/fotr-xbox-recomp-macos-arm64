/* The NV2A GPU under D3D: the choice of backend, the vertical blank and the frame shown. See docs/runtime.md
 * ("Graphics").
 *
 * D3D runs as lifted code (it is the game's own library; game code also writes NV2A methods itself and runs
 * prebuilt push buffers), so what is replaced is the hardware under it: the port's own NV2A (runtime/gpu/), behind
 * the backend interface of runtime/nv2a_backend.h. Here: the vertical blank thread, the frame from the AV mode, the
 * overlay composited on the CPU. */
#include "nv2a_backend.h"
#include "kernel.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static const Nv2aBackend *be;
static int g_debug;

int nv2a_debug(void) { return g_debug; }
const char *nv2a_renderer(void) { return be ? be->name : "none"; }

/* Vertical blank every 1/60 s on an absolute schedule. A relative sleep (usleep(16667) after each one) added the
 * wait for the guest lock and the oversleep to every period: measured 51.6 Hz (2026-12-15), so the game's
 * two-vblank flips ran at 25.7 FPS instead of 30. More than a period behind, the schedule restarts from now
 * (no burst of catch-up vblanks). */
static void *vblank_main(void *arg) {
    (void)arg;
    const int64_t period = 16666667;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    int64_t next = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
    for (;;) {
        next += period;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        int64_t now = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
        if (next > now) {
            struct timespec d = {(time_t)((next - now) / 1000000000), (long)((next - now) % 1000000000)};
            nanosleep(&d, NULL);
        } else if (now - next > period) next = now;
        kernel_lock();
        be->vblank();
        kernel_unlock();
    }
    return NULL;
}

int nv2a_av_mode(int *w, int *h, int *pitch, int *bpp) {
    /* Formats (D3DFORMAT, Xbox): 0x12 LIN_A8R8G8B8, 0x1E LIN_X8R8G8B8, 0x11 LIN_R5G6B5, 0x1C LIN_X1R5G5B5. */
    extern uint32_t g_av_format, g_av_pitch;
    if (!g_av_pitch) return 0;
    *bpp = g_av_format == 0x11 ? 16 : g_av_format == 0x1C ? 15 : 32;
    *pitch = (int)g_av_pitch;
    *w = *pitch / (*bpp == 32 ? 4 : 2);
    *h = *w > 640 ? (*w * 9 / 16) : 480;
    return 1;
}

/* The overlay composited on the frame, as the hardware scans it out: over the output rectangle, where the frame's
 * colour equals the colour key if keying is on, the YUY2 source is sampled (nearest) and converted with BT.601. */
static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static uint32_t yuy2_rgb(const uint8_t *src, int pitch, int s, int t) {
    const uint8_t *p = src + (size_t)t * pitch + (size_t)(s & ~1) * 2;
    int y = p[(s & 1) ? 2 : 0] - 16, u = p[1] - 128, v = p[3] - 128;
    int r = (298 * y + 409 * v + 128) >> 8, g = (298 * y - 100 * u - 208 * v + 128) >> 8,
        b = (298 * y + 516 * u + 128) >> 8;
    return 0xFF000000u | (uint32_t)clamp8(r) << 16 | (uint32_t)clamp8(g) << 8 | clamp8(b);
}

static uint32_t *frame_buf;
static size_t frame_cap;

int nv2a_compose(Nv2aFrame *f, uint32_t start, int w, int h, int pitch, int bpp, const Nv2aOverlay *o) {
    if (w <= 8 || h <= 8 || !pitch || !(bpp == 32 || bpp == 16 || bpp == 15) ||
        (uint64_t)start + (uint64_t)pitch * h > NV_VRAM_SIZE) return 0;
    f->rgba = 0; f->scale = 1; f->start = start;
    f->pixels = g_mem + guest_phys(start);
    f->width = w; f->height = h; f->pitch = pitch; f->bpp = bpp;
    if (!o || bpp != 32 || o->format != 0 || o->in_w <= 0 || o->in_h <= 0 || !o->pitch ||
        (uint64_t)o->addr + (uint64_t)o->pitch * (o->in_t + o->in_h) > NV_VRAM_SIZE) return 1;
    if (g_debug) {
        static int n;
        if (n++ % 60 == 0) fprintf(stderr, "[nv2a] overlay 0x%08X %dx%d pitch %u -> (%d,%d) %dx%d key %d %06X\n",
                                   o->addr, o->in_w, o->in_h, o->pitch, o->out_x, o->out_y, o->out_w, o->out_h,
                                   o->color_key_enabled, o->color_key);
    }
    size_t need = (size_t)w * h;
    if (need > frame_cap) { free(frame_buf); frame_buf = malloc(need * 4); frame_cap = need; }
    for (int y = 0; y < h; y++) memcpy(frame_buf + (size_t)y * w, f->pixels + (size_t)y * pitch, (size_t)w * 4);
    const uint8_t *src = g_mem + guest_phys(o->addr);
    for (int y = o->out_y > 0 ? o->out_y : 0; y < o->out_y + o->out_h && y < h; y++) {
        int t = o->in_t + (int)((y - o->out_y) * o->scale_y);
        if (t >= o->in_t + o->in_h) break;
        uint32_t *row = frame_buf + (size_t)y * w;
        for (int x = o->out_x > 0 ? o->out_x : 0; x < o->out_x + o->out_w && x < w; x++) {
            if (o->color_key_enabled && (row[x] & 0xFFFFFF) != o->color_key) continue;
            int s = o->in_s + (int)((x - o->out_x) * o->scale_x);
            if (s >= o->in_s + o->in_w) break;
            row[x] = yuy2_rgb(src, (int)o->pitch, s, t);
        }
    }
    f->pixels = (const uint8_t *)frame_buf;
    f->pitch = w * 4;
    return 1;
}

static int cur_scale = 1;
int nv2a_scale(void) { return cur_scale; }
int nv2a_scale_supported(void) { return be->set_scale != NULL; }
void nv2a_set_scale(int n) {
    n = n < 1 ? 1 : n > 4 ? 4 : n;
    if (n == cur_scale || !be->set_scale) return;
    be->set_scale(n);
    cur_scale = n;
    fprintf(stderr, "[nv2a] resolution scale %dx\n", n);
}
int nv2a_frame(Nv2aFrame *f) { return be->frame(f); }
const char *nv2a_renderer_name(void) { return be ? be->name : "none"; }
void nv2a_dump(FILE *f) {
    if (be && be->dump) be->dump(f);
    else fprintf(f, "  (no state dump for this renderer)\n");
}

void nv2a_init(void) {
    g_debug = getenv("FOTR_NV2A_DEBUG") != NULL;
    be = &nv2a_backend_native;
    const char *sv = getenv("FOTR_SCALE");      /* the resolution scale to start with; the F2 menu changes it */
    if (sv && atoi(sv) > 1 && be->set_scale) cur_scale = atoi(sv) > 4 ? 4 : atoi(sv);
    be->init();
    pthread_t th; pthread_create(&th, NULL, vblank_main, NULL);
}
