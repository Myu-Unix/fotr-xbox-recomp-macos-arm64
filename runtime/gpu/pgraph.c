/* The port's own NV2A: the graphics engine (PGRAPH). Methods arrive from the pusher (fifo.c) by subchannel; each
 * subchannel is bound to an object (SET_OBJECT, method 0) whose class decides what the methods mean. The classes
 * D3D uses: 0x97 Kelvin (3D), 0x62 2D surfaces, 0x9F image blit, 0x39 memory to memory, 0x19 clip, 0x12/0x72
 * beta (blend factors), 0x44 pattern, 0x4A gdi rect...
 *
 * Executed so far: what D3D's own control flow depends on. Its fences (the semaphore release, written to memory);
 * its software methods (NO_OPERATION with a parameter: trapped into PGRAPH's registers with an interrupt, the
 * pusher stopped until D3D's service routine clears it); its flips (FLIP_INCREMENT_WRITE advances the 3D write
 * index; FLIP_STALL stops the pusher until the vertical blank routine advances the read index through
 * PGRAPH_INCREMENT, which is what paces the game to the display).
 * Rendering (vk.c): CLEAR_SURFACE on the surfaces Kelvin's state describes; at FLIP_STALL (the end of a frame)
 * the recorded work is submitted and the colour surfaces written back to guest memory. Primitives (draw.c): vertex
 * state and assembly, vertex programs (vsh.c), textures (tex.c), texture stages and register combiners (psh.c),
 * blending (steps N3-N4; docs/recompilation.md). Every method is counted per class (FOTR_NV2A=1 prints the
 * counts at exit): the census of what the renderer has to implement. */
#include "gpu.h"
#include "../kernel.h"
#include <stdio.h>
#include <stdlib.h>

/* PGRAPH registers (offsets in its block, 0xFD400000) */
#define PG_INTR             0x0100
#define PG_INTR_ERROR       (1u << 20)
#define PG_NSOURCE          0x0108
#define PG_TRAPPED_ADDR     0x0704      /* method 0-12, subchannel 16-18, channel 20-24 */
#define PG_TRAPPED_DATA_LOW 0x0708
#define PG_SURFACE          0x0710      /* 3D flip indices: write 20-22, read 24-26, modulo 28-30 */
#define PG_INCREMENT        0x071C      /* bit 1: advance the 3D read index */
#define PG_FIFO             0x0720      /* bit 0: the pusher may feed PGRAPH */
#define PG(off) gpu_pgraph_regs[(off) / 4]

/* Kelvin methods (class 0x97) used here */
#define KELVIN_NO_OPERATION                0x0100
#define KELVIN_SET_FLIP_READ               0x0120
#define KELVIN_SET_FLIP_WRITE              0x0124
#define KELVIN_SET_FLIP_MODULO             0x0128
#define KELVIN_FLIP_INCREMENT_WRITE        0x012C
#define KELVIN_FLIP_STALL                  0x0130
#define KELVIN_SET_CONTEXT_DMA_SEMAPHORE   0x01A4
#define KELVIN_SET_BEGIN_END               0x17FC
#define KELVIN_SET_SEMAPHORE_OFFSET        0x1D6C
#define KELVIN_BACK_END_WRITE_SEMAPHORE_RELEASE 0x1D70

uint32_t gpu_kelvin[0x2000 / 4];        /* the last value of every Kelvin method (state the renderer reads) */
static uint32_t subch_class[8];
static uint32_t *stats;                 /* [class (8 bits)][method / 4 (11 bits)] */
static uint32_t dma_semaphore, semaphore_offset;
static int waiting_for_flip;

static uint32_t field(uint32_t r, int sh) { return r >> sh & 7; }
static void set_field(uint32_t off, int sh, uint32_t v) { PG(off) = (PG(off) & ~(7u << sh)) | (v & 7) << sh; }
static void advance(int sh) {                   /* a flip index + 1, modulo the number of buffers */
    uint32_t mod = field(PG(PG_SURFACE), 28);
    set_field(PG_SURFACE, sh, mod ? (field(PG(PG_SURFACE), sh) + 1) % mod : 0);
}

int gpu_pgraph_stalled(void) {
    if (PG(PG_INTR) & PG_INTR_ERROR) return 1;                /* a software method not serviced yet */
    if (!(PG(PG_FIFO) & 1)) return 1;
    if (waiting_for_flip) {                                   /* until the read index moves away from the write one */
        if (field(PG(PG_SURFACE), 24) == field(PG(PG_SURFACE), 20)) return 1;
        waiting_for_flip = 0;
    }
    return 0;
}

void gpu_pgraph_dump(FILE *f) {
    int stalled = (PG(PG_INTR) & PG_INTR_ERROR) || !(PG(PG_FIFO) & 1) ||     /* as gpu_pgraph_stalled, no side effect */
                  (waiting_for_flip && field(PG(PG_SURFACE), 24) == field(PG(PG_SURFACE), 20));
    fprintf(f, "  graphics engine: %s; software method %s (method %04X, value %08X); FIFO access %s; "
               "flip indices write %u read %u%s\n",
            stalled ? "STALLED" : "not stalled",
            PG(PG_INTR) & PG_INTR_ERROR ? "WAITING for D3D's service routine" : "none pending",
            PG(PG_TRAPPED_ADDR) & 0x1FFC, PG(PG_TRAPPED_DATA_LOW), PG(PG_FIFO) & 1 ? "on" : "OFF",
            field(PG(PG_SURFACE), 20), field(PG(PG_SURFACE), 24), waiting_for_flip ? ", waiting for the flip" : "");
}

int gpu_pgraph_write(uint32_t off, uint32_t v) {
    switch (off) {
    case PG_INCREMENT:
        if (v & 2) { advance(24); gpu_stats.flips_read++; }
        return 1;
    case PG_FIFO: return 1;
    }
    return 0;
}

static void stat(uint32_t cls, uint32_t m) { stats[(cls & 0xFF) << 11 | (m >> 2 & 0x7FF)]++; }

/* FOTR_NV2A=1: each distinct clear (surface state, flags, values, rect) once, the first 200 */
static void clear_census(uint32_t flags) {
    static uint64_t seen[256]; static int n;
    uint32_t key[] = { K(0x194), K(0x198), K(0x200), K(0x204), K(0x208), K(0x20C), K(0x210), K(0x214),
                       flags, K(0x1D8C), K(0x1D90), K(0x1D98), K(0x1D9C) };
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i < sizeof key / 4; i++) h = (h ^ key[i]) * 1099511628211ull;
    for (int i = 0; i < n; i++) if (seen[i] == h) return;
    if (n == 256) return;
    seen[n++] = h;
    GpuDma c = gpu_dma(K(0x194));
    fprintf(stderr, "[gpu] clear %02X: fmt %08X pitch %08X color %08X+%08X zeta %08X clip %08X %08X "
            "value %08X zs %08X rect %08X %08X\n", flags, K(0x208), K(0x20C), c.base, K(0x210), K(0x214),
            K(0x200), K(0x204), K(0x1D90), K(0x1D8C), K(0x1D98), K(0x1D9C));
}

/* The surfaces from Kelvin's state: SET_SURFACE_FORMAT (colour 0-3, zeta 4-7, type 8-11 (1 pitch, 2 swizzle),
 * anti-aliasing 12-15 (1: 2x1, 2: 2x2), log2 width 16-23 and height 24-31 when swizzled), SET_SURFACE_PITCH
 * (colour 0-15, zeta 16-31), the offsets in the colour and zeta DMA objects, the clip rectangle (x or y 0-15,
 * width or height 16-31) for a pitch surface's size. */
void gpu_surface_shape(GpuShape *sh) {
    uint32_t f = K(0x208);
    sh->color_fmt = (int)(f & 0xF); sh->zeta_fmt = (int)(f >> 4 & 0xF);
    sh->swz = (f >> 8 & 0xF) == 2;
    int aa = (int)(f >> 12 & 0xF);
    sh->aa_x = aa ? 2 : 1; sh->aa_y = aa == 2 ? 2 : 1;
    if (sh->swz) { sh->w = 1 << (f >> 16 & 0xFF); sh->h = 1 << (f >> 24 & 0xFF); }
    else {
        sh->w = (int)((K(0x200) & 0xFFFF) + (K(0x200) >> 16)) * sh->aa_x;
        sh->h = (int)((K(0x204) & 0xFFFF) + (K(0x204) >> 16)) * sh->aa_y;
    }
    sh->color_pitch = (int)(K(0x20C) & 0xFFFF); sh->zeta_pitch = (int)(K(0x20C) >> 16);
    GpuDma c = gpu_dma(K(0x194)), z = gpu_dma(K(0x198));
    sh->color_addr = c.base + K(0x210); sh->zeta_addr = z.base + K(0x214);
    if (!c.ok) sh->color_fmt = 0;
    if (!z.ok) sh->zeta_fmt = 0;
}

static void clear_surface(uint32_t flags) {
    if (gpu_log) clear_census(flags);
    GpuShape sh; gpu_surface_shape(&sh);
    uint32_t rx = K(0x1D98), ry = K(0x1D9C);           /* SET_CLEAR_RECT_*: min 0-15, max 16-31, inclusive */
    gvk_clear(&sh, flags, K(0x1D90), K(0x1D8C), (int)(rx & 0xFFFF) * sh.aa_x, (int)(ry & 0xFFFF) * sh.aa_y,
              (int)((rx >> 16) + 1) * sh.aa_x, (int)((ry >> 16) + 1) * sh.aa_y);
}

/* FOTR_NV2A=1: the distinct values of Kelvin's render state methods (0x0260-0x03FF, 0x09C0-0x09FF, 0x1D60-0x1D7F,
 * SET_SHADER_CLIP_PLANE_MODE, the shadow compare methods, SET_SHADER_STAGE_PROGRAM), up to 12 each: what the state
 * has to cover */
#define VC_LO(m) (((m) >= 0x0260 && (m) < 0x0400) || ((m) >= 0x09C0 && (m) < 0x0A00) || \
                  ((m) >= 0x1D60 && (m) < 0x1D80) || (m) == 0x17F8 || (m) == 0x1E68 || (m) == 0x1E6C || (m) == 0x1E70)
static uint32_t vc_val[0x2000 / 4][12]; static uint8_t vc_n[0x2000 / 4], vc_more[0x2000 / 4];
static void value_census(uint32_t m, uint32_t v) {
    unsigned i = m / 4;
    for (int k = 0; k < vc_n[i]; k++) if (vc_val[i][k] == v) return;
    if (vc_n[i] < 12) vc_val[i][vc_n[i]++] = v; else vc_more[i] = 1;
}

static void kelvin(unsigned subch, uint32_t m, uint32_t v) {
    gpu_kelvin[m / 4] = v;
    if (gpu_log && VC_LO(m)) value_census(m, v);
    if (gpu_draw_method(m, v)) {
        if (m == KELVIN_SET_BEGIN_END && v) gpu_stats.draws++;
        return;
    }
    switch (m) {
    case 0x1D94: clear_surface(v); break;                 /* CLEAR_SURFACE */
    case KELVIN_NO_OPERATION:                                 /* with a parameter: D3D's software method */
        if (!v) break;
        PG(PG_TRAPPED_ADDR) = m | subch << 16;
        PG(PG_TRAPPED_DATA_LOW) = v;
        PG(PG_NSOURCE) = 1;                                   /* notification */
        PG(PG_INTR) |= PG_INTR_ERROR;
        gpu_stats.traps++;
        gpu_update_irq();
        break;
    case KELVIN_SET_FLIP_READ:   set_field(PG_SURFACE, 24, v); break;
    case KELVIN_SET_FLIP_WRITE:  set_field(PG_SURFACE, 20, v); break;
    case KELVIN_SET_FLIP_MODULO: set_field(PG_SURFACE, 28, v); break;
    case KELVIN_FLIP_INCREMENT_WRITE: advance(20); break;
    case KELVIN_FLIP_STALL: gvk_sync(); waiting_for_flip = 1; break;
    case KELVIN_SET_CONTEXT_DMA_SEMAPHORE: dma_semaphore = v; break;
    case KELVIN_SET_SEMAPHORE_OFFSET: semaphore_offset = v; break;
    case KELVIN_BACK_END_WRITE_SEMAPHORE_RELEASE: {      /* D3D's fence: the value written to memory */
        GpuDma d = gpu_dma(dma_semaphore);
        if (!d.ok) { fprintf(stderr, "[gpu] semaphore release: no DMA object %08X\n", dma_semaphore); break; }
        W32(guest_phys(d.base + semaphore_offset), v);
        break;
    }
    }
}

void gpu_method(unsigned subch, uint32_t m, uint32_t v) {
    gpu_stats.methods++;
    if (m == 0) {                                             /* SET_OBJECT: bind a handle to the subchannel */
        uint32_t inst = gpu_object(v);
        subch_class[subch] = inst == GPU_NO_OBJECT ? 0xFF : gpu_object_class(inst);
        if (gpu_log > 1) fprintf(stderr, "[gpu] subchannel %u: object %08X class %02X\n", subch, v, subch_class[subch]);
        stat(subch_class[subch], 0);
        return;
    }
    uint32_t cls = subch_class[subch];
    stat(cls, m);
    if (gpu_log > 2) fprintf(stderr, "[gpu]   %u:%02X %04X = %08X\n", subch, cls, m, v);
    if (cls == 0x97) kelvin(subch, m, v);
}

void gpu_pgraph_report(void) {
    fprintf(stderr, "[gpu] methods by class and method:\n");
    for (uint32_t i = 0; i < 256u << 11; i++)
        if (stats[i]) fprintf(stderr, "  class %02X method %04X: %u\n", i >> 11, (i & 0x7FF) << 2, stats[i]);
    fprintf(stderr, "[gpu] Kelvin render state values:\n");
    for (unsigned i = 0; i < 0x800; i++) {
        if (!vc_n[i]) continue;
        fprintf(stderr, "  %04X:", i * 4);
        for (int k = 0; k < vc_n[i]; k++) fprintf(stderr, " %X", vc_val[i][k]);
        fprintf(stderr, "%s\n", vc_more[i] ? " ..." : "");
    }
    gpu_draw_report();
}

void gpu_pgraph_init(void) {
    stats = calloc(256u << 11, sizeof *stats);
    for (int i = 0; i < 8; i++) subch_class[i] = 0xFF;
    gpu_draw_init();
}
