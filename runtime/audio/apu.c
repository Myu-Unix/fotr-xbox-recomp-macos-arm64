/* The port's own MCPX APU (FOTR_AUDIO=native, the default): registers, interrupts, the frame thread, the DSPs and
 * the output. The voice processor and DSOUND's methods are in runtime/audio/voice.c. See runtime/audio/audio.h and
 * docs/runtime.md ("Audio").
 *
 * Threads. Register accesses come from guest threads (guest lock held); the frame thread makes a VP frame (32
 * samples) every 0.67 ms of audio. Both take g_apu.lock; the frame thread never holds it while it takes the guest
 * lock (the guest thread takes them in the order guest lock, APU lock), which it needs only to raise the interrupt.
 *
 * The DSPs are stood in for, not run. Observed (2026-12-15, xemu's DSP interpreter with probes; docs/runtime.md):
 * after DSOUND loads its effects image (dspimage\lotrstdfx.bin) and starts the GP, the only thing it waits for is
 * a mailbox in GP scratch memory, offset 0x800: words 0-3 a destination (X memory 0x80 + word 0), a source (byte
 * offset in scratch, word 2) and a count of 24-bit words (word 3), word 4 a command (3 at start-up, 2 to update an
 * effect's parameters); the DSP copies and clears word 4. DSOUND later reads the copied state back from X memory
 * (once, X 0x80-0xC5) and reads and writes EP program memory loaded at the EP's boot. So the DSPs here are their
 * memories, the boot load (2048 words of scratch into P memory, as the boot ROM) and the mailbox copy. The effects
 * themselves (I3DL2 reverb, the effect sends) are not run: xemu's default (use_dsp off) does not run them either. */
#include "audio.h"
#include "../kernel.h"
#include "../apu_backend.h"
#include "../apu.h"
#include <SDL3/SDL.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

Apu g_apu;

uint32_t apu_phys_r32(uint32_t pa) { uint32_t v; memcpy(&v, g_mem + guest_phys(pa), 4); return v; }
void apu_phys_w32(uint32_t pa, uint32_t v) { memcpy(g_mem + guest_phys(pa), &v, 4); }
void apu_phys_w8(uint32_t pa, uint8_t v) { g_mem[guest_phys(pa)] = v; }
const uint8_t *apu_phys_ptr(uint32_t pa) { return g_mem + guest_phys(pa); }

/* Interrupt (bus level 5, DSOUND's service routine 0x174F43). Guest lock and APU lock held. As xemu: any FE method
 * mode other than free running sets the trap status; the global bit follows the enabled sources. */
static void update_irq(void) {
    uint32_t *r = g_apu.regs;
    if (r[R_FECTL / 4] & FECTL_TRAPPED) r[R_ISTS / 4] |= ISTS_FETINT;
    if ((r[R_IEN / 4] & ISTS_GINT) && (r[R_ISTS / 4] & ~ISTS_GINT & r[R_IEN / 4])) {
        r[R_ISTS / 4] |= ISTS_GINT;
        kernel_interrupt(5);
    } else r[R_ISTS / 4] &= ~ISTS_GINT;
}

/* ------------------------------------------------------------------ the DSPs */
/* A word of DSP scratch memory through its page table (GPSADDR or EPSADDR) */
static uint32_t scratch_addr(uint32_t table, uint32_t off) {
    return apu_phys_r32(g_apu.regs[table / 4] + (off / 4096) * 8) + off % 4096;
}
static void dsp_reset_write(Dsp *d, uint32_t table, uint32_t v) {
    bool run = (v & 1) && (v & 2);
    if (run && !d->running)              /* the boot ROM loads the first 2048 words of scratch into P memory */
        for (int i = 0; i < 0x800; i++) d->p[i] = apu_phys_r32(scratch_addr(table, i * 4)) & 0xFFFFFF;
    d->running = run;
}

static void gp_mailbox(void) {
    Dsp *gp = &g_apu.gp;
    if (!gp->running) return;
    uint32_t cmd_at = scratch_addr(R_GPSADDR, 0x810), cmd = apu_phys_r32(cmd_at);
    if (!cmd) return;
    uint32_t dst = 0x80 + apu_phys_r32(scratch_addr(R_GPSADDR, 0x800));
    uint32_t src = apu_phys_r32(scratch_addr(R_GPSADDR, 0x808)), n = apu_phys_r32(scratch_addr(R_GPSADDR, 0x80C));
    if (cmd == 2 || cmd == 3) {
        for (uint32_t i = 0; i < n && dst + i < 0x1800; i++) gp->x[dst + i] = apu_phys_r32(scratch_addr(R_GPSADDR, src + 4 * i)) & 0xFFFFFF;
    } else {
        static int warned;
        if (!warned++) fprintf(stderr, "[apu] GP mailbox: unknown command %u (cleared)\n", cmd);
    }
    if (g_apu_debug) fprintf(stderr, "[apu] GP mailbox: command %u, %u words from scratch 0x%X to X 0x%X\n", cmd, n, src, dst);
    apu_phys_w32(cmd_at, 0);
    apu_phys_w32(scratch_addr(R_GPSADDR, 0x814), 0);
}

static uint32_t dsp_read(Dsp *d, uint32_t off, bool ep) {
    if (off < (ep ? 0x3000u : 0x4000u)) return d->x[off / 4];
    if (!ep && off >= 0x5000 && off < 0x6000) return d->x[0x1400 + (off - 0x5000) / 4];   /* GP mixbuf */
    if (off >= 0x6000 && off < (ep ? 0x6400u : 0x8000u)) return d->y[(off - 0x6000) / 4];
    if (off >= 0xA000 && off < 0xE000) return d->p[(off - 0xA000) / 4];
    return d->regs[off / 4];
}
static void dsp_write(Dsp *d, uint32_t off, uint32_t v, bool ep) {
    if (off < (ep ? 0x3000u : 0x4000u)) d->x[off / 4] = v & 0xFFFFFF;
    else if (!ep && off >= 0x5000 && off < 0x6000) d->x[0x1400 + (off - 0x5000) / 4] = v & 0xFFFFFF;
    else if (off >= 0x6000 && off < (ep ? 0x6400u : 0x8000u)) d->y[(off - 0x6000) / 4] = v & 0xFFFFFF;
    else if (off >= 0xA000 && off < 0xE000) d->p[(off - 0xA000) / 4] = v & 0xFFFFFF;
    else {
        if (off == 0xFFFC) dsp_reset_write(d, ep ? R_EPSADDR : R_GPSADDR, v);
        d->regs[off / 4] = v;
    }
}

/* ------------------------------------------------------------------ registers (guest lock held) */
static uint32_t native_read(uint32_t off) {
    uint32_t v;
    pthread_mutex_lock(&g_apu.lock);
    if (off >= 0x20000 && off < 0x30000) v = off - 0x20000 == 0x10 ? 0x80 : 0;   /* VP: PIO_FREE, the FIFO always empty */
    else if (off >= 0x30000 && off < 0x40000) v = dsp_read(&g_apu.gp, off - 0x30000, false);
    else if (off >= 0x50000 && off < 0x60000) v = dsp_read(&g_apu.ep, off - 0x50000, true);
    else if (off == R_XGSCNT) v = (uint32_t)(g_apu.frames * APU_FRAME);
    else if (off < 0x20000) v = g_apu.regs[off / 4];
    else v = 0;
    pthread_mutex_unlock(&g_apu.lock);
    return v;
}

static void native_write(uint32_t off, uint32_t v) {
    Apu *a = &g_apu;
    pthread_mutex_lock(&a->lock);
    if (off >= 0x20000 && off < 0x30000) fe_method(off - 0x20000, v);
    else if (off >= 0x30000 && off < 0x40000) dsp_write(&a->gp, off - 0x30000, v, false);
    else if (off >= 0x50000 && off < 0x60000) dsp_write(&a->ep, off - 0x50000, v, true);
    else if (off < 0x20000) switch (off) {
    case R_ISTS: a->regs[off / 4] &= ~v; update_irq(); pthread_cond_broadcast(&a->cond); break;
    case R_FECTL: case R_SECTL: a->regs[off / 4] = v; pthread_cond_broadcast(&a->cond); break;
    case R_FEMEMDATA:                    /* written to FEMEMADDR at once (the notifier's completion; xemu does too) */
        apu_phys_w32(a->regs[R_FEMEMADDR / 4], v);
        a->regs[off / 4] = v;
        break;
    default: a->regs[off / 4] = v; break;
    }
    pthread_mutex_unlock(&a->lock);
}

/* ------------------------------------------------------------------ output */
/* The mixbins as the standard effects image routes them to the speakers (DSOUND's DSMIXBIN numbering): 0-5 front
 * left, front right, centre, LFE, back left, back right; 6-9 the 3D (HRTF) submixes, crosstalk front and back
 * left/right; 10 the I3DL2 reverb send and 11-30 the effect sends, which feed the GP's effects (not run here). Down
 * to stereo: centre at -3 dB to both sides, the back and 3D pairs to their side, the LFE left out. */
static const float to_left[APU_BINS] = { [0] = 1, [2] = 0.7071f, [4] = 1, [6] = 1, [8] = 1 };
static const float to_right[APU_BINS] = { [1] = 1, [2] = 0.7071f, [5] = 1, [7] = 1, [9] = 1 };

static SDL_AudioStream *stream;
static int queued_low, queued_high;
static int16_t out_buf[8 * APU_FRAME][2];       /* one EP frame: 256 samples, 5.33 ms */

static void output_init(void) {
    if (!SDL_Init(SDL_INIT_AUDIO)) { fprintf(stderr, "[apu] SDL audio: %s (no sound)\n", SDL_GetError()); return; }
    SDL_AudioSpec spec = { .freq = 48000, .format = SDL_AUDIO_S16LE, .channels = 2 };
    stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!stream) { fprintf(stderr, "[apu] SDL audio stream: %s (no sound)\n", SDL_GetError()); return; }
    SDL_AudioDeviceID dev = SDL_GetAudioStreamDevice(stream);
    SDL_AudioSpec ds; int frames = 0, drain = 0;
    if (SDL_GetAudioDeviceFormat(dev, &ds, &frames) && ds.freq > 0) drain = frames * 4 * 48000 / ds.freq;
    if (drain < (int)sizeof out_buf) drain = sizeof out_buf;
    queued_low = drain; queued_high = 3 * drain;  /* the queue kept between one and three device buffers */
    extern char fotr_audio_out[128];              /* the window's overlay (runtime/display.c) */
    const char *dn = SDL_GetAudioDeviceName(dev), *drv = SDL_GetCurrentAudioDriver();
    snprintf(fotr_audio_out, 128, "SDL3 %s, 48 kHz%s%.28s%s", drv ? drv : "?", dn ? " (" : "", dn ? dn : "",
             dn ? ")" : "");
    SDL_ResumeAudioDevice(dev);
}

static int64_t now_us(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}
static void wait_us(int64_t us) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    int64_t ns = ts.tv_nsec + us * 1000;
    ts.tv_sec += ns / 1000000000; ts.tv_nsec = ns % 1000000000;
    pthread_cond_timedwait(&g_apu.cond, &g_apu.lock, &ts);
}

/* Real-time pacing, once per 256 samples: a clock of 5333 us, held back while the device queue is above its high
 * mark and nudged towards the middle of the two marks. Lock held (released while waiting). */
static void throttle(void) {
    static int64_t next;
    const int64_t period = 5333;
    int q = stream ? SDL_GetAudioStreamQueued(stream) : -1;
    while (q >= queued_high) { wait_us(period); q = SDL_GetAudioStreamQueued(stream); }
    if (q >= 0 && q <= queued_low) { next = 0; return; }      /* running low: no wait */
    int64_t t = now_us();
    if (!next || t - next > period) next = t;
    while ((t = now_us()) < next) wait_us(next - t);
    next += period;
    if (q >= 0) next += (q > (queued_low + queued_high) / 2) - (q < (queued_low + queued_high) / 2);
}

/* The analog output meters, as the EP's program keeps them (observed in its code, EP P 0x3E4-0x438): for each EP
 * frame of 256 stereo samples, the peak (largest magnitude) and the RMS (square root of the mean square), 24-bit
 * fractions (0x800000 = 1.0), copied to P memory 0x1AB-0x1AE (left peak, right peak, left RMS, right RMS) by its
 * command 0xF (P 0x1DE). DSOUND's GetOutputLevels (0x16FCD9) copies P 0x1AB-0x1BA to DSOUTPUTLEVELS; the game's lip
 * sync turns the RMS sum into a jaw opening (0x8B430, 0x14CE5). The digital meters (0x1AF-0x1BA, the AC-3
 * encoder's) stay 0. Lock held. */
static void output_levels(void) {
    uint32_t *m = &g_apu.ep.p[0x1AB];
    for (int c = 0; c < 2; c++) {
        double sq = 0;
        int peak = 0;
        for (int i = 0; i < 8 * APU_FRAME; i++) {
            int v = out_buf[i][c] < 0 ? -out_buf[i][c] : out_buf[i][c];
            if (v > peak) peak = v;
            sq += (double)v * v;
        }
        m[c] = (uint32_t)peak << 8;
        m[2 + c] = (uint32_t)(sqrt(sq / (8 * APU_FRAME)) * 256.0);
    }
}

static void frame(void) {
    static float mix[APU_BINS][APU_FRAME];
    memset(mix, 0, sizeof mix);
    vp_frame(mix);
    gp_mailbox();
    int off = (int)(g_apu.frames % 8) * APU_FRAME;
    for (int i = 0; i < APU_FRAME; i++) {
        float l = 0, r = 0;
        for (int b = 0; b < APU_BINS; b++) { l += to_left[b] * mix[b][i]; r += to_right[b] * mix[b][i]; }
        l = l > 1 ? 1 : l < -1 ? -1 : l; r = r > 1 ? 1 : r < -1 ? -1 : r;
        out_buf[off + i][0] = (int16_t)(l * 32767); out_buf[off + i][1] = (int16_t)(r * 32767);
    }
    if (g_apu.frames % 8 == 7) {
        output_levels();
        if (stream) SDL_PutAudioStreamData(stream, out_buf, sizeof out_buf);
        apu_wav_tap(&out_buf[0][0], 8 * APU_FRAME);
    }
    g_apu.frames++;
}

static void *apu_thread(void *arg) {
    (void)arg;
    Apu *a = &g_apu;
    pthread_mutex_lock(&a->lock);
    for (;;) {
        uint32_t sectl = a->regs[R_SECTL / 4], fectl = a->regs[R_FECTL / 4];
        bool stopped = !(sectl & SECTL_XCNTMODE) || (fectl & FECTL_TRAPPED) || (fectl & FECTL_HALTED);
        if (stopped) a->set_irq = true;
        if (a->set_irq) {                /* the guest lock first (the guest threads' order) */
            pthread_mutex_unlock(&a->lock);
            kernel_lock();
            pthread_mutex_lock(&a->lock);
            update_irq();
            a->set_irq = false;
            pthread_mutex_unlock(&a->lock);
            kernel_unlock();
            pthread_mutex_lock(&a->lock);
        }
        sectl = a->regs[R_SECTL / 4]; fectl = a->regs[R_FECTL / 4];
        if (!(sectl & SECTL_XCNTMODE) || (fectl & FECTL_TRAPPED) || (fectl & FECTL_HALTED)) { wait_us(5000); continue; }
        if (a->frames % 8 == 0) throttle();
        frame();
    }
    return NULL;
}

static void native_init(void) {
    Apu *a = &g_apu;
    g_apu_debug = getenv("FOTR_APU_DEBUG") != NULL;
    pthread_mutex_init(&a->lock, NULL);
    pthread_cond_init(&a->cond, NULL);
    for (int list = 0; list < 3; list++) a->regs[(R_TVL2D + list * 12) / 4] = 0xFFFF;
    for (int v = 0; v < APU_VOICES; v++) vp_reset_voice(v);
    output_init();
    pthread_t th;
    pthread_create(&th, NULL, apu_thread, NULL);
}

const ApuBackend apu_backend_native = { "native", native_init, native_read, native_write };
