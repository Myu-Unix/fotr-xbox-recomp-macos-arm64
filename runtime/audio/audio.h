/* The port's own MCPX APU (FOTR_AUDIO=native): no xemu code. Internal to runtime/audio/. See docs/runtime.md ("Audio").
 *
 * DSOUND runs as lifted code on it, as on xemu's APU: the front end (FE) takes DSOUND's methods,
 * the voice processor (VP) reads the voices DSOUND keeps in guest memory, mixes them into 32 mixbins every 32
 * samples, and the GP and EP DSPs are stood in for (runtime/audio/apu.c, "DSPs"). Register and voice layouts are
 * the hardware's, as xemu documents them (xemu: hw/xbox/mcpx/apu/apu_regs.h); the code is the port's.
 */
#ifndef FOTR_AUDIO_H
#define FOTR_AUDIO_H
#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>

#define APU_VOICES      256
#define APU_3D_VOICES   64           /* voices 0-63 can have an HRTF */
#define APU_FRAME       32           /* samples per VP frame (48 kHz: 0.67 ms) */
#define APU_BINS        32
#define APU_MP_BIN      31           /* the multipass submix bin DSOUND uses */
#define APU_HRTF_TAPS   31
#define APU_HRTF_ENTRIES 128
#define APU_HRTF_MAXDELAY 42

/* APU registers (offsets in the 512 KiB window) */
#define R_ISTS          0x1000       /* interrupt status, write 1 to clear */
#define   ISTS_GINT     (1u << 0)
#define   ISTS_FETINT   (1u << 4)    /* FE trapped */
#define   ISTS_FENINT   (1u << 5)    /* notifier written */
#define   ISTS_FEVINT   (1u << 6)    /* voice */
#define R_IEN           0x1004
#define R_FECTL         0x1100
#define   FECTL_MODE    0xE0u
#define   FECTL_HALTED  0x80u
#define   FECTL_TRAPPED 0xE0u
#define   FECTL_REASON  0xF00u
#define R_FECV          0x1110       /* current voice */
#define R_FEAV          0x1118       /* antecedent voice: handle 15:0, list 17:16 */
#define R_FENADDR       0x115C       /* notifier memory */
#define R_FEDECMETH     0x1300
#define R_FEDECPARAM    0x1304
#define R_FEMEMADDR     0x1324
#define R_FEMEMDATA     0x1334
#define R_FETFORCE1     0x1504
#define   FETFORCE1_IDLE_VOICE (1u << 15)
#define R_SECTL         0x2000
#define   SECTL_XCNTMODE 0x18u
#define R_XGSCNT        0x200C       /* sample counter */
#define R_VPVADDR       0x202C       /* voice array */
#define R_VPSGEADDR     0x2030       /* buffer page table */
#define R_VPSSLADDR     0x2034       /* stream segment list */
#define R_GPSADDR       0x2040       /* GP scratch page table */
#define R_EPSADDR       0x2048
#define R_TVL2D         0x2054       /* voice lists: top, current, next (2D, 3D, multipass) */

/* Voice structure (128 bytes each at VPVADDR) */
#define VS_SIZE         0x80
#define VS_VBIN         0x00
#define VS_FMT          0x04
#define VS_ENV0         0x08
#define VS_ENVA         0x0C
#define VS_ENV1         0x10
#define VS_ENVF         0x14
#define VS_MISC         0x18
#define VS_HRTF         0x1C
#define VS_BA           0x20
#define VS_LBO          0x24
#define VS_ECNT         0x34
#define VS_STATE        0x54
#define   ST_PAUSED     (1u << 18)
#define   ST_NEW        (1u << 20)
#define   ST_ACTIVE     (1u << 21)
#define   ST_EFCUR      0x0F000000u
#define   ST_EACUR      0xF0000000u
#define VS_OFFSET       0x58         /* CBO 23:0, EA level 31:24 */
#define VS_NEXT         0x5C         /* EBO 23:0, EF level 31:24 */
#define VS_VOLA         0x60
#define VS_VOLB         0x64
#define VS_VOLC         0x68
#define VS_LFO_ENV      0x6C
#define VS_FCA          0x74
#define VS_FCB          0x78
#define VS_PITCH_LINK   0x7C         /* next voice 15:0, pitch 31:16 */

#define FMT_MP_BIN      (0x1Fu << 16)
#define FMT_SPB         (0x1Fu << 16)
#define FMT_MULTIPASS   (1u << 21)
#define FMT_PERSIST     (1u << 23)
#define FMT_STREAM      (1u << 24)
#define FMT_LOOP        (1u << 25)
#define FMT_CLEAR_MIX   (1u << 26)
#define FMT_STEREO      (1u << 27)
#define FMT_SSIZE       (3u << 28)   /* U8, S16, S24, S32 */
#define FMT_CSIZE       (3u << 30)   /* B8, B16, ADPCM, B32 */
#define CSIZE_ADPCM     2

/* Envelope states (EFCUR, EACUR) */
enum { ENV_OFF, ENV_DELAY, ENV_ATTACK, ENV_HOLD, ENV_DECAY, ENV_SUSTAIN, ENV_RELEASE, ENV_FORCE_RELEASE };

typedef struct {
    float buf[2][APU_HRTF_TAPS + APU_HRTF_MAXDELAY];
    float cur[2][APU_HRTF_TAPS], tar[2][APU_HRTF_TAPS];
    float itd_cur, itd_tar;
    int pos;
} Hrtf;

/* What the VP keeps of a voice outside guest memory */
typedef struct {
    uint32_t ssl_base[2];            /* stream segment lists A and B: first page, count */
    uint8_t ssl_count[2];
    int ssl_index, ssl_seg;
    double phase;                    /* resampler position between hist[1] and hist[2] */
    float hist[4][2];                /* the last four source samples (cubic interpolation) */
    int primed;                      /* source samples read since the voice started */
    int adpcm_block;                 /* decoded ADPCM block in adpcm[] (-1: none) */
    int16_t adpcm[65 * 2];
    float svf[2][2];                 /* low-pass filter state per channel: band, low */
    Hrtf hrtf;
} Voice;

/* A DSP as stood in for: its memories and registers (runtime/audio/apu.c) */
typedef struct { uint32_t x[0x1800], y[0x800], p[0x1000], regs[0x10000 / 4]; bool running; } Dsp;

typedef struct {
    pthread_mutex_t lock;            /* methods (guest thread) against the frame (APU thread) */
    pthread_cond_t cond;
    uint32_t regs[0x20000 / 4];
    Voice v[APU_VOICES];
    uint64_t locked[APU_VOICES / 64];
    uint32_t ssl_base_page;
    uint8_t hrtf_submix[4], hrtf_headroom, submix_headroom[APU_BINS];
    int hrtf_entry;
    struct { float hrir[2][APU_HRTF_TAPS]; float itd; } hrtf[APU_HRTF_ENTRIES];
    uint32_t inbuf_sge, outbuf_sge;
    bool set_irq;
    uint64_t frames;                 /* VP frames since start (XGSCNT = frames * 32) */
    /* The DSPs (stood in for: plain memories, the boot copy and the GP's mailbox; runtime/audio/apu.c) */
    Dsp gp, ep;
} Apu;

extern Apu g_apu;

/* Guest physical memory */
uint32_t apu_phys_r32(uint32_t pa);
void apu_phys_w32(uint32_t pa, uint32_t v);
void apu_phys_w8(uint32_t pa, uint8_t v);
const uint8_t *apu_phys_ptr(uint32_t pa);

/* voice.c: the VP. Lock held. */
void vp_frame(float mix[APU_BINS][APU_FRAME]);
void vp_voice_on(uint16_t v);
void vp_voice_release(uint16_t v);
void vp_voice_off(uint16_t v);
void vp_set_hrtf_target(uint16_t v, int entry);
void vp_reset_voice(uint16_t v);
uint32_t vs_get(uint16_t v, uint32_t off, uint32_t mask);
void vs_set(uint16_t v, uint32_t off, uint32_t mask, uint32_t val);
void apu_notify(uint16_t v, int notifier);
void fe_method(uint32_t method, uint32_t arg);
extern int g_apu_debug;

#endif
