/* Frame rate (runtime/framerate.h).
 *
 * The game asks D3D for 30 FPS: its device set-up (0xCE1A0) fills D3DPRESENT_PARAMETERS on its stack with
 * FullScreen_PresentationInterval (+0x30) = 0x80000002, D3DPRESENT_INTERVAL_TWO_IMMEDIATE (a flip every second
 * vertical blank; a frame that comes late is shown at once). Its simulation runs on a variable time step: the frame
 * timer (0xD6950, called by the frame function 0xD6710) takes the QueryPerformanceCounter difference since the last
 * frame, in seconds, clamped to 0.1 s (1.0 / 10.0), and also keeps a 30 Hz tick count (running time * 30, rounded,
 * at +0x54 of that object).
 *
 * D3D keeps the interval in a global, 0x19F024 (D3D_CDevice_InitializeFrameBuffers 0x1975A0 copies it there from
 * the parameters), and reads it again at every D3DDevice_Swap when it writes the flip to the push buffer (0x192720,
 * 0x192818, 0x19295E, 0x1929C0). So it can change while the game runs: framerate_set_60 (the F2 menu) asks for a
 * change and the next Swap, on the guest thread, writes 0x80000001 (ONE_IMMEDIATE) or the game's own value back.
 *
 * Off by default (FOTR_60FPS=1 or fotr.ini `60fps = 1` turns it on; 30 FPS is the original): when on, it also rewrites the interval in the parameters when the game creates its
 * device, Direct3D_CreateDevice (0x194FC0, LTCG: ppDevice in ecx, BehaviorFlags in eax, then stdcall Adapter,
 * DeviceType, hFocusWindow, pPresentationParameters, `ret 0x10`).
 *
 * FOTR_FPSLOG=1 prints the game's D3DDevice_Swap rate to stderr every 5 seconds (wall clock), with the frame time
 * split into outside Swap and inside it (runtime/cheats.c wraps Swap and calls both hooks). It also reports each long
 * frame (from one Swap to the next, over FOTR_FPSLOG_MS, default 70 ms) with the time spent meanwhile in the host
 * operations of runtime/fotr_perf.h (shader compiles, pipelines, textures, surfaces, GPU waits, file I/O). Those
 * nest (texture creation happens inside texture binding, GPU waits inside surface work) and the renderer ones run on
 * the PFIFO thread, so they overlap the frame rather than add up to it.
 *
 * FOTR_FIXED_STEP=1 makes the game's time a function of its frame count, for runs that must be repeatable (frame
 * comparison between renderers, tools/frame_compare.py): the frame timer's step is exactly 1/30 s (1/60 s at
 * 60 FPS) whatever the host took, and the CRT's random seed, which the game takes from GetTickCount at start-up
 * (0xD71EB, in 0xD7030), is 0. The timer object (0xD6950, stdcall, the object at [esp+4]; observed):
 *   +0x60 QueryPerformanceCounter now, +0x68 the previous one, +0x70 the difference (int64), +0x78 their sum,
 *   +0x80 seconds per count (float), +0x50 this frame's step in seconds (float, clamped to 0.1), +0x48 and +0x4C
 *   running sums of the steps (float), +0x54 round(+0x4C * 30) (the 30 Hz tick count; 30.0 at 0x1D4790).
 * Movies (XMV) keep reading the real clock. */
#include "framerate.h"
#include "x86.h"
#include "guest.h"
#include "fotr_perf.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <pthread.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>
#include <execinfo.h>
#include <dlfcn.h>
#include <math.h>

#define D3D_PRESENTATION_INTERVAL 0x19F024u
#define INTERVAL_ONE_IMMEDIATE    0x80000001u

static volatile int fps60 = -1;            /* -1: not read from FOTR_60FPS yet */
static uint32_t game_interval;             /* what the game asked for (0: device not created yet) */

int framerate_60(void) {
    if (fps60 < 0) { const char *e = getenv("FOTR_60FPS"); fps60 = e && *e && *e != '0'; }   /* 30 FPS unless FOTR_60FPS=1 */
    return fps60;
}

void framerate_set_60(int on) { framerate_60(); fps60 = !!on; }

void f_00194FC0_lifted(Cpu *c);
void f_000D6950_lifted(Cpu *c);
void f_00077F9C_lifted(Cpu *c);

int framerate_fixed_step(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("FOTR_FIXED_STEP"); on = e && *e && *e != '0'; }
    return on;
}

static float rdf(uint32_t a) { float f; uint32_t v = R32(a); memcpy(&f, &v, 4); return f; }
static void wrf(uint32_t a, float f) { uint32_t v; memcpy(&v, &f, 4); W32(a, v); }

/* 0xD6950 the frame timer (FOTR_FIXED_STEP): the game's own update, then its step replaced by the fixed one */
void f_000D6950(Cpu *c) {
    if (!framerate_fixed_step()) { f_000D6950_lifted(c); return; }
    uint32_t o = R32(c->esp + 4);
    float s48 = rdf(o + 0x48), s4c = rdf(o + 0x4C);
    uint64_t sum = R64(o + 0x78);
    f_000D6950_lifted(c);
    float step = framerate_60() ? 1.0f / 60.0f : 1.0f / 30.0f, per = rdf(o + 0x80);
    uint64_t counts = per > 0 ? (uint64_t)(step / per + 0.5f) : 0;
    W64(o + 0x70, counts);
    W64(o + 0x78, sum + counts);
    wrf(o + 0x50, step);
    wrf(o + 0x48, s48 + step);
    float t = s4c + step;
    wrf(o + 0x4C, t);
    W32(o + 0x54, (uint32_t)(int32_t)nearbyintf((float)((double)t * (double)rdf(0x1D4790))));   /* x87: round to even */
}

/* 0x77F9C srand (FOTR_FIXED_STEP): the start-up seed from GetTickCount becomes 0; other seeds (scripts) are kept */
void f_00077F9C(Cpu *c) {
    if (framerate_fixed_step() && R32(c->esp) == 0xD71FBu) {
        static int said;
        if (!said++) fprintf(stderr, "[framerate] fixed step: random seed 0x%04X -> 0\n", R32(c->esp + 4));
        W32(c->esp + 4, 0);
    }
    f_00077F9C_lifted(c);
}

/* 0x194FC0 Direct3D_CreateDevice */
void f_00194FC0(Cpu *c) {
    uint32_t pp = R32(c->esp + 0x10);
    uint32_t was = R32(pp + 0x30);
    game_interval = was;
    if (framerate_60()) {
        W32(pp + 0x30, INTERVAL_ONE_IMMEDIATE);
        fprintf(stderr, "[framerate] presentation interval 0x%08X -> 0x80000001 (60 FPS)\n", was);
    }
    f_00194FC0_lifted(c);
}

/* At each Swap, before D3D reads the interval: apply the setting if it changed */
static void apply_interval(void) {
    if (!game_interval) return;
    uint32_t want = framerate_60() ? INTERVAL_ONE_IMMEDIATE : game_interval, now = R32(D3D_PRESENTATION_INTERVAL);
    if (now == want) return;
    W32(D3D_PRESENTATION_INTERVAL, want);
    fprintf(stderr, "[framerate] presentation interval 0x%08X -> 0x%08X (%s)\n", now, want,
            want == INTERVAL_ONE_IMMEDIATE ? "60 FPS" : "the game's own");
}

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

static double in_swap, out_swap, swap_start, swap_end, last_in_swap;

/* One line per frame longer than the threshold, with what the host did meanwhile */
static void long_frame(unsigned swap, double frame, double outside) {
    static double ms = -1, prev_t[PERF_N];
    static unsigned prev_n[PERF_N];
    static const char *const name[PERF_N] = PERF_NAMES;
    if (ms < 0) { const char *e = getenv("FOTR_FPSLOG_MS"); ms = e ? atof(e) : 70; }
    double t[PERF_N]; unsigned n[PERF_N];
    for (int i = 0; i < PERF_N; i++) { t[i] = fotr_perf_t[i]; n[i] = fotr_perf_n[i]; }
    if (frame * 1000 >= ms) {
        char buf[512]; int k = 0;
        for (int i = 0; i < PERF_N; i++)
            if (n[i] != prev_n[i] && (t[i] - prev_t[i]) * 1000 >= 0.5)
                k += snprintf(buf + k, sizeof buf - k, ", %s %.1f ms (%u)", name[i], (t[i] - prev_t[i]) * 1000,
                              n[i] - prev_n[i]);
        buf[k] = 0;
        fprintf(stderr, "[framerate] long frame at swap %u: %.1f ms (%.1f outside Swap, %.1f in it)%s\n", swap,
                frame * 1000, outside * 1000, last_in_swap * 1000, buf);
    }
    for (int i = 0; i < PERF_N; i++) { prev_t[i] = t[i]; prev_n[i] = n[i]; }
}

void framerate_swap_done(void) {
    double t = now_s();
    in_swap += t - swap_start;
    last_in_swap = t - swap_start;
    swap_end = t;
}

/* Stall watchdog (FOTR_FPSLOG=1): when the thread that swaps has not swapped for 150 ms, it is interrupted every
 * 40 ms and its call chain of game functions (lifted f_X / o_X symbols) printed, innermost first. */
static pthread_t swap_thread;
static volatile int have_swap_thread;
static volatile double last_swap_at;

static void stall_sig(int sig) {
    (void)sig;
    void *pcs[64];
    int n = backtrace(pcs, 64);
    char line[1024]; int k = snprintf(line, sizeof line, "[framerate] stalled %.0f ms in:",
                                     (now_s() - last_swap_at) * 1000);
    for (int i = 2; i < n && k < (int)sizeof line - 16; i++) {
        Dl_info di;
        if (dladdr(pcs[i], &di) && di.dli_sname && (di.dli_sname[0] == 'f' || di.dli_sname[0] == 'o') &&
            di.dli_sname[1] == '_')
            k += snprintf(line + k, sizeof line - k, " %s", di.dli_sname + 2);
        else if (dladdr(pcs[i], &di) && di.dli_sname && i < 8)
            k += snprintf(line + k, sizeof line - k, " [%s]", di.dli_sname);
    }
    line[k++] = '\n';
    write(2, line, k);
}

static void *watchdog(void *arg) {
    (void)arg;
    for (;;) {
        usleep(40000);
        if (have_swap_thread && last_swap_at > 0 && now_s() - last_swap_at > 0.150)
            pthread_kill(swap_thread, SIGUSR2);
    }
    return NULL;
}

static volatile double any_swap_at;
static volatile unsigned swap_count;
double framerate_last_swap(void) { return any_swap_at; }
unsigned framerate_swaps(void) { return swap_count; }

void framerate_swap(void) {
    static int log = -1;
    static unsigned n, total, missed, faults0;
    static double t0, worst;
    apply_interval();
    swap_start = now_s();
    any_swap_at = swap_start; swap_count++;
    if (swap_end > 0) out_swap += swap_start - swap_end;
    if (log < 0) {
        const char *e = getenv("FOTR_FPSLOG"); log = e && *e && *e != '0'; t0 = now_s();
        if (log) {
            swap_thread = pthread_self(); have_swap_thread = 1;
            signal(SIGUSR2, stall_sig);
            pthread_t th; pthread_create(&th, NULL, watchdog, NULL);
        }
    }
    if (!log) return;
    last_swap_at = swap_start;
    static double prev_start;
    n++; total++;
    if (prev_start > 0) {
        double f = swap_start - prev_start;
        long_frame(total, f, swap_start - swap_end);
        if (f > 0.0175) missed++;          /* longer than one 60 Hz vblank (plus margin) */
        if (f > worst) worst = f;
    }
    prev_start = swap_start;
    double t = now_s();
    if (t - t0 >= 5.0) {
        fprintf(stderr, "[framerate] %.1f swaps/s (swap %u): %.1f ms a frame outside Swap, %.1f ms in it; "
                "%u over 17.5 ms, worst %.1f ms; %u write faults\n",
                n / (t - t0), total, out_swap * 1000 / n, in_swap * 1000 / n, missed, worst * 1000,
                phys_track_faults - faults0);
        faults0 = phys_track_faults;
        n = 0; t0 = t; in_swap = out_swap = 0; missed = 0; worst = 0;
    }
}
