/* SSE and MMX semantics for code lifted by tools/lift.py. Included by x86.h.
 *
 * The Xbox CPU is a Pentium III: SSE (packed and scalar single precision) and MMX, no SSE2. XMM registers are
 * Cpu.xmm (union Xmm), MMX registers Cpu.mm (uint64_t). Lanes are host array elements: x86 and arm64 are both
 * little-endian, so lane i of a register is element i of the union, as in memory.
 *
 * What is not modelled:
 *  - MXCSR: the program never executes ldmxcsr/stmxcsr (lift.py --census), so it runs with the reset value
 *    0x1F80: round to nearest, exceptions masked, no flush-to-zero. Conversions use round to nearest (cvt*) or
 *    truncation (cvtt*); arithmetic uses the host's IEEE single precision, which also rounds to nearest. No
 *    exception flags.
 *  - MMX/x87 aliasing: on the CPU the MMX registers are the x87 mantissas and MMX instructions reset TOP. Here they
 *    are separate registers and emms does nothing. Code that passes data between MMX and x87 through the shared
 *    registers would differ (none is known).
 *  - rsqrtss returns the exact 1/sqrt, not the ~12-bit hardware approximation.
 *  - Alignment faults of movaps/movntps on unaligned addresses, and the non-temporal hint of movnt*.
 * Bitwise moves go through the integer view of a lane so that NaN payloads are copied unchanged.
 */
#ifndef FOTR_SIMD_H
#define FOTR_SIMD_H

#include <math.h>

/* ---- memory ---- */
static inline Xmm RX(uint32_t a) { Xmm v; memcpy(&v, g_mem + a, 16); return v; }
static inline void WX(uint32_t a, Xmm v) { memcpy(g_mem + a, &v, 16); }
static inline float RFS(uint32_t a) { float v; memcpy(&v, g_mem + a, 4); return v; }

/* ---- SSE packed single ---- */
#define PS_LANES(name, expr) \
static inline Xmm name(Xmm a, Xmm b) { Xmm r; for (int i = 0; i < 4; i++) r.f[i] = (expr); return r; }
PS_LANES(ps_add, a.f[i] + b.f[i])
PS_LANES(ps_sub, a.f[i] - b.f[i])
PS_LANES(ps_mul, a.f[i] * b.f[i])
/* minps/maxps return the second operand when either is NaN or both are zero (SDM) */
PS_LANES(ps_min, a.f[i] < b.f[i] ? a.f[i] : b.f[i])
PS_LANES(ps_max, a.f[i] > b.f[i] ? a.f[i] : b.f[i])
static inline Xmm ps_xor(Xmm a, Xmm b) { Xmm r; for (int i = 0; i < 4; i++) r.u[i] = a.u[i] ^ b.u[i]; return r; }

/* shufps: lanes 0-1 from the destination, 2-3 from the source, each picked by two bits of imm */
static inline Xmm ps_shuf(Xmm a, Xmm b, uint8_t imm) {
    Xmm r = {.u = {a.u[imm & 3], a.u[(imm >> 2) & 3], b.u[(imm >> 4) & 3], b.u[(imm >> 6) & 3]}}; return r; }
static inline Xmm ps_unpcklo(Xmm a, Xmm b) { Xmm r = {.u = {a.u[0], b.u[0], a.u[1], b.u[1]}}; return r; }
static inline Xmm ps_unpckhi(Xmm a, Xmm b) { Xmm r = {.u = {a.u[2], b.u[2], a.u[3], b.u[3]}}; return r; }

/* float -> int32 as cvtss2si/cvttss2si/cvtps2pi: NaN and out-of-range give the integer indefinite 0x80000000 */
static inline uint32_t sse_f2i(float v, int truncate) {
    float r = truncate ? truncf(v) : rintf(v);       /* rintf: the host's default rounding, to nearest even */
    if (!(r >= -2147483648.0f && r < 2147483648.0f)) return 0x80000000u;
    return (uint32_t)(int32_t)r;
}
static inline uint64_t cvtps2pi(uint64_t q, int truncate) {
    float f[2]; memcpy(f, &q, 8);
    return sse_f2i(f[0], truncate) | (uint64_t)sse_f2i(f[1], truncate) << 32; }
static inline Xmm cvtpi2ps(Xmm a, uint64_t q) {
    a.f[0] = (float)(int32_t)(uint32_t)q; a.f[1] = (float)(int32_t)(uint32_t)(q >> 32); return a; }

/* ---- MMX ---- */
typedef union { uint64_t q; uint64_t qq[1]; uint32_t d[2]; int32_t sd[2]; uint16_t w[4]; int16_t sw[4]; uint8_t b[8]; int8_t sb[8]; } Mm;

#define MM_LANES(name, field, n, expr) \
static inline uint64_t name(uint64_t a_, uint64_t b_) { \
    Mm a = {a_}, b = {b_}, r; for (int i = 0; i < n; i++) r.field[i] = (expr); return r.q; }
MM_LANES(paddb, b, 8, (uint8_t)(a.b[i] + b.b[i]))
MM_LANES(paddw, w, 4, (uint16_t)(a.w[i] + b.w[i]))
MM_LANES(paddd, d, 2, a.d[i] + b.d[i])
MM_LANES(psubb, b, 8, (uint8_t)(a.b[i] - b.b[i]))
MM_LANES(psubw, w, 4, (uint16_t)(a.w[i] - b.w[i]))
MM_LANES(psubd, d, 2, a.d[i] - b.d[i])
MM_LANES(pmullw, w, 4, (uint16_t)((int32_t)a.sw[i] * b.sw[i]))
MM_LANES(pmaddwd, d, 2, (uint32_t)((int64_t)a.sw[2 * i] * b.sw[2 * i] + (int64_t)a.sw[2 * i + 1] * b.sw[2 * i + 1]))
MM_LANES(pavgb, b, 8, (uint8_t)((a.b[i] + b.b[i] + 1) >> 1))
MM_LANES(pcmpeqb, b, 8, a.b[i] == b.b[i] ? 0xFF : 0)
MM_LANES(pcmpeqw, w, 4, a.w[i] == b.w[i] ? 0xFFFF : 0)
MM_LANES(pcmpgtb, b, 8, a.sb[i] > b.sb[i] ? 0xFF : 0)
MM_LANES(pcmpgtw, w, 4, a.sw[i] > b.sw[i] ? 0xFFFF : 0)
MM_LANES(pcmpgtd, d, 2, a.sd[i] > b.sd[i] ? 0xFFFFFFFFu : 0)
/* unpack: interleave the low (or high) halves, destination lanes first */
MM_LANES(punpcklbw, b, 8, (i & 1 ? b : a).b[i >> 1])
MM_LANES(punpckhbw, b, 8, (i & 1 ? b : a).b[4 + (i >> 1)])
MM_LANES(punpcklwd, w, 4, (i & 1 ? b : a).w[i >> 1])
MM_LANES(punpckhwd, w, 4, (i & 1 ? b : a).w[2 + (i >> 1)])
MM_LANES(punpckldq, d, 2, (i & 1 ? b : a).d[0])
MM_LANES(punpckhdq, d, 2, (i & 1 ? b : a).d[1])

static inline uint8_t sat_u8(int16_t v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static inline int16_t sat_s16(int32_t v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : (int16_t)v; }
/* pack: destination lanes give the low half of the result, source lanes the high half */
MM_LANES(packuswb, b, 8, sat_u8((i < 4 ? a : b).sw[i & 3]))
MM_LANES(packssdw, sw, 4, sat_s16((i < 2 ? a : b).sd[i & 1]))

static inline uint64_t pand(uint64_t a, uint64_t b) { return a & b; }
static inline uint64_t pandn(uint64_t a, uint64_t b) { return ~a & b; }
static inline uint64_t por(uint64_t a, uint64_t b) { return a | b; }
static inline uint64_t pxor(uint64_t a, uint64_t b) { return a ^ b; }

/* shifts: the count is the whole 64-bit source; counts past the lane width give 0 (logical) or the sign (arithmetic) */
#define MM_SHIFT(name, field, n, bits, expr_in, expr_out) \
static inline uint64_t name(uint64_t a_, uint64_t k) { \
    Mm a = {a_}, r; for (int i = 0; i < n; i++) r.field[i] = k < bits ? (expr_in) : (expr_out); return r.q; }
MM_SHIFT(psllw, w, 4, 16, (uint16_t)(a.w[i] << k), 0)
MM_SHIFT(pslld, d, 2, 32, a.d[i] << k, 0)
MM_SHIFT(psllq, qq, 1, 64, a.q << k, 0)
MM_SHIFT(psrlw, w, 4, 16, a.w[i] >> k, 0)
MM_SHIFT(psrld, d, 2, 32, a.d[i] >> k, 0)
MM_SHIFT(psrlq, qq, 1, 64, a.q >> k, 0)
MM_SHIFT(psraw, sw, 4, 16, a.sw[i] >> k, a.sw[i] >> 15)
MM_SHIFT(psrad, sd, 2, 32, a.sd[i] >> k, a.sd[i] >> 31)

static inline uint64_t pshufw(uint64_t b_, uint8_t imm) {
    Mm b = {b_}, r; for (int i = 0; i < 4; i++) r.w[i] = b.w[(imm >> (2 * i)) & 3]; return r.q; }

#endif
