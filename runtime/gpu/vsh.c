/* The port's own NV2A: vertex programs (Kelvin "transform programs") translated to GLSL.
 *
 * An instruction is 4 dwords (the first unused) and pairs a MAC operation (vector: MOV MUL ADD MAD DP3 DPH DP4 DST
 * MIN MAX SLT SGE ARL) with an ILU operation (scalar: MOV RCP RCC RSQ EXP LOG LIT) on three inputs A, B, C. Each
 * input is a temporary R0-R12 (R12 is oPos), an attribute v0-v15 or a constant c[0-191] (optionally + A0.x), with
 * a swizzle and a negation. MAC writes R[out_r] under its mask, ILU under its own (R1 when paired with a MAC
 * operation, whose R1 write is then dropped), and one of them (OUT_MUX) also writes an output register under
 * O_MASK. Both read their inputs before either writes. The instruction with FINAL set is the last.
 * Field layout and operation semantics: read from xemu (hw/xbox/nv2a/pgraph/glsl/vsh-prog.c, vsh_regs.h) and NVIDIA's
 * NV_vertex_program1_1; the code here is the port's own.
 *
 * The generated body runs inside a fixed main() (vk.c): v[16] inputs, R[13] temporaries (R[12] is oPos), O[16]
 * outputs (O[0] unused: oPos is R[12]), C(i) the 192 constants, int A0. */
#include "gpu.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

static uint32_t bits(const uint32_t *t, int dw, int lo, int n) { return t[dw] >> lo & ((1u << n) - 1); }

typedef struct { char *p; size_t left; int overflow; } Out;
static void emit(Out *o, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(o->p, o->left, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->left) { o->overflow = 1; o->left = 0; return; }
    o->p += n; o->left -= (size_t)n;
}

/* An input: mux (1 R, 2 V, 3 C), register, negation and swizzle fields at (dw, neg_bit) with the four 2-bit
 * swizzles below it */
static void input(Out *o, const uint32_t *t, int mux, int reg, int dw, int neg_lo) {
    static const char sw[] = "xyzw";
    int neg = (int)bits(t, dw, neg_lo, 1);
    char s[5] = { sw[bits(t, dw, neg_lo - 2, 2)], sw[bits(t, dw, neg_lo - 4, 2)], sw[bits(t, dw, neg_lo - 6, 2)],
                  sw[bits(t, dw, neg_lo - 8, 2)], 0 };
    emit(o, "%s", neg ? "-" : "");
    switch (mux) {
    case 1: if (reg <= 12) emit(o, "R[%d].%s", reg, s); else emit(o, "vec4(0.0).%s", s); break;
    case 2: emit(o, "v[%u].%s", bits(t, 1, 9, 4), s); break;
    case 3: {
        uint32_t ci = bits(t, 1, 13, 8);
        if (bits(t, 3, 1, 1)) emit(o, "C(clamp(A0 + %u, 0, 191)).%s", ci, s);
        else emit(o, "C(%u).%s", ci < 192 ? ci : 191, s);
        break;
    }
    default: emit(o, "vec4(0.0)"); break;
    }
}

static const char *mask_str(uint32_t m) {    /* bit 3 is x */
    static char s[5];
    int n = 0;
    if (m & 8) s[n++] = 'x';
    if (m & 4) s[n++] = 'y';
    if (m & 2) s[n++] = 'z';
    if (m & 1) s[n++] = 'w';
    s[n] = 0;
    return s;
}

/* The output register name for address a (0 oPos, 3 oD0, 4 oD1, 5 oFog, 6 oPts, 7 oB0, 8 oB1, 9-12 oT0-3) */
static void out_reg(Out *o, uint32_t a) {
    if (a == 0) emit(o, "R[12]"); else emit(o, "O[%u]", a & 15);
}

/* The program from instruction `start`: GLSL statements into glsl. Returns the number of instructions, 0 if no
 * FINAL instruction is found before the end of program memory or the text does not fit. */
int gpu_vsh_translate(const uint32_t (*prog)[4], int start, char *glsl, size_t cap) {
    static const char *mac_ops[] = {
        NULL, "a", "mul4(a, b)", "a + c", "mul4(a, b) + c", "vec4(dot(a.xyz, b.xyz))",
        "vec4(dot(vec4(a.xyz, 1.0), b))", "vec4(dot(a, b))", "vec4(1.0, a.y * b.y, a.z, b.w)", "min(a, b)",
        "max(a, b)", "vec4(lessThan(a, b))", "vec4(greaterThanEqual(a, b))", NULL /* ARL */, NULL, NULL };
    static const char *ilu_ops[] = { NULL, "c", "vec4(rcp1(c.x))", "vec4(rcc1(c.x))", "vec4(rsq1(c.x))",
                                     "exp1(c.x)", "log1(c.x)", "lit1(c)" };
    static const int mac_uses_b[] = { 0, 0, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0 };
    static const int mac_uses_c[] = { 0, 0, 0, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    Out o = { glsl, cap, 0 };
    if (cap) glsl[0] = 0;
    for (int n = start; n < GPU_VSH_SLOTS; n++) {
        const uint32_t *t = prog[n];
        uint32_t ilu = bits(t, 1, 25, 3), mac = bits(t, 1, 21, 4);
        int final = (int)bits(t, 3, 0, 1);
        if (mac || ilu) {
            emit(&o, "  { // %d: %08X %08X %08X\n", n, t[1], t[2], t[3]);
            int need_b = mac_uses_b[mac], need_c = mac_uses_c[mac] || ilu;
            emit(&o, "    vec4 a = "); input(&o, t, (int)bits(t, 2, 26, 2), (int)bits(t, 2, 28, 4), 1, 8);
            emit(&o, ";\n");
            if (need_b) { emit(&o, "    vec4 b = "); input(&o, t, (int)bits(t, 2, 11, 2), (int)bits(t, 2, 13, 4), 2, 25);
                          emit(&o, ";\n"); }
            if (need_c) {
                int creg = (int)(bits(t, 2, 0, 2) << 2 | bits(t, 3, 30, 2));
                emit(&o, "    vec4 c = "); input(&o, t, (int)bits(t, 3, 28, 2), creg, 2, 10); emit(&o, ";\n");
            }
            if (mac && mac != 13 && mac_ops[mac]) emit(&o, "    vec4 m = %s;\n", mac_ops[mac]);
            else if (mac == 13) emit(&o, "    vec4 m = a;\n");
            if (ilu) emit(&o, "    vec4 i = %s;\n", ilu_ops[ilu]);
            uint32_t out_r = bits(t, 3, 20, 4), mac_mask = bits(t, 3, 24, 4), ilu_mask = bits(t, 3, 16, 4);
            uint32_t o_mask = bits(t, 3, 12, 4), orb = bits(t, 3, 11, 1), addr = bits(t, 3, 3, 8);
            uint32_t omux = bits(t, 3, 2, 1);
            /* temporaries */
            if (mac == 13) emit(&o, "    A0 = int(floor(m.x + 0.001));\n");
            else if (mac && mac_mask && !(ilu && out_r == 1) && out_r <= 12)
                emit(&o, "    R[%u].%s = m.%s;\n", out_r, mask_str(mac_mask), mask_str(mac_mask));
            if (ilu && ilu_mask) {
                uint32_t r = mac ? 1 : out_r;
                if (r <= 12) emit(&o, "    R[%u].%s = i.%s;\n", r, mask_str(ilu_mask), mask_str(ilu_mask));
            }
            /* the output register */
            int from_ok = omux ? ilu != 0 : (mac != 0 && mac != 13);
            if (o_mask && from_ok) {
                if (orb == 1) {
                    emit(&o, "    "); out_reg(&o, addr & 15);
                    emit(&o, ".%s = %c.%s;\n", mask_str(o_mask), omux ? 'i' : 'm', mask_str(o_mask));
                } else {
                    emit(&o, "    // constant write c[%u] not supported\n", addr);
                }
            }
            emit(&o, "  }\n");
        }
        if (final) return o.overflow ? 0 : n - start + 1;
    }
    return 0;
}

/* Helpers the translated body uses (the NV2A's results for the special cases, as xemu documents them) */
const char gpu_vsh_helpers[] =
    "vec4 mul4(vec4 x, vec4 y) {            // 0 times anything (inf, NaN) is 0\n"
    "  vec4 r = x * y;\n"
    "  vec4 z = vec4(equal(x, vec4(0.0))) + vec4(equal(y, vec4(0.0)));\n"
    "  return mix(r, vec4(0.0), greaterThan(z, vec4(0.0)));\n"
    "}\n"
    "float rcp1(float x) { return 1.0 / x; }\n"
    "float rcc1(float x) {                  // clamped away from 0 and infinity: [2^-64, 2^64]\n"
    "  float r = 1.0 / x;\n"
    "  return r >= 0.0 ? clamp(r, 5.42101086e-20, 1.84467441e19) : clamp(r, -1.84467441e19, -5.42101086e-20);\n"
    "}\n"
    "float rsq1(float x) { return x == 0.0 ? uintBitsToFloat(0x7F800000u) : inversesqrt(abs(x)); }\n"
    "vec4 exp1(float x) { return vec4(exp2(floor(x)), x - floor(x), exp2(x), 1.0); }\n"
    "vec4 log1(float x) {\n"
    "  float a = abs(x);\n"
    "  if (a == 0.0) return vec4(-uintBitsToFloat(0x7F800000u), 1.0, -uintBitsToFloat(0x7F800000u), 1.0);\n"
    "  float e = floor(log2(a));\n"
    "  return vec4(e, a / exp2(e), log2(a), 1.0);\n"
    "}\n"
    "vec4 lit1(vec4 s) {\n"
    "  float p = clamp(s.w, -(128.0 - 1.0 / 256.0), 128.0 - 1.0 / 256.0);\n"
    "  float d = max(s.x, 0.0), sp = max(s.y, 0.0);\n"
    "  return vec4(1.0, d, d > 0.0 ? exp2(p * log2(sp)) : 0.0, 1.0);\n"
    "}\n";
