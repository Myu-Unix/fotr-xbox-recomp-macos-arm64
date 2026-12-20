/* x87 FPU semantics for code lifted by tools/lift.py. Included by x86.h.
 *
 * The register stack is 8 host doubles with a top index (Cpu.st, Cpu.ftop). That matches the x87 under the
 * 53-bit precision control the C runtime sets (_setdefaultprecision), except:
 *  - the exponent range is a double's, not the 15-bit x87 one (intermediate overflow/underflow differ);
 *  - precision control is ignored: fldcw to 24-bit precision still computes in double;
 *  - rounding control is honoured only by fist/fistp/frndint; arithmetic always rounds to nearest;
 *  - exception flags are not raised (status word bits 0-7 stay as fldenv/frstor left them), the tag word is not
 *    tracked, and stack overflow/underflow are not detected;
 *  - transcendental instructions use host libm, rounded to double (x87 rounds an 80-bit result to 53 bits once).
 * 80-bit memory operands (fld/fstp tbyte) are converted to and from double.
 */
#ifndef FOTR_X87_H
#define FOTR_X87_H

#include <math.h>

#define ST(i) (c->st[(c->ftop + (i)) & 7])

static inline void FPUSH(Cpu *c, double v) { c->ftop = (c->ftop - 1) & 7; c->st[c->ftop] = v; }
static inline void FPOP(Cpu *c) { c->ftop = (c->ftop + 1) & 7; }
static inline void FXCH(Cpu *c, int i) { double t = ST(0); ST(0) = ST(i); ST(i) = t; }

/* status word as fnstsw reads it */
static inline uint16_t FSW(Cpu *c) { return (uint16_t)((c->fsw & ~0x3800u) | ((c->ftop & 7) << 11)); }

enum { X87_C0 = 0x0100, X87_C1 = 0x0200, X87_C2 = 0x0400, X87_C3 = 0x4000, X87_CC = 0x4700 };

static inline void x87_cc(Cpu *c, uint16_t cc) { c->fsw = (uint16_t)((c->fsw & ~X87_CC) | cc); }

/* fcom/fucom/ftst: C3 C2 C0 = 000 (a > b), 001 (a < b), 100 (equal), 111 (unordered) */
static inline void fcom(Cpu *c, double a, double b) {
    x87_cc(c, a > b ? 0 : a < b ? X87_C0 : a == b ? X87_C3 : X87_C3 | X87_C2 | X87_C0); }
/* fcomi/fucomi: the same result in ZF PF CF; OF and SF cleared */
static inline void fcomi(Flags *f, double a, double b) {
    int un = !(a == a && b == b);
    f->zf = un || a == b; f->cf = un || a < b; f->pb = un ? 0 : 1; f->of = f->sf = 0; }

/* fxam: C3 C2 C0 class, C1 sign. Empty registers are not tracked, so "empty" is never reported. */
static inline void fxam(Cpu *c, double v) {
    uint16_t cc = signbit(v) ? X87_C1 : 0;
    switch (fpclassify(v)) {
    case FP_NAN: cc |= X87_C0; break;
    case FP_INFINITE: cc |= X87_C2 | X87_C0; break;
    case FP_ZERO: cc |= X87_C3; break;
    case FP_SUBNORMAL: cc |= X87_C3 | X87_C2; break;
    default: cc |= X87_C2; }
    x87_cc(c, cc); }

/* rounding by the control word's RC field (fist, frndint); the host is in round-to-nearest mode */
static inline double x87_round(Cpu *c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 0: return rint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v); } }
/* out of range or NaN stores the "integer indefinite" value */
static inline uint16_t fist16(Cpu *c, double v) {
    double r = x87_round(c, v); return r >= -32768.0 && r < 32768.0 ? (uint16_t)(int16_t)r : 0x8000u; }
static inline uint32_t fist32(Cpu *c, double v) {
    double r = x87_round(c, v); return r >= -2147483648.0 && r < 2147483648.0 ? (uint32_t)(int32_t)r : 0x80000000u; }
static inline uint64_t fist64(Cpu *c, double v) {
    double r = x87_round(c, v);
    return r >= -9223372036854775808.0 && r < 9223372036854775808.0 ? (uint64_t)(int64_t)r : 0x8000000000000000ull; }

/* ---- memory operands ---- */
static inline double RF32(uint32_t a) { float v; memcpy(&v, g_mem + a, 4); return v; }
static inline double RF64(uint32_t a) { double v; memcpy(&v, g_mem + a, 8); return v; }
static inline void WF32(uint32_t a, double v) { float t = (float)v; memcpy(g_mem + a, &t, 4); }
static inline void WF64(uint32_t a, double v) { memcpy(g_mem + a, &v, 8); }

/* 80-bit extended: 64-bit significand with explicit integer bit, 15-bit exponent (bias 16383), sign */
static inline double RF80(uint32_t a) {
    uint64_t m = R64(a); uint16_t se = R16(a + 8);
    int e = se & 0x7FFF; double s = (se & 0x8000) ? -1.0 : 1.0;
    if (e == 0x7FFF) {
        if ((m << 1) == 0) return s * INFINITY;
        uint64_t b; double d = s * NAN; memcpy(&b, &d, 8);              /* keep the payload's top bits */
        b = (b & 0x8000000000000000ull) | 0x7FF0000000000000ull | ((m >> 11) & 0xFFFFFFFFFFFFFull);
        if (!(b & 0xFFFFFFFFFFFFFull)) b |= 1;
        memcpy(&d, &b, 8); return d; }
    if (m == 0) return s * 0.0;
    return s * ldexp((double)m, (e ? e : 1) - 16383 - 63); }            /* (double)m rounds to nearest */
static inline void WF80(uint32_t a, double v) {
    uint16_t se = signbit(v) ? 0x8000 : 0; uint64_t m;
    if (isnan(v)) { uint64_t b; memcpy(&b, &v, 8); se |= 0x7FFF; m = 0x8000000000000000ull | (b << 11); }
    else if (isinf(v)) { se |= 0x7FFF; m = 0x8000000000000000ull; }
    else if (v == 0) m = 0;
    else { int e; double fr = frexp(fabs(v), &e);                       /* fabs(v) = fr * 2^e, fr in [0.5, 1) */
        m = (uint64_t)ldexp(fr, 64); se |= (uint16_t)(e - 1 + 16383); }  /* doubles are normal as 80-bit */
    W64(a, m); W16(a + 8, se); }

/* fnstenv/fldenv (28 bytes) and fnsave/frstor (108 bytes), 32-bit protected-mode layout. The tag word is
 * written as "all valid"; instruction and operand pointers as 0. */
static inline void fnstenv(Cpu *c, uint32_t a) {
    W32(a, 0xFFFF0000u | c->fcw); W32(a + 4, 0xFFFF0000u | FSW(c)); W32(a + 8, 0xFFFF0000u);
    for (int i = 12; i < 28; i += 4) W32(a + i, 0); }
static inline void fldenv(Cpu *c, uint32_t a) {
    c->fcw = R16(a); uint16_t sw = R16(a + 4); c->fsw = sw & ~0x3800u; c->ftop = (sw >> 11) & 7; }
static inline void fninit(Cpu *c) { c->fcw = 0x037F; c->fsw = 0; c->ftop = 0; }
static inline void fnsave(Cpu *c, uint32_t a) {
    fnstenv(c, a); for (int i = 0; i < 8; i++) WF80(a + 28 + 10 * i, ST(i)); fninit(c); }
static inline void frstor(Cpu *c, uint32_t a) {
    fldenv(c, a); for (int i = 0; i < 8; i++) ST(i) = RF80(a + 28 + 10 * i); }

/* ---- transcendental and other one-operand instructions ---- */
static inline void fsin_(Cpu *c) {      /* |x| >= 2^63: C2 set, operand unchanged */
    if (fabs(ST(0)) >= 9223372036854775808.0) { c->fsw |= X87_C2; return; }
    ST(0) = sin(ST(0)); c->fsw &= ~X87_C2; }
static inline void fcos_(Cpu *c) {
    if (fabs(ST(0)) >= 9223372036854775808.0) { c->fsw |= X87_C2; return; }
    ST(0) = cos(ST(0)); c->fsw &= ~X87_C2; }
static inline void fsincos_(Cpu *c) {
    if (fabs(ST(0)) >= 9223372036854775808.0) { c->fsw |= X87_C2; return; }
    double x = ST(0); ST(0) = sin(x); FPUSH(c, cos(x)); c->fsw &= ~X87_C2; }
static inline void fptan_(Cpu *c) {
    if (fabs(ST(0)) >= 9223372036854775808.0) { c->fsw |= X87_C2; return; }
    ST(0) = tan(ST(0)); FPUSH(c, 1.0); c->fsw &= ~X87_C2; }
static inline void fpatan_(Cpu *c) { ST(1) = atan2(ST(1), ST(0)); FPOP(c); }
static inline void fyl2x_(Cpu *c) { ST(1) = ST(1) * log2(ST(0)); FPOP(c); }
static inline void fyl2xp1_(Cpu *c) { ST(1) = ST(1) * (log1p(ST(0)) / M_LN2); FPOP(c); }
static inline void f2xm1_(Cpu *c) { ST(0) = expm1(ST(0) * M_LN2); }
static inline void fscale_(Cpu *c) {
    double n = trunc(ST(1));
    ST(0) = ldexp(ST(0), n > 1e6 ? 1000000 : n < -1e6 ? -1000000 : (int)n); }
static inline void frndint_(Cpu *c) { ST(0) = x87_round(c, ST(0)); }
static inline void fxtract_(Cpu *c) {
    double v = ST(0);
    if (v == 0 || isinf(v) || isnan(v)) { ST(0) = v == 0 ? -INFINITY : isinf(v) ? INFINITY : v; FPUSH(c, v); return; }
    int e; double fr = frexp(v, &e); ST(0) = e - 1; FPUSH(c, fr * 2); }
/* fprem (truncating quotient) and fprem1 (round-to-nearest quotient). The remainder of two doubles is exact,
 * so the reduction is always complete (C2 = 0). The quotient's low bits Q2 Q1 Q0 go to C0 C3 C1. */
static inline void x87_quot(Cpu *c, unsigned q) {
    x87_cc(c, ((q & 4) ? X87_C0 : 0) | ((q & 2) ? X87_C3 : 0) | ((q & 1) ? X87_C1 : 0)); }
static inline void fprem_(Cpu *c) {
    double x = ST(0), y = ST(1), r = fmod(x, y);
    double q = (x - r) / y; ST(0) = r;
    x87_quot(c, isfinite(q) ? (unsigned)(uint64_t)fmod(fabs(q), 8.0) : 0); }
static inline void fprem1_(Cpu *c) {
    int q; ST(0) = remquo(ST(0), ST(1), &q); x87_quot(c, (unsigned)(q < 0 ? -q : q)); }

#endif
