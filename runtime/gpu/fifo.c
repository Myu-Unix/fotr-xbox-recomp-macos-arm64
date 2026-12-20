/* GPU backend "native" (FOTR_RENDERER=native): the port's own NV2A, no xemu code. See docs/runtime.md
 * ("Graphics") and docs/recompilation.md ("Native renderer").
 *
 * This file is the hardware D3D talks to, at the level it drives it:
 * - Registers (0xFD000000-0xFE000000, except PRAMIN) are trapped (runtime/mmio.c). Plain registers keep the last
 *   value written; interrupt status registers are write-1-to-clear; status registers D3D polls read as idle; the
 *   PCI and memory configuration mirrors read as an NV2A with 64 MiB. PRAMIN (0xFD700000, instance memory: RAMHT,
 *   DMA and graphics objects) stays plain guest memory.
 * - The push buffer runs synchronously on the guest thread: when D3D writes the channel's DMA_PUT, the commands
 *   from DMA_GET to PUT are processed at once and DMA_GET catches up. Every wait on GPU progress
 *   (D3D_BlockOnTime, KickOff's idle wait) is satisfied when it starts. No PFIFO thread, no CACHE1.
 * - Methods go to the graphics engine (runtime/gpu/pgraph.c). Counted per class and method: FOTR_NV2A=1 prints
 *   the counts at exit, FOTR_NV2A=2 logs object binds, FOTR_NV2A=3 every method.
 * - PCRTC: the vertical blank interrupt (bus level 3) when D3D has enabled it; the start address is the frame shown.
 * - PVIDEO: the overlay registers (XMV movies), composited on the frame by runtime/nv2a.c.
 * Register offsets and push buffer command formats are the NV2A's (NV4x family), as D3D writes them; checked
 * against what D3D does in the binary where noted. */
#include "gpu.h"
#include "../nv2a_backend.h"
#include "../mmio.h"
#include "../kernel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NV_USER    0x00800000u        /* channel control areas, 64 KiB each: DMA_PUT 0x40, DMA_GET 0x44 */

/* registers (offsets from NV_BASE) */
#define PMC_INTR_0        0x000100u
#define PMC_INTR_EN_0     0x000140u
#define PBUS_PCI_ID       0x001800u
#define PBUS_PCI_REV      0x001808u
#define PFIFO_INTR_0      0x002100u
#define PFIFO_INTR_EN     0x002140u
#define PFIFO_RAMHT       0x002210u
#define PFIFO_RUNOUT      0x002400u
#define PFIFO_C1_STATUS   0x003214u
#define PFIFO_C1_PULL0    0x003220u
#define PFIFO_DMA_PUT     0x003240u
#define PFIFO_DMA_GET     0x003244u
#define PFIFO_DMA_STATE   0x003250u
#define PFIFO_DMA_SUBR    0x00324Cu   /* CACHE1_DMA_SUBROUTINE: return address 2-28, bit 0 in a call */
#define PVIDEO_INTR       0x008100u
#define PVIDEO_BUFFER     0x008700u   /* bit 0: buffer 0 in use */
#define PVIDEO_STOP       0x008704u
#define PVIDEO_BASE       0x008900u   /* buffer 0; buffer 1 at +4 for each of these */
#define PVIDEO_LIMIT      0x008908u
#define PVIDEO_OFFSET     0x008920u
#define PVIDEO_SIZE_IN    0x008928u   /* width 0-10, height 16-26 */
#define PVIDEO_POINT_IN   0x008930u   /* s 0-14, t 17-31 */
#define PVIDEO_DS_DX      0x008938u   /* input step per output pixel, 12.20 fixed point */
#define PVIDEO_DT_DY      0x008940u
#define PVIDEO_POINT_OUT  0x008948u   /* x 0-11, y 16-27 */
#define PVIDEO_SIZE_OUT   0x008950u
#define PVIDEO_FORMAT     0x008958u   /* pitch 0-12, colour 16-17, display (colour key) bit 20 */
#define PVIDEO_COLOR_KEY  0x008B00u
#define PTIMER_INTR_0     0x009100u
#define PTIMER_INTR_EN    0x009140u
#define PTIMER_TIME_0     0x009400u
#define PTIMER_TIME_1     0x009410u
#define PFB_CFG0          0x100200u
#define PFB_CSTATUS       0x10020Cu
#define PFB_WBC           0x100410u
#define PGRAPH_INTR       0x400100u
#define PGRAPH_INTR_EN    0x400140u
#define PGRAPH_STATUS     0x400700u
#define PCRTC_INTR_0      0x600100u
#define PCRTC_INTR_EN_0   0x600140u
#define PCRTC_START       0x600800u

static uint32_t *regs;                  /* 16 MiB of register backing store, the PRAMIN part unused */
uint32_t *gpu_pgraph_regs;              /* regs + 0x400000: PGRAPH's block, shared with pgraph.c */
static uint64_t t0;
GpuStats gpu_stats;
int gpu_log;

static uint64_t mono_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/* ---------------------------------------------------------------- objects: RAMHT and instance memory
 * RAMHT entries (8 bytes) as D3D writes them (0x1967C9): the handle, then a context word whose low 16 bits are the
 * object's instance address >> 4. Objects live in PRAMIN: a DMA object is {class | flags | adjust << 20, limit,
 * frame | 3, frame | 3} (0x197F6F); a graphics object starts with its class in the low byte. The table is searched
 * linearly rather than hashed (2048 slots); lookups happen only at object binds and context DMA changes. */
static uint32_t pramin(uint32_t off) { return R32(NV_BASE + NV_PRAMIN + off); }

uint32_t gpu_object(uint32_t handle) {
    uint32_t ramht = (regs[PFIFO_RAMHT / 4] & 0x1F0) << 8;  /* base in 4 KiB units (bits 4-8) */
    for (uint32_t i = 0; i < 2048; i++) {
        uint32_t e = ramht + i * 8;
        if (pramin(e) == handle && pramin(e + 4)) return (pramin(e + 4) & 0xFFFF) << 4;
    }
    return GPU_NO_OBJECT;
}
uint32_t gpu_object_class(uint32_t inst) { return pramin(inst) & 0xFF; }

GpuDma gpu_dma(uint32_t handle) {
    GpuDma d = {0};
    uint32_t inst = gpu_object(handle);
    if (inst == GPU_NO_OBJECT) return d;
    uint32_t w0 = pramin(inst), w1 = pramin(inst + 4), w2 = pramin(inst + 8);
    d.base = (w2 & 0xFFFFF000u) | (w0 >> 20);
    d.limit = w1;
    d.ok = 1;
    return d;
}

/* ---------------------------------------------------------------- the pusher
 * Runs the channel's push buffer from DMA_GET to DMA_PUT, on whichever thread writes the register that lets it go
 * on (the guest lock is held: D3D's kick-off on the game's thread, D3D's interrupt service routine on the DPC
 * thread). Commands (NV4x/NV2A pusher): 0x20000000|a old jump, a|1 jump, a|2 call, 0x00020000 return, else a
 * method header: count (bits 18-28), subchannel (13-15), method (2-12), bit 30 for a non-increasing method.
 * Addresses are physical (contiguous memory).
 * It stops where the graphics engine stalls (gpu_pgraph_stalled: a software method waiting for its interrupt to be
 * serviced, a flip waiting for the vertical blank, FIFO access off), possibly inside a method header, and goes on
 * when the register that ends the stall is written.
 * Calls: one level, as on the hardware. D3D_RunPushBuffer's interrupt form (0x191530: NOP with software method 3,
 * then a CALL into the prebuilt push buffer) relies on the pusher fetching ahead of PGRAPH: the call is taken before
 * the software method runs, and D3D's service routine (0x198E90) patches the buffer's tail with a JUMP back and
 * writes DMA_SUBROUTINE with bit 0 clear, cancelling the call. This pusher is synchronous, so that write comes before
 * the call is read: it is kept (cancel_call) and the next CALL then goes in without entering a call. Without it the
 * next call is nested and the pusher stops: the game froze entering Hobbiton. */
static struct {
    uint32_t ret, method, subch, count;     /* count: values left in the current method header */
    int in_call, ni, running, cancel_call;
} pu;
/* The last jumps, calls and returns, for the watchdog's report */
static struct { uint32_t at, cmd, to; } flow[16];
static unsigned nflow;
static void note_flow(uint32_t at, uint32_t cmd, uint32_t to) {
    flow[nflow % 16].at = at; flow[nflow % 16].cmd = cmd; flow[nflow % 16].to = to; nflow++;
}
static void set_in_call(int on, uint32_t ret) {
    pu.in_call = on; pu.ret = ret;
    regs[PFIFO_DMA_SUBR / 4] = (ret & 0x1FFFFFFCu) | (on ? 1u : 0u);
}

static void run_pusher(void) {
    uint32_t user = NV_USER;                                  /* channel 0 */
    if (pu.running) return;                                   /* resumed from inside itself: it goes on anyway */
    pu.running = 1;
    uint32_t get = regs[(user + 0x44) / 4];
    long guard = 0;
    for (;;) {
        if (gpu_pgraph_stalled()) { gpu_stats.stalls++; break; }
        if (pu.count) {
            uint32_t v = R32(guest_phys(get));
            get += 4; pu.count--;
            regs[(user + 0x44) / 4] = get;                    /* GET as the method executes (a trap reads it) */
            gpu_method(pu.subch, pu.method, v);
            if (!pu.ni) pu.method += 4;
            continue;
        }
        uint32_t put = regs[(user + 0x40) / 4];
        if (get == put) break;
        if (++guard > 50000000) { fprintf(stderr, "[gpu] pusher runaway at %08X\n", get); break; }
        uint32_t cmd = R32(guest_phys(get));
        int cancel = pu.cancel_call;
        pu.cancel_call = 0;
        if ((cmd & 0xE0000003u) == 0x20000000u) { note_flow(get, cmd, cmd & 0x1FFFFFFCu); get = cmd & 0x1FFFFFFCu; continue; }
        if ((cmd & 3) == 1) { note_flow(get, cmd, cmd & 0xFFFFFFFCu); get = cmd & 0xFFFFFFFCu; continue; }
        if ((cmd & 3) == 2) {
            note_flow(get, cmd, cmd & 0xFFFFFFFCu);
            if (cancel) { get = cmd & 0xFFFFFFFCu; continue; } /* cancelled before it was read: a jump */
            if (pu.in_call) { fprintf(stderr, "[gpu] nested push buffer call at %08X\n", get); break; }
            set_in_call(1, get + 4); get = cmd & 0xFFFFFFFCu; continue;
        }
        if (cmd == 0x00020000u) {
            note_flow(get, cmd, pu.ret);
            if (!pu.in_call) { fprintf(stderr, "[gpu] return without call at %08X\n", get); break; }
            get = pu.ret; set_in_call(0, pu.ret); continue;
        }
        if ((cmd & 0xA0030003u) != 0) {
            fprintf(stderr, "[gpu] unknown push buffer command %08X at %08X\n", cmd, get);
            get += 4; continue;
        }
        pu.count = (cmd >> 18) & 0x7FF; pu.subch = (cmd >> 13) & 7; pu.method = cmd & 0x1FFC;
        pu.ni = (cmd >> 30) & 1;
        get += 4;
    }
    regs[(user + 0x44) / 4] = get;
    regs[PFIFO_DMA_GET / 4] = get;
    pu.running = 0;
}
void gpu_kick(void) { gpu_stats.kickoffs++; run_pusher(); }

/* ---------------------------------------------------------------- registers */
/* PMC_INTR_0: the blocks with an interrupt both pending and enabled (PFIFO bit 8, PGRAPH 12, PTIMER 20, PCRTC 24) */
static uint32_t intr_pending(void) {
    uint32_t r = 0;
    if (regs[PFIFO_INTR_0 / 4] & regs[PFIFO_INTR_EN / 4]) r |= 0x100;
    if (regs[PGRAPH_INTR / 4] & regs[PGRAPH_INTR_EN / 4]) r |= 0x1000;
    if (regs[PTIMER_INTR_0 / 4] & regs[PTIMER_INTR_EN / 4]) r |= 0x100000;
    if (regs[PCRTC_INTR_0 / 4] & regs[PCRTC_INTR_EN_0 / 4]) r |= 0x1000000;
    return r;
}
/* Raise the GPU's interrupt (bus level 3) if a block has one pending: D3D's service routine runs on the DPC thread */
void gpu_update_irq(void) {
    if (intr_pending() && (regs[PMC_INTR_EN_0 / 4] & 1)) kernel_interrupt(3);
}

static uint32_t nv_read(uint32_t a, int size) {
    uint32_t off = a - NV_BASE, r = off & ~3u, v;
    switch (r) {
    case PMC_INTR_0: v = intr_pending(); break;
    case PBUS_PCI_ID: v = 0x02A010DEu; break;                 /* NV2A, NVIDIA */
    case PBUS_PCI_REV: v = 0x030000A1u; break;
    case PFB_CSTATUS: v = NV_VRAM_SIZE; break;                /* 64 MiB */
    case PFB_WBC: v = regs[r / 4] & ~0x10000u; break;         /* write-combine flush: done at once */
    case PFIFO_DMA_STATE: v = 0; break;                       /* not busy */
    case PFIFO_RUNOUT: v = 0x10; break;                       /* low mark (empty) */
    case PFIFO_C1_STATUS: v = 0x10; break;                    /* empty */
    case PFIFO_C1_PULL0: v = regs[r / 4] & ~0x10u; break;     /* puller not busy */
    case PGRAPH_STATUS: v = 0; break;                         /* idle */
    case PGRAPH_INTR: v = regs[r / 4]; break;
    case PVIDEO_STOP: v = 0; break;
    case PTIMER_TIME_0: v = (uint32_t)(mono_ns() - t0) & 0xFFFFFFE0u; break;
    case PTIMER_TIME_1: v = (uint32_t)((mono_ns() - t0) >> 32) & 0x1FFFFFFFu; break;
    default: v = regs[r / 4];
    }
    if (size == 4) return v;
    unsigned sh = (off & 3) * 8;
    return size == 2 ? (v >> sh) & 0xFFFF : (v >> sh) & 0xFF;
}

static void nv_write(uint32_t a, int size, uint32_t v) {
    uint32_t off = a - NV_BASE, r = off & ~3u;
    if (size != 4) {                                          /* merge a narrow write into the register */
        unsigned sh = (off & 3) * 8; uint32_t mask = (size == 2 ? 0xFFFFu : 0xFFu) << sh;
        v = (regs[r / 4] & ~mask) | ((v << sh) & mask);
    }
    if (gpu_log > 1 && r >= 0x8000u && r < 0x9000u) fprintf(stderr, "[gpu] PVIDEO %04X = %08X\n", r, v);
    switch (r) {
    case PFIFO_INTR_0: case PTIMER_INTR_0: case PCRTC_INTR_0: case PVIDEO_INTR:
        regs[r / 4] &= ~v; return;                            /* write 1 to clear */
    case PGRAPH_INTR:                                         /* a serviced software method lets the pusher go on */
        regs[r / 4] &= ~v; run_pusher(); return;
    case NV_USER + 0x40:                                      /* channel 0 DMA_PUT: kick off */
        regs[r / 4] = v; regs[PFIFO_DMA_PUT / 4] = v;
        gpu_kick();
        return;
    case NV_USER + 0x44:                                      /* GET set by D3D: no command in progress */
        regs[r / 4] = v; regs[PFIFO_DMA_GET / 4] = v; pu.count = 0; pu.in_call = 0; pu.cancel_call = 0; return;
    case PFIFO_DMA_GET:
        regs[r / 4] = v; regs[(NV_USER + 0x44) / 4] = v; pu.count = 0; pu.in_call = 0; pu.cancel_call = 0; return;
    case PFIFO_DMA_SUBR:                                      /* D3D's service routine (see the pusher) */
        pu.cancel_call = !(v & 1) && !pu.in_call && !pu.count;
        set_in_call(v & 1, v & ~3u);
        return;
    case PCRTC_START: regs[r / 4] = v; gpu_stats.flips++; return;   /* the frame shown from the next vblank */
    case PVIDEO_STOP: if (v & 1) regs[PVIDEO_BUFFER / 4] = 0; return;  /* bit 0: overlay off */
    }
    regs[r / 4] = v;
    if (r >= 0x400000u && r < 0x402000u && gpu_pgraph_write(r - 0x400000u, v)) run_pusher();
}

/* ---------------------------------------------------------------- the backend */
static void native_vblank(void) {
    regs[PCRTC_INTR_0 / 4] |= 1;
    gpu_update_irq();
}

static int native_overlay(Nv2aOverlay *o) {
    uint32_t size_in = regs[PVIDEO_SIZE_IN / 4];
    if (!(regs[PVIDEO_BUFFER / 4] & 1) || size_in == 0xFFFFFFFFu) return 0;
    uint32_t fmt = regs[PVIDEO_FORMAT / 4], pin = regs[PVIDEO_POINT_IN / 4], pout = regs[PVIDEO_POINT_OUT / 4],
             sout = regs[PVIDEO_SIZE_OUT / 4], ds = regs[PVIDEO_DS_DX / 4], dt = regs[PVIDEO_DT_DY / 4];
    o->addr = regs[PVIDEO_BASE / 4] + regs[PVIDEO_OFFSET / 4];
    o->pitch = fmt & 0x1FFF;
    o->format = (int)(fmt >> 16 & 3);
    o->color_key_enabled = (int)(fmt >> 20 & 1);
    o->color_key = regs[PVIDEO_COLOR_KEY / 4] & 0xFFFFFF;
    o->in_w = (int)(size_in & 0x7FF); o->in_h = (int)(size_in >> 16 & 0x7FF);
    o->in_s = (int)(pin & 0x7FFF);    o->in_t = (int)(pin >> 17);
    o->out_x = (int)(pout & 0xFFF);   o->out_y = (int)(pout >> 16 & 0xFFF);
    o->out_w = (int)(sout & 0xFFF);   o->out_h = (int)(sout >> 16 & 0xFFF);
    o->scale_x = ds ? ds / 1048576.0f : 1.0f;
    o->scale_y = dt ? dt / 1048576.0f : 1.0f;
    return 1;
}

static int native_frame(Nv2aFrame *f) {
    int w, h, pitch, bpp;
    if (!nv2a_av_mode(&w, &h, &pitch, &bpp)) return 0;
    kernel_lock();
    uint32_t start = regs[PCRTC_START / 4];
    Nv2aOverlay o;
    int ov = native_overlay(&o);
    kernel_unlock();
    if (nv2a_debug()) {
        static int n;
        if (n++ % 60 == 0) fprintf(stderr, "[gpu] scan-out 0x%08X %dx%d pitch %d bpp %d\n", start, w, h, pitch, bpp);
    }
    return nv2a_compose(f, start, w, h, pitch, bpp, ov ? &o : NULL);
}

static void native_report(void) {
    fprintf(stderr, "[gpu] %llu kickoffs, %llu stalls, %llu software methods, %llu flips read, %llu methods, %llu draws, "
            "%llu flips, %llu clears, %llu syncs\n", (unsigned long long)gpu_stats.kickoffs, (unsigned long long)gpu_stats.stalls,
            (unsigned long long)gpu_stats.traps, (unsigned long long)gpu_stats.flips_read, (unsigned long long)gpu_stats.methods,
            (unsigned long long)gpu_stats.draws, (unsigned long long)gpu_stats.flips,
            (unsigned long long)gpu_stats.clears, (unsigned long long)gpu_stats.syncs);
    if (gpu_log >= 1) gpu_pgraph_report();
}

static void native_init(void) {
    regs = calloc(1, 16u << 20);
    gpu_pgraph_regs = regs + 0x400000u / 4;
    const char *e = getenv("FOTR_NV2A");
    gpu_log = e ? atoi(e) : 0;
    t0 = mono_ns();
    gpu_pgraph_init();
    gvk_init();
    mmio_map(NV_BASE, NV_BASE + NV_PRAMIN, nv_read, nv_write);
    mmio_map(NV_BASE + NV_USER, NV_BASE + 0x01000000u, nv_read, nv_write);
    atexit(native_report);
}

/* For the watchdog: where the pusher is, why it stopped, the last jumps and calls (read without the guest lock) */
static void native_dump(FILE *f) {
    uint32_t get = regs[(NV_USER + 0x44) / 4], put = regs[(NV_USER + 0x40) / 4];
    fprintf(f, "  pusher: GET %08X PUT %08X (%s)%s; in a call: %s (return %08X)%s; method %04X subch %u, %u left\n",
            get, put, get == put ? "all read" : "commands waiting", pu.running ? ", running" : "",
            pu.in_call ? "yes" : "no", pu.ret, pu.cancel_call ? ", call cancelled" : "", pu.method, pu.subch, pu.count);
    gpu_pgraph_dump(f);
    fprintf(f, "  interrupts pending %08X, enabled %08X; PFIFO %08X PGRAPH %08X PCRTC %08X\n", intr_pending(),
            regs[PMC_INTR_EN_0 / 4], regs[PFIFO_INTR_0 / 4], regs[PGRAPH_INTR / 4], regs[PCRTC_INTR_0 / 4]);
    fprintf(f, "  counts: %llu kick-offs, %llu stalls, %llu methods, %llu draws, %llu flips, %llu software methods\n",
            (unsigned long long)gpu_stats.kickoffs, (unsigned long long)gpu_stats.stalls,
            (unsigned long long)gpu_stats.methods, (unsigned long long)gpu_stats.draws,
            (unsigned long long)gpu_stats.flips, (unsigned long long)gpu_stats.traps);
    fprintf(f, "  last jumps, calls, returns (oldest first):\n");
    for (unsigned i = nflow > 16 ? nflow - 16 : 0; i < nflow; i++)
        fprintf(f, "    at %08X %08X -> %08X\n", flow[i % 16].at, flow[i % 16].cmd, flow[i % 16].to);
    fprintf(f, "  push buffer around GET:");
    for (int i = -4; i < 8; i++) fprintf(f, "%s%08X", i == 0 ? " [" : " ", R32(guest_phys(get + 4 * (uint32_t)i)));
    fprintf(f, "\n");
}

const Nv2aBackend nv2a_backend_native = { "native", native_init, native_vblank, native_frame, NULL, native_dump };
