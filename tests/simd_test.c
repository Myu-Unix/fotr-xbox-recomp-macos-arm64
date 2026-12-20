/* Test of the SSE/MMX lifting (runtime/simd.h, tools/lift.py lift_simd).
 *
 * 1. Game functions in .text, lifted and run against reference C computing the same operations in the same order,
 *    so results must match bit for bit (single precision, no fused multiply-add):
 *      0x117A0   4x4 matrix product (stdcall a, out, b): movaps, shufps broadcast, mulps, addps, rep movsd
 *      0x11BE50  4x4 transpose (ecx = source, eax = destination): movaps, shufps
 *      0x11A60   3-vector lerp (ecx = out, edx = a, stack b, t; ret 8): movss, movhps, subps, mulps, addps
 *      0x1A510   2-vector length (eax = vector, result on the x87 stack): x87, then sqrtss through the stack
 * 2. The XGRPH library's XGSwizzleRect / XGUnswizzleRect (stdcall, 8 arguments) against the NV2A Morton order
 *    that tools/xpr_extract.py decodes the disc's textures with: movups/movaps/movntps, unpck*ps, mov*hps/lhps,
 *    shufps, MMX movq, punpck*, pshufw.
 * 3. The MMX and conversion helpers of runtime/simd.h on random operands, against a lane-by-shift reference written
 *    separately from the SDM's pseudocode (no unions).
 *
 * Build and run: make test (or tools/test_lift.sh).
 */
#include "x86.h"
#include "guest.h"
#include <stdio.h>
#include <stdlib.h>

void f_000117A0(Cpu *c); void f_0011BE50(Cpu *c); void f_00011A60(Cpu *c); void f_0001A510(Cpu *c);
void f_001A2738(Cpu *c); /* XGSwizzleRect */  void f_001A2E98(Cpu *c); /* XGUnswizzleRect */

enum { STACK_TOP = 0x00F00000, BUF = 0x10000000, BUF2 = 0x10100000, BUF3 = 0x10200000, ARGS = 0x10300000,
       RET_MAGIC = 0xDEAD0000 };

static int failures, checks, section_failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; if (section_failures++ < 3) { printf("  FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)
static void report(const char *name, int before_fail, int before_checks) {
    printf("%-15s %7d checks  %s\n", name, checks - before_checks, failures == before_fail ? "ok" : "FAILED");
}
#define SECTION(name) for (int _f = failures, _c = checks, _once = (section_failures = 0, 1); _once; _once = 0, report(name, _f, _c))

static uint64_t rng = 0x2545F4914F6CDD1Dull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static float rndf(void) { return (float)((int64_t)(rnd() % 2000001) - 1000000) / 10000.0f; }   /* [-100, 100] */
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* Calls fn with stack arguments (stdcall pops callee_pops bytes) and preset registers. Checks the ABI. */
static void call(Cpu *c, const char *name, void (*fn)(Cpu *), const uint32_t *args, int n, int callee_pops) {
    c->esp = STACK_TOP;
    for (int i = n - 1; i >= 0; i--) PUSH32(c, args[i]);
    PUSH32(c, RET_MAGIC);
    uint32_t esp0 = c->esp;
    c->ebx = 0x11111111; c->esi = 0x22222222; c->edi = 0x33333333; c->ebp = 0x44444444;
    fn(c);
    CHECK(c->esp == esp0 + 4 + callee_pops, "%s: esp 0x%X, expected 0x%X", name, c->esp, esp0 + 4 + callee_pops);
    CHECK(c->ebx == 0x11111111 && c->esi == 0x22222222 && c->edi == 0x33333333 && c->ebp == 0x44444444,
          "%s: callee-saved register clobbered", name);
}

static void wf(uint32_t a, float v) { memcpy(g_mem + a, &v, 4); }
static float rf(uint32_t a) { float v; memcpy(&v, g_mem + a, 4); return v; }

/* NV2A swizzle: x and y bits interleaved from bit 0 (x first) while both dimensions have bits left */
static uint32_t swizzle(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t off = 0, bit = 0;
    for (uint32_t m = 1; m < w || m < h; m <<= 1) {
        if (m < w) off |= (x & m) ? 1u << bit : 0, bit++;
        if (m < h) off |= (y & m) ? 1u << bit : 0, bit++;
    }
    return off;
}

/* ---- lane-by-shift references for the MMX helpers ---- */
static int64_t lane(uint64_t v, int i, int bits, int sgn) {
    uint64_t u = (v >> (i * bits)) & (bits == 64 ? ~0ull : (1ull << bits) - 1);
    return sgn && bits < 64 && (u >> (bits - 1)) ? (int64_t)u - (1ll << bits) : (int64_t)u;
}
static uint64_t put(uint64_t r, int i, int bits, int64_t v) {
    uint64_t m = bits == 64 ? ~0ull : (1ull << bits) - 1;
    return (r & ~(m << (i * bits))) | (((uint64_t)v & m) << (i * bits));
}
static int64_t clamp(int64_t v, int64_t lo, int64_t hi) { return v < lo ? lo : v > hi ? hi : v; }
static uint64_t rnd_mm(void) {   /* random, with lanes of extremes often enough to hit saturation and signs */
    uint64_t v = rnd();
    for (int i = 0; i < 4; i++) if (rnd() % 4 == 0) v = put(v, i, 16, rnd() % 2 ? 0x7FFF + rnd() % 3 : 0xFFFF - rnd() % 2);
    return v;
}

typedef uint64_t (*MmOp)(uint64_t, uint64_t);
static uint64_t ref_op(const char *n, uint64_t a, uint64_t b) {
    uint64_t r = 0;
    #define LANES(bits) for (int i = 0; i < 64 / bits; i++)
    if (!strcmp(n, "paddb")) { LANES(8) r = put(r, i, 8, lane(a, i, 8, 0) + lane(b, i, 8, 0)); }
    else if (!strcmp(n, "paddw")) { LANES(16) r = put(r, i, 16, lane(a, i, 16, 0) + lane(b, i, 16, 0)); }
    else if (!strcmp(n, "paddd")) { LANES(32) r = put(r, i, 32, lane(a, i, 32, 0) + lane(b, i, 32, 0)); }
    else if (!strcmp(n, "psubb")) { LANES(8) r = put(r, i, 8, lane(a, i, 8, 0) - lane(b, i, 8, 0)); }
    else if (!strcmp(n, "psubw")) { LANES(16) r = put(r, i, 16, lane(a, i, 16, 0) - lane(b, i, 16, 0)); }
    else if (!strcmp(n, "psubd")) { LANES(32) r = put(r, i, 32, lane(a, i, 32, 0) - lane(b, i, 32, 0)); }
    else if (!strcmp(n, "pmullw")) { LANES(16) r = put(r, i, 16, lane(a, i, 16, 1) * lane(b, i, 16, 1)); }
    else if (!strcmp(n, "pmaddwd")) { LANES(32) r = put(r, i, 32, lane(a, 2 * i, 16, 1) * lane(b, 2 * i, 16, 1)
                                                               + lane(a, 2 * i + 1, 16, 1) * lane(b, 2 * i + 1, 16, 1)); }
    else if (!strcmp(n, "pavgb")) { LANES(8) r = put(r, i, 8, (lane(a, i, 8, 0) + lane(b, i, 8, 0) + 1) >> 1); }
    else if (!strcmp(n, "pcmpeqb")) { LANES(8) r = put(r, i, 8, lane(a, i, 8, 0) == lane(b, i, 8, 0) ? -1 : 0); }
    else if (!strcmp(n, "pcmpeqw")) { LANES(16) r = put(r, i, 16, lane(a, i, 16, 0) == lane(b, i, 16, 0) ? -1 : 0); }
    else if (!strcmp(n, "pcmpgtb")) { LANES(8) r = put(r, i, 8, lane(a, i, 8, 1) > lane(b, i, 8, 1) ? -1 : 0); }
    else if (!strcmp(n, "pcmpgtw")) { LANES(16) r = put(r, i, 16, lane(a, i, 16, 1) > lane(b, i, 16, 1) ? -1 : 0); }
    else if (!strcmp(n, "pcmpgtd")) { LANES(32) r = put(r, i, 32, lane(a, i, 32, 1) > lane(b, i, 32, 1) ? -1 : 0); }
    else if (!strcmp(n, "punpcklbw")) { LANES(8) r = put(r, i, 8, lane(i % 2 ? b : a, i / 2, 8, 0)); }
    else if (!strcmp(n, "punpckhbw")) { LANES(8) r = put(r, i, 8, lane(i % 2 ? b : a, 4 + i / 2, 8, 0)); }
    else if (!strcmp(n, "punpcklwd")) { LANES(16) r = put(r, i, 16, lane(i % 2 ? b : a, i / 2, 16, 0)); }
    else if (!strcmp(n, "punpckhwd")) { LANES(16) r = put(r, i, 16, lane(i % 2 ? b : a, 2 + i / 2, 16, 0)); }
    else if (!strcmp(n, "punpckldq")) { r = (a & 0xFFFFFFFFu) | b << 32; }
    else if (!strcmp(n, "punpckhdq")) { r = a >> 32 | (b >> 32) << 32; }
    else if (!strcmp(n, "packuswb")) { LANES(16) r = put(r, i, 8, clamp(lane(a, i, 16, 1), 0, 255));
                                       LANES(16) r = put(r, 4 + i, 8, clamp(lane(b, i, 16, 1), 0, 255)); }
    else if (!strcmp(n, "packssdw")) { LANES(32) r = put(r, i, 16, clamp(lane(a, i, 32, 1), -32768, 32767));
                                       LANES(32) r = put(r, 2 + i, 16, clamp(lane(b, i, 32, 1), -32768, 32767)); }
    else if (!strcmp(n, "pand")) r = a & b;
    else if (!strcmp(n, "pandn")) r = ~a & b;
    else if (!strcmp(n, "por")) r = a | b;
    else if (!strcmp(n, "pxor")) r = a ^ b;
    else {   /* shifts: name ps{ll,rl,ra}{w,d,q} */
        int bits = n[4] == 'w' ? 16 : n[4] == 'd' ? 32 : 64;
        LANES(bits) {
            int64_t v = lane(a, i, bits, n[2] == 'r' && n[3] == 'a');
            int64_t o = n[2] == 'l' ? (b >= (uint64_t)bits ? 0 : (int64_t)((uint64_t)v << b))
                      : n[3] == 'l' ? (b >= (uint64_t)bits ? 0 : (int64_t)((uint64_t)v >> b))
                                    : v >> (b >= (uint64_t)bits ? bits - 1 : (int)b);
            r = put(r, i, bits, o);
        }
    }
    return r;
}

int main(int argc, char **argv) {
    guest_init();
    if (guest_load_xbe(argc > 1 ? argv[1] : "unpackedISO/Default.xbe")) { fprintf(stderr, "cannot load XBE\n"); return 2; }
    Cpu c;

    SECTION("matmul 117A0") for (int it = 0; it < 20000; it++) {
        float a[16], b[16], e[16];
        for (int i = 0; i < 16; i++) { a[i] = rndf(); b[i] = rndf(); wf(BUF + 4 * i, a[i]); wf(BUF2 + 4 * i, b[i]); }
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++)
                e[4 * i + j] = a[4 * i] * b[j] + a[4 * i + 1] * b[4 + j] + a[4 * i + 2] * b[8 + j] + a[4 * i + 3] * b[12 + j];
        uint32_t out = it % 3 == 0 ? BUF : BUF3;     /* also in place: out == a */
        memset(&c, 0, sizeof c);
        call(&c, "matmul", f_000117A0, (uint32_t[]){BUF, out, BUF2}, 3, 12);
        CHECK(c.eax == out, "matmul returns 0x%X", c.eax);
        int ok = 1;
        for (int i = 0; i < 16; i++) ok &= fbits(rf(out + 4 * i)) == fbits(e[i]);
        CHECK(ok, "matmul: result differs (iteration %d)", it);
    }
    SECTION("transpose 11BE50") for (int it = 0; it < 20000; it++) {
        uint32_t m[16];
        for (int i = 0; i < 16; i++) { m[i] = (uint32_t)rnd(); memcpy(g_mem + BUF + 4 * i, &m[i], 4); }  /* any bits, NaNs too */
        memset(&c, 0, sizeof c);
        c.ecx = BUF; c.eax = BUF3;
        call(&c, "transpose", f_0011BE50, NULL, 0, 0);
        int ok = 1;
        for (int i = 0; i < 4; i++) for (int j = 0; j < 4; j++) ok &= R32(BUF3 + 16 * j + 4 * i) == m[4 * i + j];
        CHECK(ok, "transpose differs");
    }
    SECTION("lerp 11A60") for (int it = 0; it < 20000; it++) {
        float a[3], b[3], t = (float)(rnd() % 100001) / 100000.0f;
        for (int i = 0; i < 3; i++) { a[i] = rndf(); b[i] = rndf(); wf(BUF + 4 * i, a[i]); wf(BUF2 + 4 * i, b[i]); }
        W32(BUF3 + 12, 0xA5A5A5A5u);                 /* must stay untouched */
        memset(&c, 0, sizeof c);
        c.ecx = BUF3; c.edx = BUF;
        call(&c, "lerp", f_00011A60, (uint32_t[]){BUF2, fbits(t)}, 2, 8);
        int ok = R32(BUF3 + 12) == 0xA5A5A5A5u;
        for (int i = 0; i < 3; i++) ok &= fbits(rf(BUF3 + 4 * i)) == fbits(t * (b[i] - a[i]) + a[i]);
        CHECK(ok, "lerp differs");
    }
    SECTION("length2 1A510") for (int it = 0; it < 20000; it++) {
        float x = rndf(), y = rndf();
        if (it < 4) x = y = it ? (float)it : 0.0f;
        wf(BUF, x); wf(BUF + 4, y);
        memset(&c, 0, sizeof c);
        c.eax = BUF;
        call(&c, "length2", f_0001A510, NULL, 0, 0);
        double e = sqrtf((float)((double)x * x + (double)y * y));
        CHECK(c.ftop == 7 && c.st[7] == e, "length2(%g, %g) = %.9g (top %u), expected %.9g", x, y, c.st[7], c.ftop, e);
    }

    /* XGSwizzleRect(src, pitch, rect, dst, w, h, point, bpp) and XGUnswizzleRect(src, w, h, rect, dst, pitch, point,
     * bpp), with rect/point NULL or covering the whole texture */
    SECTION("XG(Un)swizzleRect") for (int it = 0; it < 2000; it++) {
        uint32_t w = 1u << (rnd() % 9), h = 1u << (rnd() % 9), bpp = (uint32_t[]){1, 2, 4}[rnd() % 3];
        /* Pitch 0 means Width * BytesPerPixel. Larger pitches are not tested: the original code's SSE paths step
         * through the rows of a 4-row block by Width (local [ebp+8], set at 0x1A2819, read at 0x1A2B0E) and only
         * between blocks by Pitch, so they read padding (observed in the disassembly; the lifted code does the same). */
        uint32_t arg_pitch = rnd() % 2 ? w * bpp : 0, pitch = w * bpp, explicit = rnd() % 2;
        for (uint32_t i = 0; i < pitch * h; i++) g_mem[BUF + i] = (uint8_t)rnd();
        W32(ARGS, 0); W32(ARGS + 4, 0); W32(ARGS + 8, w); W32(ARGS + 12, h);   /* RECT {0, 0, w, h} */
        W32(ARGS + 16, 0); W32(ARGS + 20, 0);                                 /* POINT {0, 0} */
        uint32_t rect = explicit ? ARGS : 0, point = explicit ? ARGS + 16 : 0;
        memset(&c, 0, sizeof c);
        call(&c, "XGSwizzleRect", f_001A2738, (uint32_t[]){BUF, arg_pitch, rect, BUF2, w, h, point, bpp}, 8, 32);
        int ok = 1;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++)
                ok &= !memcmp(g_mem + BUF2 + swizzle(x, y, w, h) * bpp, g_mem + BUF + y * pitch + x * bpp, bpp);
        CHECK(ok, "XGSwizzleRect %ux%u bpp %u pitch %u%s", w, h, bpp, arg_pitch, explicit ? " rect" : "");
        memset(g_mem + BUF3, 0, pitch * h);
        memset(&c, 0, sizeof c);
        call(&c, "XGUnswizzleRect", f_001A2E98, (uint32_t[]){BUF2, w, h, rect, BUF3, arg_pitch, point, bpp}, 8, 32);
        ok = 1;
        for (uint32_t y = 0; y < h; y++) ok &= !memcmp(g_mem + BUF3 + y * pitch, g_mem + BUF + y * pitch, w * bpp);
        CHECK(ok, "XGUnswizzleRect %ux%u bpp %u pitch %u%s", w, h, bpp, arg_pitch, explicit ? " rect" : "");
    }

    struct { const char *n; MmOp f; } ops[] = {
        {"paddb", paddb}, {"paddw", paddw}, {"paddd", paddd}, {"psubb", psubb}, {"psubw", psubw}, {"psubd", psubd},
        {"pmullw", pmullw}, {"pmaddwd", pmaddwd}, {"pavgb", pavgb}, {"pcmpeqb", pcmpeqb}, {"pcmpeqw", pcmpeqw},
        {"pcmpgtb", pcmpgtb}, {"pcmpgtw", pcmpgtw}, {"pcmpgtd", pcmpgtd}, {"punpcklbw", punpcklbw},
        {"punpckhbw", punpckhbw}, {"punpcklwd", punpcklwd}, {"punpckhwd", punpckhwd}, {"punpckldq", punpckldq},
        {"punpckhdq", punpckhdq}, {"packuswb", packuswb}, {"packssdw", packssdw}, {"pand", pand}, {"pandn", pandn},
        {"por", por}, {"pxor", pxor}, {"psllw", psllw}, {"pslld", pslld}, {"psllq", psllq}, {"psrlw", psrlw},
        {"psrld", psrld}, {"psrlq", psrlq}, {"psraw", psraw}, {"psrad", psrad}};
    SECTION("MMX helpers") for (unsigned k = 0; k < sizeof ops / sizeof *ops; k++) {
        int shift = ops[k].n[1] == 's' && (ops[k].n[2] == 'l' || ops[k].n[2] == 'r');
        for (int it = 0; it < 20000; it++) {
            uint64_t a = rnd_mm(), b = shift ? (it % 10 ? rnd() % 70 : rnd()) : rnd_mm();
            if (it % 7 == 0 && !shift) b = a;        /* equal operands for the compares */
            uint64_t r = ops[k].f(a, b), e = ref_op(ops[k].n, a, b);
            CHECK(r == e, "%s(%016llx, %016llx) = %016llx, expected %016llx", ops[k].n, a, b, r, e);
        }
    }
    SECTION("pshufw") for (int it = 0; it < 20000; it++) {
        uint64_t a = rnd(), e = 0; uint8_t imm = (uint8_t)rnd();
        for (int i = 0; i < 4; i++) e = put(e, i, 16, lane(a, (imm >> (2 * i)) & 3, 16, 0));
        CHECK(pshufw(a, imm) == e, "pshufw");
    }
    SECTION("conversions") {
        static const struct { float v; uint32_t near, trunc; } cv[] = {
            {0.0f, 0, 0}, {-0.0f, 0, 0}, {0.5f, 0, 0}, {1.5f, 2, 1}, {2.5f, 2, 2}, {-1.5f, (uint32_t)-2, (uint32_t)-1},
            {-2.5f, (uint32_t)-2, (uint32_t)-2}, {2147483520.0f, 2147483520u, 2147483520u},
            {2147483648.0f, 0x80000000u, 0x80000000u}, {-2147483648.0f, 0x80000000u, 0x80000000u},
            {-3e9f, 0x80000000u, 0x80000000u}, {NAN, 0x80000000u, 0x80000000u}, {INFINITY, 0x80000000u, 0x80000000u}};
        for (unsigned i = 0; i < sizeof cv / sizeof *cv; i++) {
            CHECK(sse_f2i(cv[i].v, 0) == cv[i].near, "cvtss2si(%g) = %d", cv[i].v, (int)sse_f2i(cv[i].v, 0));
            CHECK(sse_f2i(cv[i].v, 1) == cv[i].trunc, "cvttss2si(%g) = %d", cv[i].v, (int)sse_f2i(cv[i].v, 1));
        }
        for (int it = 0; it < 20000; it++) {
            int32_t i0 = (int32_t)rnd(), i1 = (int32_t)rnd();
            Xmm x = {.u = {1, 2, 3, 4}};
            x = cvtpi2ps(x, (uint32_t)i0 | (uint64_t)(uint32_t)i1 << 32);
            CHECK(x.f[0] == (float)i0 && x.f[1] == (float)i1 && x.u[2] == 3 && x.u[3] == 4, "cvtpi2ps");
            float f0 = rndf() * 1000, f1 = rndf() * 1000;
            uint64_t q = fbits(f0) | (uint64_t)fbits(f1) << 32, p = cvtps2pi(q, 0);
            CHECK((int32_t)p == (int32_t)lrintf(f0) && (int32_t)(p >> 32) == (int32_t)lrintf(f1), "cvtps2pi");
        }
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
