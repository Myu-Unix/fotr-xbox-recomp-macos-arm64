/* x86 semantics for code lifted by tools/lift.py.
 *
 * Guest state is a Cpu struct; guest memory is one flat 4 GiB region on the host (g_mem), so a guest
 * address is a uint32_t offset into it. Flags live in a Flags struct local to each lifted function:
 * clang drops the flag computations nobody reads. Helpers return the result and set the flags the
 * Intel SDM defines for the operation; flags the SDM leaves undefined are set to a fixed value.
 * AF and the BCD instructions are not modelled.
 */
#ifndef FOTR_X86_H
#define FOTR_X86_H

#include <stdint.h>
#include <string.h>

typedef struct Flags { uint8_t cf, zf, sf, of, pb; } Flags;   /* pb: low result byte, for PF */

/* An SSE register: four single-precision lanes (runtime/simd.h) */
typedef union Xmm { float f[4]; uint32_t u[4]; uint64_t q[2]; } Xmm;

typedef struct Cpu {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    uint32_t fs_base;               /* guest address of the thread's fs segment (TIB) */
    /* x87 (runtime/x87.h): the register stack as doubles, ST(i) = st[(ftop + i) & 7] */
    double st[8];
    uint32_t ftop;
    uint16_t fsw;                   /* status word without TOP (bits 11-13): C0-C3 and exception bits */
    uint16_t fcw;                   /* control word: RC (bits 10-11) is honoured by fist/frndint */
    /* Flags handed across a call or return, for the hand-written assembly that passes them (CRT math):
     * lifted code stores its local flags here only around calls to such functions. */
    Flags fl;
    /* SSE and MMX (runtime/simd.h). The MMX registers are kept apart from the x87 stack. */
    Xmm xmm[8];
    uint64_t mm[8];
} Cpu;

extern uint8_t *g_mem;

/* Called by lifted code on a fault or on an instruction the lifter does not translate. */
void x86_fault(Cpu *c, uint32_t va, const char *what) __attribute__((noreturn));
/* Indirect call, or a call to a function outside this translation unit: runtime/guest.c looks the target up in
 * g_lifted and faults if it is not there. */
void guest_call(Cpu *c, uint32_t target);

/* setjmp/longjmp (tools/lift.py: each call to the CRT's _setjmp3). The guest's longjmp ends by jumping to the
 * instruction after the setjmp call, which lifted code cannot enter. So at the call site the lifted function also
 * takes a host setjmp, recorded by the guest stack pointer and return address (guest_setjmp_record); guest_call,
 * asked to go to an address that is not a function, finds the record whose frame this is and longjmps there. The
 * guest longjmp has restored the registers and unwound SEH (lifted) by then; the call is skipped and the lifted
 * function goes on after it. */
#include <setjmp.h>
jmp_buf *guest_setjmp_record(uint32_t esp, uint32_t ret);

/* Back edges of loops that read guest memory (tools/lift.py, loop_kind): the memory is read again on the next
 * pass, since a device or another host thread may have written it. A polling loop (no store) also offers the guest
 * lock every 1024 passes (taken only if a device thread waits for it) and gives it up every 65536 passes, so a thread
 * spinning on a flag another thread sets cannot starve it (runtime/kernel.c, guest_spin_yield). */
extern __thread uint32_t guest_spins;
void guest_spin_yield(void);
#define GUEST_BARRIER() __asm__ volatile("" ::: "memory")
#define GUEST_SPIN() do { __asm__ volatile("" ::: "memory"); \
                          if (__builtin_expect((++guest_spins & 0x3FFu) == 0, 0)) guest_spin_yield(); } while (0)

/* Lifted functions are weak definitions: the runtime replaces one (a library function such as a D3D call) by
 * defining a function of the same name, f_XXXXXXXX. Weak definitions are not inlined. */
#define LIFTED __attribute__((weak))
/* rdtsc: a 733 MHz time-stamp counter from the host clock (runtime/guest.c) */
uint64_t guest_rdtsc(void);
/* Print the chain of lifted functions on the host stack (fault reports) */
void guest_backtrace(void);
/* in/out: I/O ports, answered by the runtime (runtime/guest.c: reads give 0, writes are ignored unless traced) */
uint32_t guest_port_in(Cpu *c, uint16_t port, int size);
void guest_port_out(Cpu *c, uint16_t port, int size, uint32_t v);

/* Every lifted function by guest address, sorted: written by tools/lift.py at the end of its output. */
typedef void (*GuestFn)(Cpu *c);
typedef struct { uint32_t va; GuestFn fn; } GuestFnEntry;
extern const GuestFnEntry g_lifted[];
extern const uint32_t g_lifted_count;
GuestFn guest_lookup(uint32_t va);
/* A host function as a guest code address (0xFF100000 + 16 n), for indirect calls from guest code: vtables of the
 * objects the runtime creates. The function pops its own arguments like the guest function it stands for. */
#define HOSTFN_BASE 0xFF100000u
uint32_t guest_host_fn(GuestFn fn);

/* ---- memory ---- */
static inline uint8_t  R8 (uint32_t a) { return g_mem[a]; }
static inline uint16_t R16(uint32_t a) { uint16_t v; memcpy(&v, g_mem + a, 2); return v; }
static inline uint32_t R32(uint32_t a) { uint32_t v; memcpy(&v, g_mem + a, 4); return v; }
static inline uint64_t R64(uint32_t a) { uint64_t v; memcpy(&v, g_mem + a, 8); return v; }
static inline void W8 (uint32_t a, uint8_t  v) { g_mem[a] = v; }
static inline void W16(uint32_t a, uint16_t v) { memcpy(g_mem + a, &v, 2); }
static inline void W32(uint32_t a, uint32_t v) { memcpy(g_mem + a, &v, 4); }
static inline void W64(uint32_t a, uint64_t v) { memcpy(g_mem + a, &v, 8); }

static inline void PUSH32(Cpu *c, uint32_t v) { c->esp -= 4; W32(c->esp, v); }
static inline uint32_t POP32(Cpu *c) { uint32_t v = R32(c->esp); c->esp += 4; return v; }

/* ---- sub-register writes ---- */
#define SET_LO8(r, v)  ((r) = ((r) & 0xFFFFFF00u) | (uint8_t)(v))
#define SET_HI8(r, v)  ((r) = ((r) & 0xFFFF00FFu) | ((uint32_t)(uint8_t)(v) << 8))
#define SET_LO16(r, v) ((r) = ((r) & 0xFFFF0000u) | (uint16_t)(v))

static inline int parity(uint8_t b) { return !__builtin_parity(b); }   /* PF: even number of set bits */

/* ---- ALU helpers, generated per operand size ---- */
#define X86_ALU(N, T, ST)                                                                         \
static inline void szp##N(Flags *f, T r) { f->zf = r == 0; f->sf = (r >> (N - 1)) & 1; f->pb = (uint8_t)r; } \
static inline T add##N(Flags *f, T a, T b) {                                                      \
    T r = (T)(a + b); f->cf = r < a; f->of = (((a ^ r) & (b ^ r)) >> (N - 1)) & 1; szp##N(f, r); return r; } \
static inline T adc##N(Flags *f, T a, T b) {                                                      \
    unsigned cin = f->cf; T r = (T)(a + b + cin);                                                 \
    f->cf = cin ? r <= a : r < a; f->of = (((a ^ r) & (b ^ r)) >> (N - 1)) & 1; szp##N(f, r); return r; } \
static inline T sub##N(Flags *f, T a, T b) {                                                      \
    T r = (T)(a - b); f->cf = a < b; f->of = (((a ^ b) & (a ^ r)) >> (N - 1)) & 1; szp##N(f, r); return r; } \
static inline T sbb##N(Flags *f, T a, T b) {                                                      \
    unsigned cin = f->cf; T r = (T)(a - b - cin);                                                 \
    f->cf = cin ? a <= b : a < b; f->of = (((a ^ b) & (a ^ r)) >> (N - 1)) & 1; szp##N(f, r); return r; } \
static inline T logic##N(Flags *f, T r) { f->cf = 0; f->of = 0; szp##N(f, r); return r; }         \
static inline T inc##N(Flags *f, T a) { T r = (T)(a + 1); f->of = r == (T)1 << (N - 1); szp##N(f, r); return r; } \
static inline T dec##N(Flags *f, T a) { T r = (T)(a - 1); f->of = a == (T)1 << (N - 1); szp##N(f, r); return r; } \
static inline T neg##N(Flags *f, T a) { T r = (T)(0 - a); f->cf = a != 0; f->of = a == (T)1 << (N - 1); szp##N(f, r); return r; } \
static inline T shl##N(Flags *f, T a, uint8_t n) {                                                \
    n &= 31; if (!n) return a;                                                                    \
    T r = n < N ? (T)(a << n) : 0; f->cf = n <= N ? (a >> (N - n)) & 1 : 0;                       \
    f->of = ((r >> (N - 1)) & 1) ^ f->cf; szp##N(f, r); return r; }                              \
static inline T shr##N(Flags *f, T a, uint8_t n) {                                                \
    n &= 31; if (!n) return a;                                                                    \
    T r = n < N ? (T)(a >> n) : 0; f->cf = n <= N ? (a >> (n - 1)) & 1 : 0;                      \
    f->of = (a >> (N - 1)) & 1; szp##N(f, r); return r; }                                         \
static inline T sar##N(Flags *f, T a, uint8_t n) {                                                \
    n &= 31; if (!n) return a;                                                                    \
    ST s = (ST)a; uint8_t k = n < N ? n : N - 1;                                                  \
    T r = (T)(s >> k); f->cf = n < N ? (s >> (n - 1)) & 1 : (s < 0);                              \
    f->of = 0; szp##N(f, r); return r; }                                                          \
static inline T rol##N(Flags *f, T a, uint8_t n) {                                                \
    n &= 31; if (!n) return a; uint8_t k = n % N;                                                 \
    T r = k ? (T)((a << k) | (a >> (N - k))) : a;                                                 \
    f->cf = r & 1; f->of = ((r >> (N - 1)) & 1) ^ f->cf; return r; }                              \
static inline T ror##N(Flags *f, T a, uint8_t n) {                                                \
    n &= 31; if (!n) return a; uint8_t k = n % N;                                                 \
    T r = k ? (T)((a >> k) | (a << (N - k))) : a;                                                 \
    f->cf = (r >> (N - 1)) & 1; f->of = f->cf ^ ((r >> (N - 2)) & 1); return r; }                 \
static inline T rcl##N(Flags *f, T a, uint8_t n) {                                                \
    n = (n & 31) % (N + 1); T r = a;                                                              \
    for (; n; n--) { uint8_t out = (r >> (N - 1)) & 1; r = (T)((r << 1) | f->cf); f->cf = out; } \
    f->of = ((r >> (N - 1)) & 1) ^ f->cf; return r; }                                             \
static inline T rcr##N(Flags *f, T a, uint8_t n) {                                                \
    n = (n & 31) % (N + 1); T r = a;                                                              \
    if (n) f->of = ((a >> (N - 1)) & 1) ^ f->cf;                                                  \
    for (; n; n--) { uint8_t out = r & 1; r = (T)((r >> 1) | ((T)f->cf << (N - 1))); f->cf = out; } \
    return r; }

X86_ALU(8, uint8_t, int8_t)
X86_ALU(16, uint16_t, int16_t)
X86_ALU(32, uint32_t, int32_t)

/* shld/shrd, 32-bit only (count masked to 5 bits; counts >= 32 are impossible) */
static inline uint32_t shld32(Flags *f, uint32_t a, uint32_t b, uint8_t n) {
    n &= 31; if (!n) return a;
    uint32_t r = (a << n) | (b >> (32 - n)); f->cf = (a >> (32 - n)) & 1;
    f->of = ((r ^ a) >> 31) & 1; szp32(f, r); return r; }
static inline uint32_t shrd32(Flags *f, uint32_t a, uint32_t b, uint8_t n) {
    n &= 31; if (!n) return a;
    uint32_t r = (a >> n) | (b << (32 - n)); f->cf = (a >> (n - 1)) & 1;
    f->of = ((r ^ a) >> 31) & 1; szp32(f, r); return r; }

/* ---- multiply / divide ---- */
static inline void mul32(Cpu *c, Flags *f, uint32_t b) {
    uint64_t p = (uint64_t)c->eax * b; c->eax = (uint32_t)p; c->edx = (uint32_t)(p >> 32);
    f->cf = f->of = c->edx != 0; }
static inline void imul1_32(Cpu *c, Flags *f, uint32_t b) {
    int64_t p = (int64_t)(int32_t)c->eax * (int32_t)b; c->eax = (uint32_t)p; c->edx = (uint32_t)((uint64_t)p >> 32);
    f->cf = f->of = p != (int32_t)p; }
static inline void mul8(Cpu *c, Flags *f, uint8_t b) {
    uint16_t p = (uint16_t)((uint8_t)c->eax * b); SET_LO16(c->eax, p); f->cf = f->of = (p >> 8) != 0; }
static inline void mul16(Cpu *c, Flags *f, uint16_t b) {
    uint32_t p = (uint32_t)(uint16_t)c->eax * b; SET_LO16(c->eax, p); SET_LO16(c->edx, p >> 16);
    f->cf = f->of = (p >> 16) != 0; }
static inline uint32_t imul32(Flags *f, uint32_t a, uint32_t b) {
    int64_t p = (int64_t)(int32_t)a * (int32_t)b; f->cf = f->of = p != (int32_t)p; return (uint32_t)p; }
static inline uint16_t imul16(Flags *f, uint16_t a, uint16_t b) {
    int32_t p = (int32_t)(int16_t)a * (int16_t)b; f->cf = f->of = p != (int16_t)p; return (uint16_t)p; }

static inline void div32(Cpu *c, uint32_t va, uint32_t b) {
    uint64_t n = ((uint64_t)c->edx << 32) | c->eax;
    if (!b || n / b > 0xFFFFFFFFu) x86_fault(c, va, "#DE divide error");
    c->eax = (uint32_t)(n / b); c->edx = (uint32_t)(n % b); }
static inline void idiv32(Cpu *c, uint32_t va, uint32_t b) {
    int64_t n = (int64_t)(((uint64_t)c->edx << 32) | c->eax), d = (int32_t)b;
    if (!d || (n == INT64_MIN && d == -1)) x86_fault(c, va, "#DE divide error");
    int64_t q = n / d; if (q != (int32_t)q) x86_fault(c, va, "#DE divide error");
    c->eax = (uint32_t)q; c->edx = (uint32_t)(n % d); }
static inline void div8(Cpu *c, uint32_t va, uint8_t b) {
    uint16_t n = (uint16_t)c->eax;
    if (!b || n / b > 0xFF) x86_fault(c, va, "#DE divide error");
    SET_LO8(c->eax, n / b); SET_HI8(c->eax, n % b); }
static inline void div16(Cpu *c, uint32_t va, uint16_t b) {
    uint32_t n = ((uint32_t)(uint16_t)c->edx << 16) | (uint16_t)c->eax;
    if (!b || n / b > 0xFFFF) x86_fault(c, va, "#DE divide error");
    SET_LO16(c->eax, n / b); SET_LO16(c->edx, n % b); }

#include "x87.h"
#include "simd.h"

#endif
