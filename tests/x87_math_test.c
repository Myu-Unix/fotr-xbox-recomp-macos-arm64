/* Differential test of the lifted C runtime x87 math (and so of the lifter's x87 model) against host libm.
 * Each call also checks the guest ABI: stack balance, ebx/esi/edi/ebp preserved, and the x87 stack: the
 * result is the only value left on it (or none, for _ftol2), and the control word is restored.
 *
 * Exact functions (sqrt, floor, ceil, fmod, ldexp, frexp, _ftol2) must match bit for bit. The others are
 * built from x87 transcendental instructions; the lifter models those with host libm in double precision,
 * where the x87 keeps 64-bit significands between instructions. Their error is reported in ulps against host
 * libm and must stay under a per-function bound.
 *
 * Build and run: make test (or tools/test_lift.sh). Inputs stay in the functions' normal domains: the error paths
 * (_87except -> errno, matherr) need the kernel and thread runtime.
 */
#include "x86.h"
#include "guest.h"
#include <stdio.h>
#include <stdlib.h>

#define F(va, name) void f_##va(Cpu *c);
F(0007A284, _ftol2) F(000771DC, sqrt) F(000771C8, _CIsqrt) F(000777C8, sin) F(000777B4, _CIsin)
F(00077298, cos) F(00077284, _CIcos) F(00078088, tan) F(00078074, _CItan) F(00077FCC, atan) F(00077FCE, _CIatan)
F(0007701C, atan2) F(00077026, _CIatan2) F(00077044, asin) F(00077030, _CIasin) F(00077110, acos)
F(000770FC, _CIacos) F(00077760, exp) F(00077764, _CIexp) F(00077684, log) F(00077686, _CIlog)
F(000786B0, log10) F(000786B2, _CIlog10) F(00077864, pow) F(00077868, _CIpow) F(000775B5, floor)
F(000790F4, ceil) F(000785E8, fmod) F(000785F2, _CIfmod) F(000791C2, ldexp) F(0007935F, frexp)

enum { STACK_TOP = 0x00F00000, BUF = 0x10000000, RET_MAGIC = 0xDEAD0000, CW = 0x027F };

static int failures, checks, section_failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; if (section_failures++ < 3) { printf("  FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

static Cpu cpu;

/* Calls fn with the given stack words and x87 values (st[0] is pushed first, so the last one ends in ST(0)).
 * Returns the number of values left on the x87 stack by the call. */
static int call(const char *name, void (*fn)(Cpu *), const uint32_t *args, int n, const double *st, int nst) {
    Cpu *c = &cpu;
    memset(c, 0, sizeof *c);
    c->esp = STACK_TOP; c->fcw = CW; c->ftop = 3;
    for (int i = n - 1; i >= 0; i--) PUSH32(c, args[i]);
    PUSH32(c, RET_MAGIC);
    uint32_t esp0 = c->esp;
    c->ebx = 0x11111111; c->esi = 0x22222222; c->edi = 0x33333333; c->ebp = 0x44444444;
    for (int i = 0; i < nst; i++) FPUSH(c, st[i]);
    fn(c);
    CHECK(c->esp == esp0 + 4, "%s: esp 0x%X, expected 0x%X", name, c->esp, esp0 + 4);
    CHECK(c->ebx == 0x11111111 && c->esi == 0x22222222 && c->edi == 0x33333333 && c->ebp == 0x44444444,
          "%s: callee-saved register clobbered", name);
    CHECK(c->fcw == CW, "%s: control word 0x%X not restored", name, c->fcw);
    return (3 - (int)c->ftop) & 7;
}

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static double uni(double a, double b) { return a + (b - a) * (double)(rnd() >> 11) / 9007199254740992.0; }
/* random magnitude 10^lo .. 10^hi, log-uniform */
static double mag(double lo, double hi) { return pow(10.0, uni(lo, hi)); }

static int64_t ordered(double d) { int64_t i; memcpy(&i, &d, 8); return i < 0 ? INT64_MIN - i : i; }
static double ulps(double a, double b) {
    if (isnan(a) || isnan(b)) return isnan(a) && isnan(b) ? 0 : 1e300;
    int64_t d = ordered(a) - ordered(b); return (double)(d < 0 ? -d : d); }

/* one double argument: the cdecl entry (argument on the stack) and the _CI entry (argument in ST(0)) */
static double call1(const char *name, void (*fn)(Cpu *), int ci, double x) {
    uint32_t a[2]; memcpy(a, &x, 8);
    int left = ci ? call(name, fn, NULL, 0, &x, 1) : call(name, fn, a, 2, NULL, 0);
    CHECK(left == 1, "%s(%.17g): %d values left on the x87 stack", name, x, left);
    return cpu.st[cpu.ftop];
}
static double call2(const char *name, void (*fn)(Cpu *), int ci, double x, double y) {
    uint32_t a[4]; memcpy(a, &x, 8); memcpy(a + 2, &y, 8);
    double st[2] = {x, y};
    int left = ci ? call(name, fn, NULL, 0, st, 2) : call(name, fn, a, 4, NULL, 0);
    CHECK(left == 1, "%s(%.17g, %.17g): %d values left on the x87 stack", name, x, y, left);
    return cpu.st[cpu.ftop];
}

static void report(const char *name, int before_fail, int before_checks, double max_ulp) {
    printf("%-8s %7d checks  %s", name, checks - before_checks, failures == before_fail ? "ok" : "FAILED");
    if (max_ulp >= 0) printf("   max error %.0f ulp", max_ulp);
    printf("\n");
}
static double max_ulp;
#define SECTION(name) for (int _f = failures, _c = checks, _once = (section_failures = 0, max_ulp = -1, 1); _once; \
                           _once = 0, report(name, _f, _c, max_ulp))
#define NEAR(got, want, bound, ...) do { double _u = ulps(got, want); if (_u > max_ulp) max_ulp = _u; \
    CHECK(_u <= (bound), __VA_ARGS__); } while (0)

enum { N = 20000 };

int main(int argc, char **argv) {
    guest_init();
    if (guest_load_xbe(argc > 1 ? argv[1] : "unpackedISO/Default.xbe")) { fprintf(stderr, "cannot load the XBE\n"); return 2; }

    SECTION("_ftol2") for (int i = 0; i < N; i++) {      /* truncates ST(0) to int64 in edx:eax and pops it */
        double x = i % 3 == 0 ? uni(-100, 100) : i % 3 == 1 ? (rnd() & 1 ? -1 : 1) * mag(0, 18.9) : (double)(int64_t)rnd() / 4;
        int left = call("_ftol2", f_0007A284, NULL, 0, &x, 1);
        int64_t got = (int64_t)(((uint64_t)cpu.edx << 32) | cpu.eax);
        CHECK(left == 0 && got == (int64_t)x, "_ftol2(%.17g) = %lld, %d left", x, (long long)got, left);
    }
    for (int ci = 0; ci < 2; ci++) {
        void (*fn)(Cpu *) = ci ? f_000771C8 : f_000771DC;
        SECTION(ci ? "_CIsqrt" : "sqrt") for (int i = 0; i < N; i++) {
            double x = i == 0 ? 0 : mag(-300, 300), r = call1("sqrt", fn, ci, x);
            CHECK(r == sqrt(x), "sqrt(%.17g) = %.17g, want %.17g", x, r, sqrt(x));
        }
    }
    SECTION("floor") for (int i = 0; i < N; i++) {
        double x = i % 2 ? uni(-1000, 1000) : (rnd() & 1 ? -1 : 1) * mag(-5, 20), r = call1("floor", f_000775B5, 0, x);
        CHECK(r == floor(x) && signbit(r) == signbit(floor(x)), "floor(%.17g) = %.17g", x, r);
    }
    SECTION("ceil") for (int i = 0; i < N; i++) {
        double x = i % 2 ? uni(-1000, 1000) : (rnd() & 1 ? -1 : 1) * mag(-5, 20), r = call1("ceil", f_000790F4, 0, x);
        CHECK(r == ceil(x) && signbit(r) == signbit(ceil(x)), "ceil(%.17g) = %.17g", x, r);
    }
    for (int ci = 0; ci < 2; ci++) SECTION(ci ? "_CIfmod" : "fmod") for (int i = 0; i < N; i++) {
        double x = (rnd() & 1 ? -1 : 1) * mag(-10, 30), y = (rnd() & 1 ? -1 : 1) * mag(-10, 20);
        double r = call2("fmod", ci ? f_000785F2 : f_000785E8, ci, x, y);
        CHECK(r == fmod(x, y), "fmod(%.17g, %.17g) = %.17g, want %.17g", x, y, r, fmod(x, y));
    }
    SECTION("ldexp") for (int i = 0; i < N; i++) {
        double x = (rnd() & 1 ? -1 : 1) * mag(-100, 100); int e = (int)(rnd() % 401) - 200;
        uint32_t a[3]; memcpy(a, &x, 8); a[2] = (uint32_t)e;
        int left = call("ldexp", f_000791C2, a, 3, NULL, 0);
        double r = cpu.st[cpu.ftop];
        CHECK(left == 1 && r == ldexp(x, e), "ldexp(%.17g, %d) = %.17g", x, e, r);
    }
    SECTION("frexp") for (int i = 0; i < N; i++) {
        double x = i == 0 ? 0 : (rnd() & 1 ? -1 : 1) * mag(-300, 300); int we; double want = frexp(x, &we);
        uint32_t a[3]; memcpy(a, &x, 8); a[2] = BUF; W32(BUF, 0xCCCCCCCC);
        int left = call("frexp", f_0007935F, a, 3, NULL, 0);
        double r = cpu.st[cpu.ftop];
        CHECK(left == 1 && r == want && (int32_t)R32(BUF) == we, "frexp(%.17g) = %.17g, %d", x, r, (int32_t)R32(BUF));
    }

    /* transcendental functions: error in ulps against host libm */
    /* logscale: positive 10^lo..10^hi when lo < 0, else either sign with magnitude 10^-hi..10^hi */
    struct { const char *name; void (*fn)(Cpu *), (*ci)(Cpu *); double (*ref)(double); double lo, hi; int logscale; double bound; } t1[] = {
        {"sin", f_000777C8, f_000777B4, sin, -10, 10, 0, 2},
        {"cos", f_00077298, f_00077284, cos, -10, 10, 0, 2},
        {"tan", f_00078088, f_00078074, tan, -1.5, 1.5, 0, 2},
        {"atan", f_00077FCC, f_00077FCE, atan, 0, 5, 1, 2},
        {"asin", f_00077044, f_00077030, asin, -1, 1, 0, 2},
        {"acos", f_00077110, f_000770FC, acos, -1, 1, 0, 2},
        {"exp", f_00077760, f_00077764, exp, -700, 700, 0, 512},
        {"log", f_00077684, f_00077686, log, -300, 300, 1, 2},
        {"log10", f_000786B0, f_000786B2, log10, -300, 300, 1, 2},
    };
    char nm[32];
    for (size_t k = 0; k < sizeof t1 / sizeof *t1; k++) for (int ci = 0; ci < 2; ci++) {
        snprintf(nm, sizeof nm, "%s%s", ci ? "_CI" : "", t1[k].name);
        SECTION(nm) for (int i = 0; i < N; i++) {
            double x = !t1[k].logscale ? uni(t1[k].lo, t1[k].hi)                /* linear range */
                     : t1[k].lo < 0 ? mag(t1[k].lo, t1[k].hi) : (rnd() & 1 ? -1 : 1) * mag(-t1[k].hi, t1[k].hi);
            double r = call1(nm, ci ? t1[k].ci : t1[k].fn, ci, x);
            NEAR(r, t1[k].ref(x), t1[k].bound, "%s(%.17g) = %.17g, want %.17g", nm, x, r, t1[k].ref(x));
        }
    }
    for (int ci = 0; ci < 2; ci++) SECTION(ci ? "_CIatan2" : "atan2") for (int i = 0; i < N; i++) {
        double y = uni(-100, 100), x = uni(-100, 100), r = call2("atan2", ci ? f_00077026 : f_0007701C, ci, y, x);
        NEAR(r, atan2(y, x), 2, "atan2(%.17g, %.17g) = %.17g, want %.17g", y, x, r, atan2(y, x));
    }
    for (int ci = 0; ci < 2; ci++) SECTION(ci ? "_CIpow" : "pow") for (int i = 0; i < N; i++) {
        double x = i % 4 == 0 ? -(double)(1 + rnd() % 20) : mag(-3, 3), y = i % 4 == 0 ? (double)((int)(rnd() % 41) - 20) : uni(-60, 60);
        double r = call2("pow", ci ? f_00077868 : f_00077864, ci, x, y);
        NEAR(r, pow(x, y), 640, "pow(%.17g, %.17g) = %.17g, want %.17g", x, y, r, pow(x, y));
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
