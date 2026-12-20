/* Memory-mapped I/O for lifted code. Lifted code reads and writes guest memory with plain host loads and stores
 * (R32/W32 in x86.h), and the address of a device register is only known at run time (D3D keeps the NV2A's base,
 * 0xFD000000, in a structure). So a device's register pages are mapped PROT_NONE in the guest space: an access
 * faults, and the handler here decodes the faulting arm64 load or store, calls the device and resumes after it.
 *
 * Decoded: the integer load/store forms clang emits for memcpy-based accesses (LDR/STR and the byte, half-word
 * and signed variants, with an unsigned, unscaled, pre- or post-indexed immediate or a register offset) and
 * LDP/STP of W or X registers. Anything else in a device range aborts with the instruction word. */
#include "mmio.h"
#include "x86.h"
#include "guest.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>

#define MAX_RANGES 8
static struct { uint32_t lo, hi; MmioRead rd; MmioWrite wr; } ranges[MAX_RANGES];
static int nranges;
static struct sigaction prev_segv, prev_bus;

static int find(uint32_t a) {
    for (int i = 0; i < nranges; i++) if (a >= ranges[i].lo && a < ranges[i].hi) return i;
    return -1;
}

static uint64_t xreg(_STRUCT_ARM_THREAD_STATE64 *ss, unsigned r, int sp) {
    if (r == 31) return sp ? ss->__sp : 0;
    if (r == 29) return ss->__fp;
    if (r == 30) return ss->__lr;
    return ss->__x[r];
}
static void set_xreg(_STRUCT_ARM_THREAD_STATE64 *ss, unsigned r, uint64_t v, int sp) {
    if (r == 31) { if (sp) ss->__sp = v; return; }
    if (r == 29) ss->__fp = v; else if (r == 30) ss->__lr = v; else ss->__x[r] = v;
}

static uint64_t access_rd(uint64_t host, int size) {
    uint32_t a = (uint32_t)(host - (uint64_t)(uintptr_t)g_mem);
    int i = find(a);
    if (i < 0) { uint64_t v = 0; memcpy(&v, (void *)(uintptr_t)host, size); return v; }
    if (size == 8) return ranges[i].rd(a, 4) | (uint64_t)ranges[i].rd(a + 4, 4) << 32;
    return ranges[i].rd(a, size);
}
static void access_wr(uint64_t host, int size, uint64_t v) {
    uint32_t a = (uint32_t)(host - (uint64_t)(uintptr_t)g_mem);
    int i = find(a);
    if (i < 0) { memcpy((void *)(uintptr_t)host, &v, size); return; }
    if (size == 8) { ranges[i].wr(a, 4, (uint32_t)v); ranges[i].wr(a + 4, 4, (uint32_t)(v >> 32)); return; }
    ranges[i].wr(a, size, (uint32_t)v);
}

static uint64_t extend(uint64_t v, int size, int sign) {
    if (!sign || size == 8) return v;
    int bits = size * 8;
    return (uint64_t)((int64_t)(v << (64 - bits)) >> (64 - bits));
}

/* Emulate one load/store. Returns 0 if the instruction is not one of the decoded forms. */
static int emulate(_STRUCT_ARM_THREAD_STATE64 *ss, uint32_t ins) {
    unsigned rt = ins & 31, rn = (ins >> 5) & 31;
    if ((ins & 0x3A000000u) == 0x28000000u) {                     /* LDP/STP (integer: V = 0) */
        if (ins & (1u << 26)) return 0;
        unsigned opc = ins >> 30, mode = (ins >> 23) & 3, load = (ins >> 22) & 1, rt2 = (ins >> 10) & 31;
        if (opc == 1 || opc == 3 || mode == 0) return 0;          /* LDPSW, no-allocate pairs */
        int size = opc == 2 ? 8 : 4;
        int64_t imm = ((int64_t)(int32_t)(ins << 10) >> 25) * size;
        uint64_t base = xreg(ss, rn, 1), a = mode == 1 ? base : base + imm;
        if (load) {
            uint64_t v1 = access_rd(a, size), v2 = access_rd(a + size, size);
            set_xreg(ss, rt, v1, 0); set_xreg(ss, rt2, v2, 0);
        } else {
            access_wr(a, size, xreg(ss, rt, 0)); access_wr(a + size, size, xreg(ss, rt2, 0));
        }
        if (mode != 2) set_xreg(ss, rn, base + imm, 1);
        return 1;
    }
    if ((ins & 0x3B000000u) != 0x38000000u && (ins & 0x3B000000u) != 0x39000000u) return 0;
    if (ins & (1u << 26)) return 0;                               /* SIMD&FP register */
    unsigned sz = ins >> 30, opc = (ins >> 22) & 3;
    int size = 1 << sz;
    uint64_t base = xreg(ss, rn, 1), a;
    int wb = 0; int64_t post = 0;
    if (ins & (1u << 24)) {                                       /* unsigned immediate */
        a = base + (((ins >> 10) & 0xFFF) << sz);
    } else if ((ins & (1u << 21)) && ((ins >> 10) & 3) == 2) {   /* register offset */
        unsigned rm = (ins >> 16) & 31, option = (ins >> 13) & 7, s = (ins >> 12) & 1;
        uint64_t off = xreg(ss, rm, 0);
        switch (option) {
        case 2: off = (uint32_t)off; break;                       /* UXTW */
        case 6: off = (uint64_t)(int64_t)(int32_t)off; break;     /* SXTW */
        case 3: case 7: break;                                    /* LSL / SXTX */
        default: return 0;
        }
        a = base + (s ? off << sz : off);
    } else if (!(ins & (1u << 21))) {                             /* unscaled, post- or pre-indexed */
        int64_t imm9 = (int64_t)(int32_t)(ins << 11) >> 23;
        unsigned kind = (ins >> 10) & 3;
        if (kind == 0) a = base + imm9;
        else if (kind == 1) { a = base; wb = 1; post = imm9; }
        else if (kind == 3) { a = base + imm9; wb = 1; post = imm9; }
        else return 0;
    } else return 0;
    if (opc == 0) access_wr(a, size, xreg(ss, rt, 0));
    else {
        int sign = opc >= 2, to32 = opc == 3;
        if (sz == 3 && opc >= 2) return 0;                        /* PRFM */
        uint64_t v = extend(access_rd(a, size), size, sign);
        if (to32) v = (uint32_t)v;
        set_xreg(ss, rt, v, 0);
    }
    if (wb) set_xreg(ss, rn, base + post, 1);
    return 1;
}

static void handler(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = uc_;
    uint64_t host = (uint64_t)(uintptr_t)si->si_addr, mem = (uint64_t)(uintptr_t)g_mem;
    if (host >= mem && host < mem + (1ull << 32) && find((uint32_t)(host - mem)) >= 0) {
        _STRUCT_ARM_THREAD_STATE64 *ss = &uc->uc_mcontext->__ss;
        uint32_t ins; memcpy(&ins, (void *)(uintptr_t)ss->__pc, 4);
        if (emulate(ss, ins)) { ss->__pc += 4; return; }
        fprintf(stderr, "mmio: cannot emulate the instruction %08X at %p (guest address 0x%08X)\n", ins,
                (void *)(uintptr_t)ss->__pc, (uint32_t)(host - mem));
        abort();
    }
    if (phys_track_fault((uintptr_t)host)) return;                /* a write-protected page of physical memory */
    struct sigaction *p = sig == SIGBUS ? &prev_bus : &prev_segv;
    sigaction(sig, p, NULL);                                      /* not ours: fault again without the handler */
}

void mmio_map(uint32_t lo, uint32_t hi, MmioRead rd, MmioWrite wr) {
    if (nranges == MAX_RANGES) { fprintf(stderr, "mmio: too many ranges\n"); exit(1); }
    ranges[nranges].lo = lo; ranges[nranges].hi = hi; ranges[nranges].rd = rd; ranges[nranges].wr = wr;
    nranges++;
    if (mprotect(g_mem + lo, hi - lo, PROT_NONE)) { perror("mmio: mprotect"); exit(1); }
    if (nranges == 1) {
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = handler; sa.sa_flags = SA_SIGINFO | SA_NODEFER;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, &prev_segv);
        sigaction(SIGBUS, &sa, &prev_bus);
    }
}
