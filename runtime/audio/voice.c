/* The voice processor of the port's own APU (FOTR_AUDIO=native): DSOUND's methods (the front end), and every 32
 * samples the voices of the three voice lists mixed into 32 mixbins. See runtime/audio/audio.h and docs/runtime.md
 * ("Audio").
 *
 * Behaviour follows what DSOUND relies on, as xemu models it (xemu: hw/xbox/mcpx/apu/vp/vp.c, read for the
 * hardware's rules, not copied): voice lists linked through the voices' PITCH_LINK words; buffers read through the
 * VP page table, streams through segment lists A and B with a notifier as each list is played; the amplitude (EA)
 * and pitch/filter (EF) envelopes stepped once a frame; a voice whose envelope ends its release, or a buffer that
 * ends without looping, is turned off with a notifier; an inactive voice still in a list traps the front end
 * (SE2FE_IDLE_VOICE) so that DSOUND unlinks it. Differences from xemu, by choice: cubic interpolation instead of a
 * sinc resampler; the last partial frame of a voice that ends is mixed (xemu drops it); a buffer's last sample (EBO)
 * is played; a 3D voice sends the HRTF's left ear to its first two HRTF bins and the right ear to the other two
 * (xemu sends the left ear to all four); the 32 mixbins are mixed down to stereo by bin (xemu's mix without the
 * DSP plays each voice at its loudest bin, so it keeps no panning). */
#include "audio.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

static inline uint32_t vaddr(uint16_t v, uint32_t off) { return g_apu.regs[R_VPVADDR / 4] + v * VS_SIZE + off; }
uint32_t vs_get(uint16_t v, uint32_t off, uint32_t mask) {
    return (apu_phys_r32(vaddr(v, off)) & mask) >> __builtin_ctz(mask);
}
void vs_set(uint16_t v, uint32_t off, uint32_t mask, uint32_t val) {
    uint32_t a = vaddr(v, off);
    apu_phys_w32(a, (apu_phys_r32(a) & ~mask) | ((val << __builtin_ctz(mask)) & mask));
}
#define VS_W(v, off, val) apu_phys_w32(vaddr(v, off), (val))
#define VS_R(v, off) apu_phys_r32(vaddr(v, off))

/* Notifier n of voice v: 16-byte records at FENADDR, two global ones first, then four per voice; the status is the
 * last byte, the byte before it the envelope state (written as 1, as xemu). */
void apu_notify(uint16_t v, int n) {
    uint32_t a = g_apu.regs[R_FENADDR / 4] + 16 * (2 + v * 4 + n) + 15;
    apu_phys_w8(a, 1);                   /* NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS */
    apu_phys_w8(a - 1, 1);
    g_apu.regs[R_ISTS / 4] |= ISTS_FEVINT | ISTS_FENINT;
    g_apu.set_irq = true;
}

void vp_voice_off(uint16_t v) {
    vs_set(v, VS_STATE, ST_ACTIVE, 0);
    int n = 0;                           /* SSLA done; for a stream, the segment list it was in */
    if (vs_get(v, VS_FMT, FMT_STREAM)) n += g_apu.v[v].ssl_index & 1;
    apu_notify(v, n);
}

void vp_reset_voice(uint16_t v) {
    Voice *s = &g_apu.v[v];
    s->phase = 3.0;                      /* three source samples are read before the first output */
    memset(s->hist, 0, sizeof s->hist);
    s->primed = 0;
    s->adpcm_block = -1;
    memset(s->svf, 0, sizeof s->svf);
    memset(s->hrtf.buf, 0, sizeof s->hrtf.buf);
    s->hrtf.pos = 0;
}

/* Envelope counts are in frames x 16 (the hardware's units, as xemu) */
static void start_env(uint16_t v, uint32_t cur_mask, uint32_t cnt_mask, unsigned state, uint32_t env_off, uint32_t hold_off) {
    vs_set(v, VS_STATE, cur_mask, state);
    if (state == ENV_DELAY) vs_set(v, VS_ECNT, cnt_mask, ((VS_R(v, env_off) >> 12) & 0xFFF) * 16);
    else if (state == ENV_ATTACK) vs_set(v, VS_ECNT, cnt_mask, 0);
    else if (state == ENV_HOLD) vs_set(v, VS_ECNT, cnt_mask, ((VS_R(v, hold_off) >> 12) & 0xFFF) * 16);
}

void vp_voice_on(uint16_t v) {
    Apu *a = &g_apu;
    unsigned list = (a->regs[R_FEAV / 4] >> 16) & 3;
    if (list) {                          /* to the top of the 2D, 3D or multipass list */
        uint32_t top = R_TVL2D + (list - 1) * 12;
        vs_set(v, VS_PITCH_LINK, 0xFFFF, a->regs[top / 4] & 0xFFFF);
        a->regs[top / 4] = v;
    } else {                             /* after the antecedent voice */
        uint16_t ante = a->regs[R_FEAV / 4] & 0xFFFF;
        if (ante == 0xFFFF) { fprintf(stderr, "[apu] voice %u on after no voice\n", v); return; }
        vs_set(v, VS_PITCH_LINK, 0xFFFF, vs_get(ante, VS_PITCH_LINK, 0xFFFF));
        vs_set(ante, VS_PITCH_LINK, 0xFFFF, v);
    }
    vs_set(v, VS_OFFSET, 0xFFFFFF, 0);
    a->v[v].ssl_seg = a->v[v].ssl_index = 0;
    uint32_t arg = a->regs[R_FEDECPARAM / 4];
    start_env(v, ST_EACUR, 0x0000FFFF, arg >> 28, VS_ENV0, VS_ENVA);
    start_env(v, ST_EFCUR, 0xFFFF0000, (arg >> 24) & 0xF, VS_ENV1, VS_ENVF);
    vp_reset_voice(v);
    vs_set(v, VS_STATE, ST_ACTIVE, 1);
}

void vp_voice_release(uint16_t v) {
    vs_set(v, VS_ECNT, 0x0000FFFF, vs_get(v, VS_LFO_ENV, 0xFFF) * 16);
    vs_set(v, VS_STATE, ST_EACUR, ENV_RELEASE);
    vs_set(v, VS_ECNT, 0xFFFF0000, vs_get(v, VS_MISC, 0xFFF) * 16);
    vs_set(v, VS_STATE, ST_EFCUR, ENV_RELEASE);
}

/* The HRTF entry's filter, normalised to unity gain per ear, becomes the voice's target; the filter glides to it */
void vp_set_hrtf_target(uint16_t v, int e) {
    Hrtf *h = &g_apu.v[v].hrtf;
    float itd = g_apu.hrtf[e].itd;
    h->itd_tar = itd > APU_HRTF_MAXDELAY ? APU_HRTF_MAXDELAY : itd < -APU_HRTF_MAXDELAY ? -APU_HRTF_MAXDELAY : itd;
    for (int ch = 0; ch < 2; ch++) {
        float s = 0;
        for (int k = 0; k < APU_HRTF_TAPS; k++) s += fabsf(g_apu.hrtf[e].hrir[ch][k]);
        for (int k = 0; k < APU_HRTF_TAPS; k++) h->tar[ch][k] = s > 0 ? g_apu.hrtf[e].hrir[ch][k] / s : 0;
    }
}

static void hrtf_run(Hrtf *h, float io[APU_FRAME][2]) {
    enum { LEN = APU_HRTF_TAPS + APU_HRTF_MAXDELAY };
    const float k_glide = 0.01f;
    for (int n = 0; n < APU_FRAME; n++) {
        for (int ch = 0; ch < 2; ch++)
            for (int k = 0; k < APU_HRTF_TAPS; k++) h->cur[ch][k] += k_glide * (h->tar[ch][k] - h->cur[ch][k]);
        h->itd_cur += k_glide * (h->itd_tar - h->itd_cur);
        float in = io[n][0];                 /* a 3D voice is mono */
        float out[2];
        for (int ch = 0; ch < 2; ch++) {
            h->buf[ch][h->pos] = in;
            float d = ch == 0 ? h->itd_cur : -h->itd_cur;   /* positive ITD delays the left ear */
            if (d < 0) d = 0;
            int di = (int)d; float fr = d - di, acc = 0;
            for (int k = 0; k < APU_HRTF_TAPS; k++) {
                int i1 = (h->pos - di - k + 2 * LEN) % LEN, i2 = (i1 - 1 + LEN) % LEN;
                acc += h->cur[ch][k] * (h->buf[ch][i1] * (1 - fr) + h->buf[ch][i2] * fr);
            }
            out[ch] = acc;
        }
        io[n][0] = out[0]; io[n][1] = out[1];
        h->pos = (h->pos + 1) % LEN;
    }
}

/* One step of an envelope (once a frame). Returns its level, 0-1. The rules are the hardware's as xemu models them:
 * delay (level 0), attack (linear to 255 over rate x 16 steps), hold (255), decay (exponential towards the sustain
 * level), sustain, release (exponential, to the off state), force release (the amplitude envelope turns the voice
 * off). */
static float env_step(uint16_t v, uint32_t env0, uint32_t enva, uint32_t rr_off, uint32_t rr_mask,
                      uint32_t lvl_off, uint32_t lvl_mask, uint32_t cnt_mask, uint32_t cur_mask, bool amplitude) {
    unsigned cur = vs_get(v, VS_STATE, cur_mask);
    unsigned cnt = vs_get(v, VS_ECNT, cnt_mask);
    uint32_t e0 = VS_R(v, env0), ea = VS_R(v, enva);
    switch (cur) {
    case ENV_OFF:
        vs_set(v, VS_ECNT, cnt_mask, 0); vs_set(v, lvl_off, lvl_mask, 0xFF);
        return 1.0f;
    case ENV_DELAY:
        vs_set(v, lvl_off, lvl_mask, 0);
        if (cnt == 0) vs_set(v, VS_STATE, cur_mask, cur + 1); else cnt--;
        vs_set(v, VS_ECNT, cnt_mask, cnt);
        return 0.0f;
    case ENV_ATTACK: {
        unsigned rate = e0 & 0xFFF;
        float val = rate == 0 || cnt > rate * 16 ? 255.0f : (float)(cnt * 0xFF / (rate * 16));
        vs_set(v, lvl_off, lvl_mask, (uint32_t)val);
        if (cnt == rate * 16) { vs_set(v, VS_STATE, cur_mask, cur + 1); cnt = ((ea >> 12) & 0xFFF) * 16; }
        else cnt++;
        vs_set(v, VS_ECNT, cnt_mask, cnt);
        return val / 255.0f;
    }
    case ENV_HOLD:
        vs_set(v, lvl_off, lvl_mask, 0xFF);
        if (cnt == 0) { vs_set(v, VS_STATE, cur_mask, cur + 1); cnt = (ea & 0xFFF) * 16; }
        else cnt--;
        vs_set(v, VS_ECNT, cnt_mask, cnt);
        return 1.0f;
    case ENV_DECAY: {
        unsigned rate = ea & 0xFFF, sustain = ea >> 24;
        float val = rate == 0 ? 0.0f : 255.0f * powf(0.99988799f, (float)((int)(rate * 16) - (int)cnt) * 4096 / rate);
        if (val <= sustain + 0.2f || val > 255.0f) vs_set(v, VS_STATE, cur_mask, cur + 1);
        else { vs_set(v, VS_ECNT, cnt_mask, cnt - 1); vs_set(v, lvl_off, lvl_mask, (uint32_t)val); }
        return (val > 255.0f ? 255.0f : val) / 255.0f;
    }
    case ENV_SUSTAIN: {
        unsigned sustain = ea >> 24;
        vs_set(v, VS_ECNT, cnt_mask, 0); vs_set(v, lvl_off, lvl_mask, sustain);
        return sustain / 255.0f;
    }
    case ENV_RELEASE: {
        unsigned rate = vs_get(v, rr_off, rr_mask);
        if (rate == 0) cnt = 0;
        if (cnt == 0) { vs_set(v, VS_STATE, cur_mask, cur + 1); return 0.0f; }
        float pos = 1.0f - cnt / (rate * 16.0f);
        pos = pos < 0 ? 0 : pos > 1 ? 1 : pos;
        float val = expf(-6.91f * pos) * vs_get(v, lvl_off, lvl_mask);     /* to -60 dB over the release */
        vs_set(v, VS_ECNT, cnt_mask, cnt - 1);
        return val / 255.0f;
    }
    case ENV_FORCE_RELEASE:
        if (amplitude) vp_voice_off(v);
        return 0.0f;
    default:
        return 0.0f;
    }
}

/* Guest memory through the VP page table (4 KiB pages, 8-byte entries: physical address, control) */
static uint32_t sge_addr(uint32_t linear) {
    return apu_phys_r32(g_apu.regs[R_VPSGEADDR / 4] + (linear / 4096) * 8) + linear % 4096;
}

static const unsigned csize_bytes[4] = { 1, 2, 0, 4 };

/* Xbox ADPCM: IMA ADPCM, 36 bytes per channel per block (a 4-byte header: first sample, step index; 32 bytes of
 * nibbles, interleaved per channel in 4-byte groups), 64 samples used per block. */
static void adpcm_decode(int16_t *out, const uint8_t *in, int channels) {
    static const int16_t steps[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
        107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724,
        796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026,
        4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500,
        20350, 22385, 24623, 27086, 29794, 32767 };
    static const int8_t index_step[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
    int pred[2], idx[2];
    for (int ch = 0; ch < channels; ch++) {
        pred[ch] = (int16_t)(in[ch * 4] | in[ch * 4 + 1] << 8);
        idx[ch] = in[ch * 4 + 2] > 88 ? 88 : in[ch * 4 + 2];
        out[ch] = (int16_t)pred[ch];
    }
    const uint8_t *p = in + 4 * channels;
    for (int chunk = 0; chunk < 8; chunk++)              /* 8 groups of 8 samples per channel */
        for (int ch = 0; ch < channels; ch++)
            for (int i = 0; i < 8; i++) {
                int nib = (p[(chunk * channels + ch) * 4 + i / 2] >> ((i & 1) * 4)) & 0xF;
                int step = steps[idx[ch]], diff = step >> 3;
                if (nib & 1) diff += step >> 2;
                if (nib & 2) diff += step >> 1;
                if (nib & 4) diff += step;
                pred[ch] += (nib & 8) ? -diff : diff;
                pred[ch] = pred[ch] > 32767 ? 32767 : pred[ch] < -32768 ? -32768 : pred[ch];
                idx[ch] += index_step[nib & 7];
                idx[ch] = idx[ch] < 0 ? 0 : idx[ch] > 88 ? 88 : idx[ch];
                out[(1 + chunk * 8 + i) * channels + ch] = (int16_t)pred[ch];
            }
}

/* The voice's format, read once a frame */
typedef struct { uint32_t fmt; unsigned cs, ss, spb, channels; bool stream, loop, persist; } Fmt;

/* Read one source sample of voice v (both channels; mono duplicated) and advance its position. Returns 0 when there
 * is none: the voice ended or was turned off, or its stream has no more data this frame. */
static int fetch(uint16_t v, const Fmt *f0, float out[2]) {
    Voice *s = &g_apu.v[v];
    Fmt f = *f0;
    uint32_t cbo = vs_get(v, VS_OFFSET, 0xFFFFFF), ebo, base;
    if (f.stream) {
        if (!f.persist && vs_get(v, VS_STATE, ST_EACUR) < ENV_RELEASE) { vp_voice_off(v); return 0; }
        unsigned count = s->ssl_count[s->ssl_index & 1];
        if (count == 0) {                /* no segments queued: the stream has run dry */
            vs_set(v, VS_OFFSET, 0xFFFFFF, 0);
            s->ssl_seg = 0;
            if (!f.persist) { s->ssl_index = 0; vp_voice_off(v); }
            else apu_notify(v, s->ssl_index & 1);
            return 0;
        }
        uint32_t e = g_apu.regs[R_VPSSLADDR / 4] + (s->ssl_base[s->ssl_index & 1] + s->ssl_seg) * 8;
        uint32_t len = apu_phys_r32(e + 4);
        base = apu_phys_r32(e);
        if (!base || !(len & 0xFFFF)) { vp_voice_off(v); return 0; }
        ebo = (len & 0xFFFF) - 1;
        f.cs = (len >> 16) & 3; f.spb = ((len >> 18) & 0x1F) + 1; f.channels = (len >> 23) & 1 ? 2 : 1;
    } else {
        ebo = vs_get(v, VS_NEXT, 0xFFFFFF);
        base = vs_get(v, VS_BA, 0xFFFFFF);
        if (cbo > ebo) {                 /* started past its end */
            if (f.loop) cbo = vs_get(v, VS_LBO, 0xFFFFFF);
            else { vs_set(v, VS_OFFSET, 0xFFFFFF, ebo); vp_voice_off(v); return 0; }
        }
    }
    if (f.cs == CSIZE_ADPCM) {
        unsigned block = 36 * f.spb, bi = cbo / 64, pos = cbo % 64;
        if (s->adpcm_block != (int)bi) {
            uint8_t raw[36 * 2];
            unsigned n = block > sizeof raw ? sizeof raw : block;
            if (f.stream) memcpy(raw, apu_phys_ptr(base + bi * block), n);
            else for (unsigned w = 0; w < n; w += 4) {
                uint32_t x = apu_phys_r32(sge_addr(base + bi * block + w));
                memcpy(raw + w, &x, 4);
            }
            adpcm_decode(s->adpcm, raw, f.channels > 1 ? 2 : 1);
            s->adpcm_block = (int)bi;
        }
        out[0] = s->adpcm[pos * f.channels] / 32768.0f;
        out[1] = f.channels > 1 ? s->adpcm[pos * 2 + 1] / 32768.0f : out[0];
    } else {
        unsigned cb = csize_bytes[f.cs] ? csize_bytes[f.cs] : 2, block = cb * f.spb;
        uint32_t a = f.stream ? base + cbo * block : sge_addr(base + cbo * block);
        for (unsigned ch = 0; ch < f.channels && ch < 2; ch++, a += cb) {
            uint32_t x = apu_phys_r32(a);
            switch (f.ss) {
            case 0: out[ch] = ((int)(x & 0xFF) - 0x80) / 128.0f; break;
            case 1: out[ch] = (int16_t)x / 32768.0f; break;
            case 2: out[ch] = (int32_t)(x << 8) / 2147483648.0f; break;
            default: out[ch] = (int32_t)x / 2147483648.0f; break;
            }
        }
        if (f.channels == 1) out[1] = out[0];
    }
    cbo++;
    if (cbo > ebo) {
        if (f.stream) {                  /* next segment; at the end of a list, its notifier and the other list */
            cbo = 0;
            if (++s->ssl_seg >= s->ssl_count[s->ssl_index & 1]) {
                int done = s->ssl_index & 1;
                s->ssl_index = done ^ 1;
                s->ssl_seg = 0;
                apu_notify(v, done);
            }
        } else if (f.loop) cbo = vs_get(v, VS_LBO, 0xFFFFFF);
        else { vs_set(v, VS_OFFSET, 0xFFFFFF, ebo); vp_voice_off(v); return 1; }
    }
    vs_set(v, VS_OFFSET, 0xFFFFFF, cbo);
    return 1;
}

static float attenuation(unsigned vol) {          /* 12 bits in 1/64 dB; 0xFFF is silence */
    vol &= 0xFFF;
    return vol == 0xFFF ? 0.0f : powf(10.0f, vol / (64.0f * -20.0f));
}

/* Chamberlin state-variable low-pass, as DLS2 voices use: f and q from the voice's FCA/FCB words */
static void lowpass(float st[2], float *x, int n, float f, float q) {
    float scale = sqrtf(q / 2.0f + 0.01f);
    float b = st[0], l = st[1];
    for (int i = 0; i < n; i++) {
        b -= b * b * b * 0.001f;
        float h = scale * x[i * 2] - l - q * b;
        b += f * h;
        l += f * b;
        if (fabsf(b) < 1e-20f) b = 0;
        if (fabsf(l) < 1e-20f) l = 0;
        x[i * 2] = l < -1 ? -1 : l > 1 ? 1 : l;
    }
    st[0] = b; st[1] = l;
}

int g_apu_debug;
static struct { uint32_t vbin, fmt, vol[3]; int list; bool on; } dbg[APU_VOICES];

static void voice_process(uint16_t v, int list, float mix[APU_BINS][APU_FRAME]) {
    Voice *s = &g_apu.v[v];
    Fmt f;
    f.fmt = VS_R(v, VS_FMT);
    if (VS_R(v, VS_STATE) & ST_PAUSED) return;
    f.cs = f.fmt >> 30; f.ss = (f.fmt >> 28) & 3; f.spb = ((f.fmt >> 16) & 0x1F) + 1;
    f.channels = (f.fmt & FMT_STEREO) ? 2 : 1;
    f.stream = f.fmt & FMT_STREAM; f.loop = f.fmt & FMT_LOOP; f.persist = f.fmt & FMT_PERSIST;
    vs_set(v, VS_STATE, ST_NEW, 0);

    float ef = env_step(v, VS_ENV1, VS_ENVF, VS_MISC, 0xFFF, VS_NEXT, 0xFF000000u, 0xFFFF0000u, ST_EFCUR, false);
    int16_t pitch = (int16_t)(VS_R(v, VS_PITCH_LINK) >> 16);
    int8_t pscale = (int8_t)(VS_R(v, VS_ENV0) >> 24);
    double step = exp2((pitch + pscale * 32 * ef) / 4096.0);
    float ea = env_step(v, VS_ENV0, VS_ENVA, VS_LFO_ENV, 0xFFF, VS_OFFSET, 0xFF000000u, 0x0000FFFFu, ST_EACUR, true);

    float smp[APU_FRAME][2];
    if (f.fmt & FMT_MULTIPASS) {         /* a submix voice: its source is the multipass bin, then cleared */
        unsigned b = (f.fmt >> 16) & 0x1F;
        for (int i = 0; i < APU_FRAME; i++) smp[i][0] = smp[i][1] = mix[b][i];
        if (f.fmt & FMT_CLEAR_MIX) memset(mix[b], 0, sizeof mix[b]);
    } else {
        int live = 1;
        for (int i = 0; i < APU_FRAME; i++) {
            while (s->phase >= 1.0) {    /* next source sample into the history */
                float x[2] = {0, 0};
                if (live && !(live = fetch(v, &f, x))) x[0] = x[1] = 0;
                memmove(s->hist[0], s->hist[1], sizeof s->hist[0] * 3);
                s->hist[3][0] = x[0]; s->hist[3][1] = x[1];
                s->phase -= 1.0;
            }
            float t = (float)s->phase;   /* Catmull-Rom between hist[1] and hist[2] */
            for (int c = 0; c < 2; c++) {
                float p0 = s->hist[0][c], p1 = s->hist[1][c], p2 = s->hist[2][c], p3 = s->hist[3][c];
                smp[i][c] = p1 + 0.5f * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
            }
            s->phase += step;
        }
    }

    bool is3d = v < APU_3D_VOICES;
    uint32_t vbin = VS_R(v, VS_VBIN), misc = VS_R(v, VS_MISC);
    unsigned bin[8] = { vbin & 0x1F, (vbin >> 5) & 0x1F, (vbin >> 10) & 0x1F, (vbin >> 16) & 0x1F,
                        (vbin >> 21) & 0x1F, (vbin >> 26) & 0x1F, f.fmt & 0x1F, (f.fmt >> 5) & 0x1F };
    if (is3d) for (int b = 0; b < 4; b++) bin[b] = g_apu.hrtf_submix[b];
    uint32_t va = VS_R(v, VS_VOLA), vb = VS_R(v, VS_VOLB), vc = VS_R(v, VS_VOLC);
    unsigned vol[8] = { (va >> 4) & 0xFFF, va >> 20, (vb >> 4) & 0xFFF, vb >> 20, (vc >> 4) & 0xFFF, vc >> 20,
                        (vc & 0xF) << 8 | (vb & 0xF) << 4 | (va & 0xF),
                        ((vc >> 16) & 0xF) << 8 | ((vb >> 16) & 0xF) << 4 | ((va >> 16) & 0xF) };
    if (g_apu_debug) { dbg[v].vbin = vbin; dbg[v].fmt = f.fmt; dbg[v].vol[0] = va; dbg[v].vol[1] = vb; dbg[v].vol[2] = vc; dbg[v].list = list; dbg[v].on = true; }

    unsigned fmode = (misc >> 16) & 3;   /* 3D: 1 DLS2+I3DL2; 2D: 1 DLS2, 3 (mono) DLS2+ParaEQ */
    bool lpf = is3d ? fmode == 1 : (f.channels == 2 ? fmode == 1 : (fmode & 1));
    if (lpf)
        for (unsigned ch = 0; ch < 2; ch++) {
            uint32_t fc = VS_R(v, VS_FCA + (ch % f.channels) * 4);
            float ff = exp2f((int16_t)(fc & 0xFFFF) / 4096.0f), q = (fc >> 16) / 32768.0f;
            ff = ff < 0.003906f ? 0.003906f : ff > 1 ? 1 : ff;
            q = q < 0.079407f ? 0.079407f : q > 1 ? 1 : q;
            lowpass(s->svf[ch], &smp[0][ch], APU_FRAME, ff, q);
        }
    bool hrtf = is3d && (VS_R(v, VS_HRTF) & 0xFFFF) != 0xFFFF;
    if (hrtf) hrtf_run(&s->hrtf, smp);

    /* A voice heard only through effect sends (bins 10-30: the GP's effects, not run here) is played as xemu's
     * mix plays every voice: at its loudest send, centred. Any voice with a speaker, 3D or multipass bin is mixed
     * by its bins only (its sends, the reverb's included, are left silent). */
    bool direct = false;
    float send = 0;
    for (int b = 0; b < 8; b++) {
        float g = attenuation(vol[b]);
        if (g == 0) continue;
        float hr = (float)(1u << ((is3d && b < 4) ? g_apu.hrtf_headroom : g_apu.submix_headroom[bin[b]]));
        g *= ea / hr;
        if (bin[b] < 10 || bin[b] == APU_MP_BIN) direct = true;
        else if (g > send) send = g;
        /* A stereo voice: even slots left, odd right. A 3D voice's HRTF slots are the left ear's front and back,
         * then the right ear's: DSOUND sets the HRTF submixes to bins 6, 8, 7, 9 (crosstalk FL, BL, FR, BR). */
        int ch = (hrtf && b < 4) ? b >= 2 : f.channels == 2 ? b & 1 : 0;
        for (int i = 0; i < APU_FRAME; i++) mix[bin[b]][i] += g * smp[i][ch];
    }
    if (!direct && send > 0)
        for (int i = 0; i < APU_FRAME; i++) {
            mix[0][i] += send * smp[i][0];
            mix[1][i] += send * smp[i][f.channels == 2 || hrtf ? 1 : 0];
        }
}

static bool any_locked(void) {
    for (int i = 0; i < APU_VOICES / 64; i++) if (g_apu.locked[i]) return true;
    return false;
}

/* One VP frame: the three voice lists (2D, 3D, multipass) in order. Lock held. */
void vp_frame(float mix[APU_BINS][APU_FRAME]) {
    Apu *a = &g_apu;
    /* DSOUND locks a voice while it rewrites it: wait for the unlock (xemu does the same), at most 20 ms */
    for (int tries = 0; tries < 20 && any_locked(); tries++) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 1000000; if (ts.tv_nsec >= 1000000000) { ts.tv_sec++; ts.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&a->cond, &a->lock, &ts);
    }
    for (int list = 0; list < 3; list++) {
        uint32_t top = R_TVL2D + list * 12, curr = top + 4, next = top + 8;
        a->regs[curr / 4] = a->regs[top / 4];
        for (int i = 0; (a->regs[curr / 4] & 0xFFFF) != 0xFFFF && i < APU_VOICES; i++) {
            uint16_t v = a->regs[curr / 4] & 0xFFFF;
            if (v >= APU_VOICES) break;
            a->regs[next / 4] = vs_get(v, VS_PITCH_LINK, 0xFFFF);
            if (!vs_get(v, VS_STATE, ST_ACTIVE)) fe_method(0x8000, v);   /* SE2FE_IDLE_VOICE */
            else voice_process(v, list, mix);
            a->regs[curr / 4] = a->regs[next / 4];
        }
    }
    if (g_apu_debug && a->frames % 1500 == 0) {     /* once a second: the voices that played */
        for (int v = 0; v < APU_VOICES; v++) {
            if (!dbg[v].on) continue;
            uint32_t vb = dbg[v].vbin, fm = dbg[v].fmt;
            fprintf(stderr, "[apu] voice %3d list %d %s%s%s bins %u %u %u %u %u %u %u %u vol %08X %08X %08X\n", v, dbg[v].list,
                    fm & FMT_STREAM ? "stream" : "buffer", fm & FMT_STEREO ? " stereo" : "", fm & FMT_MULTIPASS ? " multipass" : "",
                    vb & 31, (vb >> 5) & 31, (vb >> 10) & 31, (vb >> 16) & 31, (vb >> 21) & 31, (vb >> 26) & 31, fm & 31, (fm >> 5) & 31,
                    dbg[v].vol[0], dbg[v].vol[1], dbg[v].vol[2]);
            dbg[v].on = false;
        }
        fprintf(stderr, "[apu] hrtf submix bins %u %u %u %u\n", a->hrtf_submix[0], a->hrtf_submix[1], a->hrtf_submix[2], a->hrtf_submix[3]);
    }
}

/* ------------------------------------------------------------------ the front end: DSOUND's methods. Lock held. */
void fe_method(uint32_t m, uint32_t arg) {
    Apu *a = &g_apu;
    uint16_t cv = a->regs[R_FECV / 4] & 0xFFFF;
    a->regs[R_FEDECMETH / 4] = m;
    a->regs[R_FEDECPARAM / 4] = arg;
    if (m >= 0x300 && m <= 0x318) { if (cv < APU_VOICES) VS_W(cv, m - 0x300, arg); return; }   /* CFG_VBIN..CFG_MISC */
    switch (m) {
    case 0x2FC:                          /* VOICE_LOCK (current voice) */
        if (cv < APU_VOICES) {
            if (arg & 1) a->locked[cv / 64] |= 1ull << (cv % 64);
            else a->locked[cv / 64] &= ~(1ull << (cv % 64));
            pthread_cond_signal(&a->cond);
        }
        return;
    case 0x120: a->regs[R_FEAV / 4] = arg; return;                      /* SET_ANTECEDENT_VOICE */
    case 0x124: if ((arg & 0xFFFF) < APU_VOICES) vp_voice_on(arg & 0xFFFF); return;
    case 0x12C: if ((arg & 0xFFFF) < APU_VOICES) vp_voice_release(arg & 0xFFFF); return;
    case 0x128: if ((arg & 0xFFFF) < APU_VOICES) vp_voice_off(arg & 0xFFFF); return;
    case 0x140:                          /* VOICE_PAUSE */
        if ((arg & 0xFFFF) < APU_VOICES) vs_set(arg & 0xFFFF, VS_STATE, ST_PAUSED, (arg >> 18) & 1);
        return;
    case 0x160: a->hrtf_entry = arg & 0xFFFF; return;                   /* SET_CURRENT_HRTF_ENTRY */
    case 0x2F8: a->regs[R_FECV / 4] = arg; return;                      /* SET_CURRENT_VOICE */
    case 0x31C: {                                                       /* SET_VOICE_TAR_HRTF */
        if (cv >= APU_VOICES) return;
        vs_set(cv, VS_HRTF, 0xFFFF, arg & 0xFFFF);
        if (cv < APU_3D_VOICES && (arg & 0xFFFF) < APU_HRTF_ENTRIES) vp_set_hrtf_target(cv, arg & 0xFFFF);
        return;
    }
    case 0x360: case 0x364: case 0x368: case 0x36C: case 0x374: case 0x378:  /* volumes, LFO/env, filter */
        if (cv < APU_VOICES) VS_W(cv, m - 0x300, arg);
        return;
    case 0x37C: if (cv < APU_VOICES) vs_set(cv, VS_PITCH_LINK, 0xFFFF0000u, arg >> 16); return;
    case 0x3A0: if (cv < APU_VOICES) vs_set(cv, VS_BA, 0xFFFFFF, arg); return;
    case 0x3A4: if (cv < APU_VOICES) vs_set(cv, VS_LBO, 0xFFFFFF, arg); return;
    case 0x3D8: if (cv < APU_VOICES) vs_set(cv, VS_OFFSET, 0xFFFFFF, arg); return;
    case 0x3DC: if (cv < APU_VOICES) vs_set(cv, VS_NEXT, 0xFFFFFF, arg); return;
    case 0x43C: {                                                       /* SET_HRIR_X: tap 30 and the ITD */
        int e = a->hrtf_entry;
        if (e >= APU_HRTF_ENTRIES) return;
        a->hrtf[e].hrir[0][30] = (int8_t)arg / 128.0f;
        a->hrtf[e].hrir[1][30] = (int8_t)(arg >> 8) / 128.0f;
        a->hrtf[e].itd = (int16_t)(arg >> 16) / 512.0f;                 /* s6.9 samples */
        return;
    }
    case 0x804: a->inbuf_sge = arg; return;
    case 0x808: apu_phys_w32(a->regs[R_VPSGEADDR / 4] + a->inbuf_sge * 8, arg & 0xFFFFF000u); return;
    case 0x1800: a->outbuf_sge = arg; return;
    case 0x1808: apu_phys_w32(a->regs[R_VPSGEADDR / 4] + a->outbuf_sge * 8, arg & 0xFFFFF000u); return;
    case 0x320: case 0x35C: {                                           /* SET_VOICE_SSL_A / _B */
        if (cv >= APU_VOICES) return;
        int l = m == 0x35C;
        a->v[cv].ssl_base[l] = arg >> 8;
        a->v[cv].ssl_count[l] = arg & 0xFF;
        return;
    }
    case 0x190: a->ssl_base_page = arg; return;                         /* SET_CURRENT_SSL */
    case 0x2C0:                                                         /* SET_HRTF_SUBMIXES */
        for (int i = 0; i < 4; i++) a->hrtf_submix[i] = (arg >> (8 * i)) & 0x1F;
        return;
    case 0x280: a->hrtf_headroom = arg & 7; return;
    case 0x8000:                                                        /* SE2FE_IDLE_VOICE: trap for DSOUND */
        if (a->regs[R_FETFORCE1 / 4] & FETFORCE1_IDLE_VOICE) {
            a->regs[R_FECTL / 4] = (a->regs[R_FECTL / 4] & ~(FECTL_MODE | FECTL_REASON)) | FECTL_TRAPPED | FECTL_REASON;
            a->set_irq = true;
        }
        return;
    }
    if (m >= 0x400 && m < 0x43C) {                                     /* SET_HRIR: taps 2n, 2n+1 of both ears */
        int e = a->hrtf_entry, k = (m - 0x400) / 4 * 2;
        if (e >= APU_HRTF_ENTRIES) return;
        a->hrtf[e].hrir[0][k] = (int8_t)arg / 128.0f;
        a->hrtf[e].hrir[1][k] = (int8_t)(arg >> 8) / 128.0f;
        a->hrtf[e].hrir[0][k + 1] = (int8_t)(arg >> 16) / 128.0f;
        a->hrtf[e].hrir[1][k + 1] = (int8_t)(arg >> 24) / 128.0f;
        return;
    }
    if (m >= 0x600 && m < 0x600 + 8 * 64) {                             /* SSL segments: offset, length pairs */
        apu_phys_w32(a->regs[R_VPSSLADDR / 4] + a->ssl_base_page * 8 + (m - 0x600), arg);
        return;
    }
    if (m >= 0x200 && m < 0x280) { a->submix_headroom[(m - 0x200) / 4] = arg & 7; return; }
    if (m >= 0x1000 && m < 0x1020) return;                              /* OUTBUF_BA / _LEN: unused by the VP */
    /* Written by DSOUND at start-up, meaning unknown (xemu ignores them too): 0x2A0-0x2BC (0xFFF each), 0x350, 0x370 */
    if ((m >= 0x2A0 && m < 0x2C0) || m == 0x350 || m == 0x370) return;
    static int warned[64];
    if (!warned[(m >> 2) & 63]++) fprintf(stderr, "[apu] unknown VP method 0x%04X = 0x%08X\n", m, arg);
}
