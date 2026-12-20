/* The window: the frame the NV2A scans out, shown in an SDL3 window on the main thread (macOS requires it).
 * The guest runs on other threads; this loop only reads the frame (runtime/nv2a.c, nv2a_frame) about 60 times a
 * second, uploads it to a texture and presents it, letterboxed to the window.
 *
 * It also reads the host's input for XInputGetState (runtime/xinput.c): the first SDL3 gamepad, else the keyboard:
 *   left stick WASD, right stick arrow keys, D-pad T F G H, A Space, B E, X Q, Y R, Black C, White Z,
 *   LT Left Shift, RT Right Shift (or Tab), START Return, BACK Escape or Backspace, thumb clicks V and B.
 *
 * An overlay in the top-left corner shows the project name and the game's frame rate (flips, i.e. changes of the
 * scanned-out buffer, per second; not the window's refresh), the GPU, the rendering path, the platform and the
 * settings below. F1 shows or hides it.
 *
 * F2, or on a gamepad Back+Start or the touchpad click, opens the settings menu, a Dear ImGui window
 * (runtime/settings_ui.cpp) driven by gamepad, keyboard or mouse. The game gets no input while it is open, nor after
 * it closes until every button and key is released (the B that closed it does not reach the game).
 *   Resolution scale  1x-4x: the GPU renders the game's surfaces at that multiple of their size (runtime/nv2a.c; the
 *                     renderer supports 1x only, for now), shown at the window's resolution.
 *   Frame rate        30 FPS (the game's own: a flip every second vblank) or 60 FPS (every vblank;
 *                     runtime/framerate.c). Applied at the game's next frame.
 *   Debug log         on: the game's debug output (OutputDebugStringA, DbgPrint; runtime/debuglog.c) in a panel at
 *                     the bottom. It always goes to stderr.
 *   Widescreen        4:3 or 16:9: the game's own widescreen mode (runtime/widescreen.c), which widens the
 *                     horizontal field of view; its 640x480 frame is anamorphic and shown stretched to 16:9.
 *                     Applied at the game's next frame.
 *   Arena warp        Frodo, Aragorn or Gandalf: the game's next area change (a door, an area exit) goes to that
 *                     unused combat test arena instead (runtime/cheats.c). Once; back to off when done.
 *
 *   FOTR_WINDOW=0            no window (headless, as before)
 *   FOTR_SCALE=n             resolution scale to start with (1-4, default 1)
 *   FOTR_60FPS=0             30 FPS, as the original (60 FPS is the default)
 *   FOTR_WIDESCREEN=1        16:9 from the start (the game boots in widescreen, as on a console set to it)
 *   FOTR_DEBUGLOG=1          debug log panel shown from the start
 *   FOTR_SHOT=dir[:seconds]  also write the frame as dir/NNNN.bmp every few seconds (default 5)
 *   FOTR_SHOT_AT=list        write the frame presented by given D3DDevice_Swap calls as dir/sNNNNNN.bmp (in
 *                            FOTR_SHOT's dir; no timed shots then unless FOTR_SHOT gives seconds). The list: swap
 *                            numbers and ranges with a step, e.g. 900,1200-3000/300. At each, the game's thread
 *                            stops after the Swap until the frame shown has stayed the same for 150 ms (the GPU done
 *                            with it), so the shot is the frame that Swap presented on either renderer. With
 *                            FOTR_FIXED_STEP=1 (runtime/framerate.c) the same swap shows the same game state in
 *                            every run: tools/frame_compare.py. */
#include "watchdog.h"
#include "display.h"
#include "nv2a.h"
#include "apu.h"
#include "debuglog.h"
#include "cheats.h"
#include "framerate.h"
#include "widescreen.h"
#include "settings_ui.h"
#include "config.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <pthread.h>
#include <time.h>
#include "kernel.h"
#include <sys/sysctl.h>
#include <sys/utsname.h>

/* Set by the renderer once it has chosen a Vulkan device: xemu's (pgraph/vk/instance.c) or the port's own
 * (runtime/gpu/vk.c) */
char fotr_gpu_name[128], fotr_gpu_api[128];
/* Set by the audio backend once its output is open (runtime/audio/apu.c): the F1 overlay's audio line */
char fotr_audio_out[128];

/* "macOS 27.2, arm64 (Apple M1)" */
static void platform_text(char *out, size_t n) {
    char os[64] = "", cpu[128] = "";
    size_t len = sizeof os;
    sysctlbyname("kern.osproductversion", os, &len, NULL, 0);
    len = sizeof cpu;
    sysctlbyname("machdep.cpu.brand_string", cpu, &len, NULL, 0);
    struct utsname u;
    uname(&u);
    snprintf(out, n, "Platform: macOS %s, %s%s%s%s", os[0] ? os : "?", u.machine, cpu[0] ? " (" : "", cpu,
             cpu[0] ? ")" : "");
}

static pthread_mutex_t pad_lock = PTHREAD_MUTEX_INITIALIZER;
static HostPad pad_state;
static SDL_Gamepad *gamepad;

void host_pad_get(HostPad *p) {
    pthread_mutex_lock(&pad_lock);
    *p = pad_state;
    pthread_mutex_unlock(&pad_lock);
}

static int16_t axis_up(int v) { return (int16_t)(v <= -32767 ? 32767 : -v); }   /* SDL: down is +; Xbox: up is + */

static int pad_idle(const HostPad *p);
static int hold_input;   /* after the menu closes: the game gets nothing until all is released */

/* open: the settings menu is open. The game gets nothing then, nor after it closes while something is still held */
static void read_input(int open) {
    HostPad p;
    memset(&p, 0, sizeof p);
    if (gamepad) {
        static const SDL_GamepadButton digital[8] = {
            SDL_GAMEPAD_BUTTON_DPAD_UP, SDL_GAMEPAD_BUTTON_DPAD_DOWN, SDL_GAMEPAD_BUTTON_DPAD_LEFT,
            SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_BACK,
            SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK };
        for (int i = 0; i < 8; i++)
            if (SDL_GetGamepadButton(gamepad, digital[i])) p.buttons |= (uint16_t)(1u << i);
        static const SDL_GamepadButton analog[6] = {
            SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH,
            SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER };      /* Black, White */
        for (int i = 0; i < 6; i++) p.analog[i] = SDL_GetGamepadButton(gamepad, analog[i]) ? 0xFF : 0;
        p.analog[6] = (uint8_t)(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) >> 7);
        p.analog[7] = (uint8_t)(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) >> 7);
        p.thumbs[0] = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTX);
        p.thumbs[1] = axis_up(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_LEFTY));
        p.thumbs[2] = SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTX);
        p.thumbs[3] = axis_up(SDL_GetGamepadAxis(gamepad, SDL_GAMEPAD_AXIS_RIGHTY));
    }
    const bool *k = SDL_GetKeyboardState(NULL);
    static const SDL_Scancode kdig[8][2] = {
        { SDL_SCANCODE_T, 0 }, { SDL_SCANCODE_G, 0 }, { SDL_SCANCODE_F, 0 }, { SDL_SCANCODE_H, 0 },
        { SDL_SCANCODE_RETURN, 0 }, { SDL_SCANCODE_ESCAPE, SDL_SCANCODE_BACKSPACE },
        { SDL_SCANCODE_V, 0 }, { SDL_SCANCODE_B, 0 } };
    for (int i = 0; i < 8; i++)
        if (k[kdig[i][0]] || (kdig[i][1] && k[kdig[i][1]])) p.buttons |= (uint16_t)(1u << i);
    static const SDL_Scancode kana[8][2] = {
        { SDL_SCANCODE_SPACE, 0 }, { SDL_SCANCODE_E, 0 }, { SDL_SCANCODE_Q, 0 }, { SDL_SCANCODE_R, 0 },
        { SDL_SCANCODE_C, 0 }, { SDL_SCANCODE_Z, 0 }, { SDL_SCANCODE_LSHIFT, 0 },
        { SDL_SCANCODE_RSHIFT, SDL_SCANCODE_TAB } };
    for (int i = 0; i < 8; i++)
        if (k[kana[i][0]] || (kana[i][1] && k[kana[i][1]])) p.analog[i] = 0xFF;
    int lx = k[SDL_SCANCODE_D] - k[SDL_SCANCODE_A], ly = k[SDL_SCANCODE_W] - k[SDL_SCANCODE_S];
    int rx = k[SDL_SCANCODE_RIGHT] - k[SDL_SCANCODE_LEFT], ry = k[SDL_SCANCODE_UP] - k[SDL_SCANCODE_DOWN];
    if (lx) p.thumbs[0] = (int16_t)(lx * 32767);
    if (ly) p.thumbs[1] = (int16_t)(ly * 32767);
    if (rx) p.thumbs[2] = (int16_t)(rx * 32767);
    if (ry) p.thumbs[3] = (int16_t)(ry * 32767);
    if (open) hold_input = 1;
    else if (hold_input && pad_idle(&p)) hold_input = 0;
    if (hold_input) memset(&p, 0, sizeof p);
    pthread_mutex_lock(&pad_lock);
    pad_state = p;
    pthread_mutex_unlock(&pad_lock);
}

/* FOTR_SHOT_AT: shots by swap number. The guest thread waits in display_swap_done; this thread takes the shot. */
static struct { unsigned a, b, step; } shot_at[64];
static int nshot_at;
static pthread_mutex_t cap_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cap_cv = PTHREAD_COND_INITIALIZER;
static unsigned cap_req, cap_done;          /* the swap asked for, the last one written (under cap_mu) */
static int display_up;                      /* display_run is looping: someone will take the shot */

static void parse_shot_at(const char *v) {
    while (v && *v && nshot_at < 64) {
        char *e;
        unsigned a = (unsigned)strtoul(v, &e, 10), b = a, step = 1;
        if (*e == '-') { b = (unsigned)strtoul(e + 1, &e, 10); if (*e == '/') step = (unsigned)strtoul(e + 1, &e, 10); }
        if (a && b >= a && step) { shot_at[nshot_at].a = a; shot_at[nshot_at].b = b; shot_at[nshot_at].step = step; nshot_at++; }
        v = *e == ',' ? e + 1 : NULL;
    }
}

static int shot_wanted(unsigned swap) {
    for (int i = 0; i < nshot_at; i++)
        if (swap >= shot_at[i].a && swap <= shot_at[i].b && (swap - shot_at[i].a) % shot_at[i].step == 0) return 1;
    return 0;
}

void display_swap_done(unsigned swap) {
    if (!nshot_at || !display_up || !shot_wanted(swap)) return;
    kernel_unlock();                         /* the GPU, the vblank and the DPCs go on without the game's thread */
    pthread_mutex_lock(&cap_mu);
    cap_req = swap;
    struct timespec dl; clock_gettime(CLOCK_REALTIME, &dl); dl.tv_sec += 10;
    while (cap_done != swap && display_up)
        if (pthread_cond_timedwait(&cap_cv, &cap_mu, &dl)) { fprintf(stderr, "[display] shot at swap %u: timed out\n", swap); break; }
    pthread_mutex_unlock(&cap_mu);
    kernel_lock();
}

static uint64_t frame_hash(const Nv2aFrame *f) {
    uint64_t h = 1469598103934665603ull ^ f->start;
    int bytes = f->width * (f->rgba || f->bpp == 32 ? 4 : 2);
    for (int y = 0; y < f->height; y++) {
        const uint32_t *p = (const uint32_t *)(f->pixels + (size_t)y * f->pitch);
        for (int x = 0; x < bytes / 4; x++) h = (h ^ p[x]) * 1099511628211ull;
    }
    return h;
}

static void write_bmp(const char *path, const Nv2aFrame *f) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return;
    int w = f->width, h = f->height, row = w * 3, pad = (4 - row % 4) % 4;
    uint32_t size = 54 + (uint32_t)(row + pad) * h;
    uint8_t hd[54] = { 'B', 'M' };
    memcpy(hd + 2, &size, 4); hd[10] = 54; hd[14] = 40;
    memcpy(hd + 18, &w, 4); memcpy(hd + 22, &h, 4); hd[26] = 1; hd[28] = 24;
    fwrite(hd, 1, 54, fp);
    uint8_t *line = malloc((size_t)row + 3);
    for (int y = h - 1; y >= 0; y--) {
        const uint8_t *src = f->pixels + (size_t)y * f->pitch;
        for (int x = 0; x < w; x++) {
            uint8_t r, g, b;
            if (f->rgba) { r = src[4 * x]; g = src[4 * x + 1]; b = src[4 * x + 2]; }
            else if (f->bpp == 32) { b = src[4 * x]; g = src[4 * x + 1]; r = src[4 * x + 2]; }
            else {
                uint16_t p = (uint16_t)(src[2 * x] | src[2 * x + 1] << 8);
                if (f->bpp == 16) { r = (uint8_t)((p >> 11) << 3); g = (uint8_t)(((p >> 5) & 63) << 2); b = (uint8_t)((p & 31) << 3); }
                else { r = (uint8_t)(((p >> 10) & 31) << 3); g = (uint8_t)(((p >> 5) & 31) << 3); b = (uint8_t)((p & 31) << 3); }
            }
            line[3 * x] = b; line[3 * x + 1] = g; line[3 * x + 2] = r;
        }
        memset(line + row, 0, (size_t)pad);
        fwrite(line, 1, (size_t)(row + pad), fp);
    }
    free(line);
    fclose(fp);
}

/* ---- settings menu (F2; runtime/settings_ui.cpp) */
static int show_debuglog;

/* Gamepad: Start with Back held (or Back with Start held), or the touchpad click (PlayStation pads; the game has no
 * use for it). Not Guide: macOS gives that button to Game Center (and its overlay), even with Game Center off. */
static int menu_chord(const SDL_Event *e) {
    if (e->type != SDL_EVENT_GAMEPAD_BUTTON_DOWN || !gamepad || e->gbutton.which != SDL_GetGamepadID(gamepad)) return 0;
    if (e->gbutton.button == SDL_GAMEPAD_BUTTON_TOUCHPAD) return 1;
    if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) return SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_BACK);
    if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) return SDL_GetGamepadButton(gamepad, SDL_GAMEPAD_BUTTON_START);
    return 0;
}

static int pad_idle(const HostPad *p) {
    if (p->buttons) return 0;
    for (int i = 0; i < 8; i++) if (p->analog[i] > 0x20) return 0;
    return 1;
}

/* "2x (1280x960)": the scale and the size the game is rendered at (base: the game's own size) */
static void scale_text(char *out, size_t n, int bw, int bh) {
    int sc = nv2a_scale();
    if (bw > 0) snprintf(out, n, "%dx (%dx%d)", sc, bw * sc, bh * sc);
    else snprintf(out, n, "%dx", sc);
}

static void draw_text_box(SDL_Renderer *ren, float x, float y, char lines[][192], int n, int highlight) {
    size_t wmax = 0;
    for (int i = 0; i < n; i++) wmax = strlen(lines[i]) > wmax ? strlen(lines[i]) : wmax;
    SDL_FRect box = { x, y, 8.0f * (float)wmax + 12, n * 12.0f + 6 };
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 170);
    SDL_RenderFillRect(ren, &box);
    for (int i = 0; i < n; i++) {
        if (i == highlight) SDL_SetRenderDrawColor(ren, 255, 214, 90, 255);
        else SDL_SetRenderDrawColor(ren, 230, 230, 230, 255);
        SDL_RenderDebugText(ren, x + 6, y + 5 + 12.0f * i, lines[i]);
    }
}

int display_run(int (*running)(void)) {
    const char *dv = getenv("FOTR_DEBUGLOG");
    show_debuglog = dv && strcmp(dv, "0");
    const char *wv = getenv("FOTR_WINDOW");
    int window = !(wv && !strcmp(wv, "0"));
    char shot_dir[512] = ""; int shot_every = 5, shot_n = 0;
    const char *sv = getenv("FOTR_SHOT");
    if (sv) {
        snprintf(shot_dir, sizeof shot_dir, "%s", sv);
        char *colon = strrchr(shot_dir, ':');
        if (colon) { *colon = 0; shot_every = atoi(colon + 1) > 0 ? atoi(colon + 1) : 5; }
        mkdir(shot_dir, 0755);
        if (getenv("FOTR_SHOT_AT")) {
            parse_shot_at(getenv("FOTR_SHOT_AT"));
            if (!colon) shot_every = 0;                    /* shots by swap only */
        }
    }
    display_up = nshot_at > 0;
    uint64_t cap_t0 = 0, cap_same_since = 0, cap_hash = 0;
    unsigned cap_seen = 0;
    SDL_Window *win = NULL; SDL_Renderer *ren = NULL; SDL_Texture *tex = NULL;
    int tw = 0, th = 0, tbpp = 0, twide = -1;
    if (window) {
        SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");       /* Ctrl-C is the watchdog's (runtime/watchdog.c) */
        if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) { fprintf(stderr, "[display] SDL_Init: %s\n", SDL_GetError()); window = 0; }
        else {
            win = SDL_CreateWindow("FOTR-RE-RESEARCH", 1280, widescreen() ? 720 : 960, SDL_WINDOW_RESIZABLE);
            ren = win ? SDL_CreateRenderer(win, NULL) : NULL;
            if (!ren) { fprintf(stderr, "[display] no window: %s\n", SDL_GetError()); window = 0; }
            else { SDL_SetRenderVSync(ren, 1); settings_ui_init(win, ren); }
        }
    }
    uint64_t last_shot = SDL_GetTicks();
    const char *ov = getenv("FOTR_OVERLAY");               /* fotr.ini's `overlay`; F1 and the F2 menu save it */
    int overlay = !(ov && !strcmp(ov, "0")), flips = 0;
    uint32_t last_start = 0;
    uint64_t fps_t0 = SDL_GetTicks();
    char fps_text[64] = "FOTR-RE-RESEARCH", platform[256], lines[8][192], sc[64];
    int base_w = 0, base_h = 0;
    platform_text(platform, sizeof platform);
    while (running()) {
        if (watchdog_quit_requested()) return 0;              /* Ctrl-C, as closing the window */
        if (window) {
            SDL_Event e;
            while (SDL_PollEvent(&e)) {
                if (e.type == SDL_EVENT_QUIT) return 0;
                if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_F1 && !e.key.repeat) {
                    overlay = !overlay;
                    config_set_int("overlay", overlay);
                }
                else if ((e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_F2 && !e.key.repeat) ||
                         menu_chord(&e))
                    settings_ui_set_open(!settings_ui_is_open());
                else settings_ui_event(&e);
                if (e.type == SDL_EVENT_GAMEPAD_ADDED && !gamepad) {
                    gamepad = SDL_OpenGamepad(e.gdevice.which);
                    if (gamepad) fprintf(stderr, "[display] gamepad: %s\n", SDL_GetGamepadName(gamepad));
                    settings_ui_set_gamepad(gamepad);
                }
                if (e.type == SDL_EVENT_GAMEPAD_REMOVED && gamepad &&
                    e.gdevice.which == SDL_GetGamepadID(gamepad)) {
                    SDL_CloseGamepad(gamepad);
                    gamepad = NULL;
                    settings_ui_set_gamepad(NULL);
                }
            }
            read_input(settings_ui_is_open());   /* nothing reaches the game while the menu is open, nor until all is released */
        }
        Nv2aFrame f;
        int have = nv2a_frame(&f);
        if (have && f.start != last_start) { flips++; last_start = f.start; }
        uint64_t now = SDL_GetTicks();
        if (now - fps_t0 >= 1000) {
            snprintf(fps_text, sizeof fps_text, "FOTR-RE-RESEARCH  %.0f FPS", flips * 1000.0 / (double)(now - fps_t0));
            flips = 0; fps_t0 = now;
        }
        if (have && window) {
            int fmtkey = f.rgba ? 1 : f.bpp;
            int wide = widescreen();
            if (f.width != tw || f.height != th || fmtkey != tbpp || wide != twide) {
                if (tex) SDL_DestroyTexture(tex);
                SDL_PixelFormat fmt = f.rgba ? SDL_PIXELFORMAT_XBGR8888 : f.bpp == 32 ? SDL_PIXELFORMAT_XRGB8888 :
                                      f.bpp == 16 ? SDL_PIXELFORMAT_RGB565 : SDL_PIXELFORMAT_XRGB1555;
                tex = SDL_CreateTexture(ren, fmt, SDL_TEXTUREACCESS_STREAMING, f.width, f.height);
                SDL_SetTextureScaleMode(tex, f.scale > 1 ? SDL_SCALEMODE_LINEAR : SDL_SCALEMODE_NEAREST);
                /* logical coordinates stay the game's own size (overlay text at the same size at every scale) */
                /* in widescreen the anamorphic frame is stretched to 16:9 (640x480 -> 853x480) */
                int lw = wide ? (f.height / f.scale * 16 + 4) / 9 : f.width / f.scale;
                SDL_SetRenderLogicalPresentation(ren, lw, f.height / f.scale, SDL_LOGICAL_PRESENTATION_LETTERBOX);
                tw = f.width; th = f.height; tbpp = fmtkey; twide = wide;
            }
            base_w = f.width / f.scale; base_h = f.height / f.scale;
            SDL_UpdateTexture(tex, NULL, f.pixels, f.pitch);
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            SDL_RenderClear(ren);
            SDL_RenderTexture(ren, tex, NULL, NULL);
            uint32_t log_total = 0;
            char log[6][DEBUGLOG_LINE];
            int log_n = debuglog_last(log, show_debuglog ? 6 : 0, &log_total);
            scale_text(sc, sizeof sc, base_w, base_h);
            if (overlay) {
                snprintf(lines[0], sizeof lines[0], "%s", fps_text);
                snprintf(lines[1], sizeof lines[1], "GPU: %s", fotr_gpu_name[0] ? fotr_gpu_name : "?");
                snprintf(lines[2], sizeof lines[2], "Renderer: %s NV2A -> %s", nv2a_renderer(),
                         fotr_gpu_api[0] ? fotr_gpu_api : "none");
                snprintf(lines[3], sizeof lines[3], "Audio: %s APU -> %s", apu_backend_name(),
                         fotr_audio_out[0] ? fotr_audio_out : "SDL3");
                snprintf(lines[4], sizeof lines[4], "%s", platform);
                snprintf(lines[5], sizeof lines[5], "Resolution scale: %s", sc);
                snprintf(lines[6], sizeof lines[6], "Widescreen: %s   Debug log: %s, %u message%s",
                         widescreen() ? "16:9" : "4:3", show_debuglog ? "shown" : "hidden", log_total, log_total == 1 ? "" : "s");
                snprintf(lines[7], sizeof lines[7], "F1 overlay  F2 (pad: Back+Start or touchpad) settings");
                /* SDL's 8x8 debug font in the game's 640x480 coordinates, scaled with the window */
                draw_text_box(ren, 8, 8, lines, 8, 0);
            }
            if (show_debuglog) {
                char ll[7][192];
                int n = 0;
                snprintf(ll[n++], sizeof ll[0], "Debug log (%u)%s", log_total, log_n ? "" : ": nothing yet");
                for (int i = 0; i < log_n; i++) snprintf(ll[n++], sizeof ll[0], "%.76s", log[i]);
                draw_text_box(ren, 8, (float)(base_h > 0 ? base_h : 480) - 8 - (n * 12.0f + 6), ll, n, -1);
            }
            settings_ui_draw(&overlay, &show_debuglog, base_w, base_h);
            SDL_RenderPresent(ren);
        } else if (window) {
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
            SDL_RenderClear(ren);
            SDL_RenderPresent(ren);
        } else {
            SDL_Delay(16);
        }
        if (nshot_at) {                                       /* FOTR_SHOT_AT: wait for the frame to settle */
            pthread_mutex_lock(&cap_mu);
            unsigned req = cap_req != cap_done ? cap_req : 0;
            pthread_mutex_unlock(&cap_mu);
            if (req && have) {
                uint64_t h = frame_hash(&f);
                if (req != cap_seen) { cap_seen = req; cap_t0 = now; cap_hash = h; cap_same_since = now; }
                else if (h != cap_hash) { cap_hash = h; cap_same_since = now; }
                if ((now - cap_same_since >= 150 && now - cap_t0 >= 200) || now - cap_t0 >= 5000) {
                    char path[600]; snprintf(path, sizeof path, "%s/s%06u.bmp", shot_dir, req);
                    write_bmp(path, &f);
                    if (now - cap_t0 >= 5000) fprintf(stderr, "[display] shot at swap %u: frame still changing\n", req);
                    pthread_mutex_lock(&cap_mu);
                    cap_done = req;
                    pthread_cond_broadcast(&cap_cv);
                    pthread_mutex_unlock(&cap_mu);
                }
            }
        }
        if (have && shot_dir[0] && shot_every && SDL_GetTicks() - last_shot >= (uint64_t)shot_every * 1000) {
            last_shot = SDL_GetTicks();
            char path[600]; snprintf(path, sizeof path, "%s/%04d.bmp", shot_dir, shot_n++);
            write_bmp(path, &f);
        }
    }
    return 0;
}
