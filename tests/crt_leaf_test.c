/* Differential test of lifted C runtime leaf functions against their documented semantics, computed
 * with the host C library and 64-bit host arithmetic. Each call also checks the guest ABI: stack
 * balance (callee pops for the _all* helpers), and ebx/esi/edi/ebp preserved.
 *
 * Build and run: make test (or tools/test_lift.sh) (lifts the functions, compiles this with runtime/, runs it).
 */
#include "x86.h"
#include "guest.h"
#include <stdio.h>
#include <stdlib.h>

void f_00079E60(Cpu *c); /* strlen  */  void f_0007A250(Cpu *c); /* _allmul */
void f_00079DB0(Cpu *c); /* memset  */  void f_00076A70(Cpu *c); /* memmove */
void f_00079A70(Cpu *c); /* memcpy  */  void f_00079880(Cpu *c); /* memcmp  */
void f_00078D47(Cpu *c); /* strcmp  */  void f_00078130(Cpu *c); /* strncmp */
void f_00079EF0(Cpu *c); /* strcpy  */  void f_00079F00(Cpu *c); /* strcat  */
void f_00076760(Cpu *c); /* strchr  */  void f_00076500(Cpu *c); /* strrchr */
void f_00078170(Cpu *c); /* strncpy */  void f_000769A0(Cpu *c); /* strstr  */
void f_000799C0(Cpu *c); /* _alldiv */  void f_0007A190(Cpu *c); /* _allrem */
void f_0007A700(Cpu *c); /* _aulldiv */ void f_0007A610(Cpu *c); /* _aullrem */
void f_0007A770(Cpu *c); /* _allshr */  void f_0007A5F0(Cpu *c); /* _aullshr */
void f_00076A30(Cpu *c); /* strpbrk */  void f_00078CE0(Cpu *c); /* strcspn */

enum { STACK_TOP = 0x00F00000, BUF = 0x10000000, BUF2 = 0x10010000, RET_MAGIC = 0xDEAD0000 };

static int failures, checks, section_failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; if (section_failures++ < 3) { printf("  FAIL: " __VA_ARGS__); printf("\n"); } } } while (0)

/* Calls fn with cdecl stack arguments (and edx:eax/ecx preset for the register-argument helpers).
 * callee_pops: bytes the callee removes with ret N. Returns edx:eax. */
static uint64_t call(const char *name, void (*fn)(Cpu *), const uint32_t *args, int n, int callee_pops,
                     uint32_t eax, uint32_t edx, uint32_t ecx) {
    Cpu c = {0};
    c.esp = STACK_TOP;
    for (int i = n - 1; i >= 0; i--) PUSH32(&c, args[i]);
    PUSH32(&c, RET_MAGIC);
    uint32_t esp0 = c.esp;
    c.eax = eax; c.edx = edx; c.ecx = ecx;
    c.ebx = 0x11111111; c.esi = 0x22222222; c.edi = 0x33333333; c.ebp = 0x44444444;
    fn(&c);
    CHECK(c.esp == esp0 + 4 + callee_pops, "%s: esp 0x%X, expected 0x%X", name, c.esp, esp0 + 4 + callee_pops);
    CHECK(c.ebx == 0x11111111 && c.esi == 0x22222222 && c.edi == 0x33333333 && c.ebp == 0x44444444,
          "%s: callee-saved register clobbered", name);
    return ((uint64_t)c.edx << 32) | c.eax;
}
#define CALL(fn, ...) call(#fn, fn, (uint32_t[]){__VA_ARGS__}, sizeof((uint32_t[]){__VA_ARGS__}) / 4, 0, 0, 0, 0)

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }
static uint64_t rnd_bits(void) { int b = rnd() % 65; return b == 64 ? rnd() : rnd() & ((1ull << b) - 1); }
static int sgn(long v) { return (v > 0) - (v < 0); }

/* random NUL-terminated string of length len, bytes 1..255, written to guest and host copies */
static void rnd_str(uint32_t ga, char *host, int len, int alphabet) {
    for (int i = 0; i < len; i++) host[i] = (char)(alphabet ? 'a' + rnd() % alphabet : 1 + rnd() % 255);
    host[len] = 0;
    memcpy(g_mem + ga, host, len + 1);
}

static void report(const char *name, int before_fail, int before_checks) {
    printf("%-9s %6d checks  %s\n", name, checks - before_checks, failures == before_fail ? "ok" : "FAILED");
}
#define SECTION(name) for (int _f = failures, _c = checks, _once = (section_failures = 0, 1); _once; _once = 0, report(name, _f, _c))

int main(int argc, char **argv) {
    guest_init();
    if (guest_load_xbe(argc > 1 ? argv[1] : "unpackedISO/Default.xbe")) { fprintf(stderr, "cannot load the XBE\n"); return 2; }
    char h[1024], h2[1024], ref[1024];

    SECTION("strlen") for (int off = 0; off < 8; off++) for (int len = 0; len < 300; len++) {
        rnd_str(BUF + off, h, len, 0);
        uint32_t r = (uint32_t)CALL(f_00079E60, BUF + off);
        CHECK(r == (uint32_t)len, "strlen(off %d, len %d) = %u", off, len, r);
    }
    SECTION("memset") for (int i = 0; i < 3000; i++) {
        int off = rnd() % 8, len = rnd() % 200, v = rnd() & 0xFF;
        for (int k = 0; k < 256; k++) h[k] = (char)rnd();
        memcpy(g_mem + BUF, h, 256);
        memset(h + off, v, len);
        uint32_t r = (uint32_t)CALL(f_00079DB0, BUF + off, v | 0xABCD00, len);   /* upper bits of c ignored */
        CHECK(r == BUF + off && !memcmp(g_mem + BUF, h, 256), "memset(off %d, %d, len %d)", off, v, len);
    }
    struct { const char *name; void (*fn)(Cpu *); } movers[] = {{"memmove", f_00076A70}, {"memcpy*", f_00079A70}};
    for (int m = 0; m < 2; m++) SECTION(movers[m].name) for (int i = 0; i < 20000; i++) {
        int src = rnd() % 300, dst = rnd() % 300, len = rnd() % 200;
        for (int k = 0; k < 512; k++) h[k] = (char)rnd();
        memcpy(g_mem + BUF, h, 512);
        memmove(h + dst, h + src, len);             /* memcpy* is checked with memmove semantics too */
        uint32_t r = (uint32_t)call(movers[m].name, movers[m].fn, (uint32_t[]){BUF + dst, BUF + src, len}, 3, 0, 0, 0, 0);
        CHECK(r == BUF + dst && !memcmp(g_mem + BUF, h, 512), "%s(dst %d, src %d, len %d)", movers[m].name, dst, src, len);
    }
    SECTION("memcmp") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 64, off = rnd() % 8, cut = len ? rnd() % len : 0;
        for (int k = 0; k < len; k++) h[k] = h2[k] = (char)rnd();
        if (len && rnd() % 2) h2[cut] = (char)rnd();
        memcpy(g_mem + BUF + off, h, len); memcpy(g_mem + BUF2, h2, len);
        int32_t r = (int32_t)CALL(f_00079880, BUF + off, BUF2, len);
        CHECK(sgn(r) == sgn(memcmp(h, h2, len)), "memcmp len %d -> %d", len, r);
    }
    SECTION("strcmp") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 40;
        rnd_str(BUF, h, len, 3); rnd_str(BUF2, h2, rnd() % 2 ? len : rnd() % 40, 3);
        int32_t r = (int32_t)CALL(f_00078D47, BUF, BUF2);
        CHECK(sgn(r) == sgn(strcmp(h, h2)), "strcmp(\"%s\", \"%s\") = %d", h, h2, r);
    }
    SECTION("strncmp") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 20, n = rnd() % 25;
        rnd_str(BUF, h, len, 3); rnd_str(BUF2, h2, rnd() % 20, 3);
        int32_t r = (int32_t)CALL(f_00078130, BUF, BUF2, n);
        CHECK(sgn(r) == sgn(strncmp(h, h2, n)), "strncmp(\"%s\", \"%s\", %d) = %d", h, h2, n, r);
    }
    SECTION("strcpy") for (int i = 0; i < 3000; i++) {
        int len = rnd() % 100, doff = rnd() % 8, soff = rnd() % 8;
        memset(g_mem + BUF2, 0x5A, 256); memset(ref, 0x5A, 256);
        rnd_str(BUF + soff, h, len, 0);
        strcpy(ref + doff, h);
        uint32_t r = (uint32_t)CALL(f_00079EF0, BUF2 + doff, BUF + soff);
        CHECK(r == BUF2 + doff && !memcmp(g_mem + BUF2, ref, 256), "strcpy len %d dst+%d src+%d", len, doff, soff);
    }
    SECTION("strcat") for (int i = 0; i < 3000; i++) {
        int l1 = rnd() % 60, l2 = rnd() % 60, off = rnd() % 8;
        memset(g_mem + BUF2, 0x5A, 256); memset(ref, 0x5A, 256);
        rnd_str(BUF2 + off, ref + off, l1, 0);
        rnd_str(BUF, h, l2, 0);
        strcat(ref + off, h);
        uint32_t r = (uint32_t)CALL(f_00079F00, BUF2 + off, BUF);
        CHECK(r == BUF2 + off && !memcmp(g_mem + BUF2, ref, 256), "strcat %d + %d", l1, l2);
    }
    SECTION("strncpy") for (int i = 0; i < 3000; i++) {
        int len = rnd() % 60, n = rnd() % 80;
        memset(g_mem + BUF2, 0x5A, 256); memset(ref, 0x5A, 256);
        rnd_str(BUF, h, len, 0);
        strncpy(ref, h, n);
        uint32_t r = (uint32_t)CALL(f_00078170, BUF2, BUF, n);
        CHECK(r == BUF2 && !memcmp(g_mem + BUF2, ref, 256), "strncpy len %d n %d", len, n);
    }
    SECTION("strchr") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 70, off = rnd() % 8, ch = rnd() % 4 ? 'a' + rnd() % 6 : (rnd() % 2 ? 0 : rnd() & 0xFF);
        rnd_str(BUF + off, h, len, 6);
        if (len && ch > 127 && rnd() % 2) { h[rnd() % len] = (char)ch; memcpy(g_mem + BUF + off, h, len); }
        uint32_t r = (uint32_t)CALL(f_00076760, BUF + off, ch);
        char *e = strchr(h, ch);
        CHECK(r == (e ? BUF + off + (uint32_t)(e - h) : 0), "strchr(\"%s\", %d)", h, ch);
    }
    SECTION("strrchr") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 70, ch = rnd() % 5 ? 'a' + rnd() % 6 : 0;
        rnd_str(BUF, h, len, 6);
        uint32_t r = (uint32_t)CALL(f_00076500, BUF, ch);
        char *e = strrchr(h, ch);
        CHECK(r == (e ? BUF + (uint32_t)(e - h) : 0), "strrchr(\"%s\", %d)", h, ch);
    }
    SECTION("strstr") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 60, nl = rnd() % 5;
        rnd_str(BUF, h, len, 3); rnd_str(BUF2, h2, nl, 3);
        uint32_t r = (uint32_t)CALL(f_000769A0, BUF, BUF2);
        char *e = strstr(h, h2);
        CHECK(r == (e ? BUF + (uint32_t)(e - h) : 0), "strstr(\"%s\", \"%s\")", h, h2);
    }
    /* strpbrk/strcspn build a 256-bit set on the stack with `bts [esp], eax` and test it with `bt`: bit-string
     * addressing, where the bit offset in the register reaches past the first dword. Bytes cover 1..255. */
    SECTION("strpbrk") for (int i = 0; i < 5000; i++) {
        int len = rnd() % 60, nl = rnd() % 9;
        rnd_str(BUF, h, len, 0);
        for (int k = 0; k < nl; k++) h2[k] = len && rnd() % 2 ? h[rnd() % len] : (char)(1 + rnd() % 255);
        h2[nl] = 0; memcpy(g_mem + BUF2, h2, nl + 1);
        uint32_t r = (uint32_t)CALL(f_00076A30, BUF, BUF2);
        char *e = strpbrk(h, h2);
        CHECK(r == (e ? BUF + (uint32_t)(e - h) : 0), "strpbrk(len %d, set len %d)", len, nl);
        r = (uint32_t)CALL(f_00078CE0, BUF, BUF2);
        CHECK(r == strcspn(h, h2), "strcspn(len %d, set len %d) = %u", len, nl, r);
    }
    /* 64-bit helpers: two 64-bit stack arguments (a, b), result in edx:eax, ret 0x10 */
    SECTION("_allmul") for (int i = 0; i < 20000; i++) {
        uint64_t a = rnd_bits(), b = rnd_bits();
        uint64_t r = call("_allmul", f_0007A250, (uint32_t[]){(uint32_t)a, a >> 32, (uint32_t)b, b >> 32}, 4, 16, 0, 0, 0);
        CHECK(r == a * b, "_allmul(%llx, %llx) = %llx", a, b, r);
    }
    struct { const char *name; void (*fn)(Cpu *); int sgn, rem; } divs[] = {
        {"_alldiv", f_000799C0, 1, 0}, {"_allrem", f_0007A190, 1, 1}, {"_aulldiv", f_0007A700, 0, 0}, {"_aullrem", f_0007A610, 0, 1}};
    for (int d = 0; d < 4; d++) SECTION(divs[d].name) for (int i = 0; i < 20000; i++) {
        uint64_t a = rnd_bits(), b = rnd_bits();
        if (divs[d].sgn) { if (rnd() % 2) a = -a; if (rnd() % 2) b = -b; }
        if (!b || (divs[d].sgn && a == 1ull << 63 && b == ~0ull)) continue;
        uint64_t want = divs[d].sgn ? (uint64_t)(divs[d].rem ? (int64_t)a % (int64_t)b : (int64_t)a / (int64_t)b)
                                    : (divs[d].rem ? a % b : a / b);
        uint64_t r = call(divs[d].name, divs[d].fn, (uint32_t[]){(uint32_t)a, a >> 32, (uint32_t)b, b >> 32}, 4, 16, 0, 0, 0);
        CHECK(r == want, "%s(%llx, %llx) = %llx, want %llx", divs[d].name, a, b, r, want);
    }
    /* shifts: value in edx:eax, count in cl; MSVC defines counts >= 64 as a full shift */
    for (int s = 0; s < 2; s++) SECTION(s ? "_aullshr" : "_allshr") for (int i = 0; i < 4000; i++) {
        uint64_t a = rnd(); int n = i % 256;
        uint64_t want = s ? (n >= 64 ? 0 : a >> n) : (uint64_t)((int64_t)a >> (n >= 64 ? 63 : n));
        uint64_t r = call("shr", s ? f_0007A5F0 : f_0007A770, NULL, 0, 0, (uint32_t)a, a >> 32, 0xABCDEF00 | n);
        CHECK(r == want, "%s(%llx, %d) = %llx, want %llx", s ? "_aullshr" : "_allshr", a, n, r, want);
    }
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}
