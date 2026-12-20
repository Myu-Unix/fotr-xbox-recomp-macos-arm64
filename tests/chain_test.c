/* A non-leaf chain end to end, in the whole lifted program with the kernel replaced: the CRT's sprintf
 * (sprintf -> _output -> write_string / _getptd / _cfltcvt -> the x87 float conversion) against host snprintf.
 * Links build/obj/all.o and the runtime; the guest runs on a guest thread with its KPCR and TLS. */
#include "guest.h"
#include "kernel.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPRINTF       0x7681Eu
#define CFLTCVT_INIT  0x79938u     /* __xi initializer: fills _cfltcvt_tab, so %f/%e/%g work */
#define BUF 0x00F00000u            /* guest scratch (below the VM arena, above the image) */
#define FMT 0x00F01000u
#define STR 0x00F02000u

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t next(void) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; }

static long checks, fails;
static void put_str(uint32_t a, const char *s) { memcpy(g_mem + a, s, strlen(s) + 1); }

/* MSVC's CRT prints at least three exponent digits (1.5e+008); C99 hosts print two. No format here has a width
 * that the extra digit would interact with. */
static void msvc_exponent(char *s) {
    for (char *p = s; *p; p++)
        if ((*p == 'e' || *p == 'E') && (p[1] == '+' || p[1] == '-') && p[2] >= '0' && p[2] <= '9' &&
            p[3] >= '0' && p[3] <= '9' && !(p[4] >= '0' && p[4] <= '9')) {
            memmove(p + 3, p + 2, strlen(p + 2) + 1); p[2] = '0'; return;
        }
}

/* MSVC's legacy CRT rounds twice: $I10_OUTPUT turns the double into 17 significant digits (half up, integer
 * arithmetic), then _cftoe/_cftof round that digit string at the requested precision, half up again. The host
 * rounds the exact binary value once. Returns 1 if the MSVC rule rounds the last printed digit up. */
static int msvc_rounds_up(const char *fmt, double d) {
    const char *p = strchr(fmt, '%');
    int prec = 6; char conv = 0; const char *dot = NULL;
    for (const char *q = p + 1; *q; q++) {
        if (*q == '.') dot = q;
        if (strchr("feEgG", *q)) { conv = *q; break; }
    }
    if (dot) prec = atoi(dot + 1);
    char buf[256]; snprintf(buf, sizeof buf, "%.80e", fabs(d));
    char dig[100]; int n = 0;
    for (char *q = buf; *q && *q != 'e'; q++) if (*q >= '0' && *q <= '9') dig[n++] = *q;
    int exp10 = atoi(strchr(buf, 'e') + 1);
    if (dig[17] >= '5') {                                     /* first rounding: 17 significant digits */
        int i = 16;
        while (i >= 0 && dig[i] == '9') dig[i--] = '0';
        if (i < 0) { memmove(dig + 1, dig, 16); dig[0] = '1'; exp10++; } else dig[i]++;
    }
    for (int i = 17; i < 100; i++) dig[i] = '0';
    int keep;                                                 /* significant digits printed */
    if (conv == 'f') keep = exp10 + 1 + prec;
    else if (conv == 'e' || conv == 'E') keep = prec + 1;
    else keep = prec ? prec : 1;
    if (keep < 0 || keep >= 99) return 0;
    return dig[keep] >= '5';                                  /* second rounding */
}
static long ties;

/* One format with up to two arguments, each an int (k = 'i'), a string ('s') or a double ('d'). */
static void check(const char *fmt, char k, uint64_t v, const char *sv) {
    char want[512];
    uint32_t args[5] = { BUF, FMT }; int n = 2;
    put_str(FMT, fmt);
    if (k == 'i') { snprintf(want, sizeof want, fmt, (int)(uint32_t)v); args[n++] = (uint32_t)v; }
    else if (k == 's') { snprintf(want, sizeof want, fmt, sv); put_str(STR, sv); args[n++] = STR; }
    else { double d; memcpy(&d, &v, 8); snprintf(want, sizeof want, fmt, d); msvc_exponent(want); args[n++] = (uint32_t)v; args[n++] = (uint32_t)(v >> 32); }
    memset(g_mem + BUF, 0xCC, 600);
    uint32_t r = kernel_call_guest(SPRINTF, args, n);
    const char *got = (const char *)g_mem + BUF;
    checks++;
    if ((strcmp(got, want) || r != strlen(want)) && k == 'd') {
        /* Where the MSVC rule rounds up and the host rounds down, d is within an ulp of a half-way point: the
         * host's output for the next double away from zero is the rounded-up text. */
        double d, away; memcpy(&d, &v, 8); away = nextafter(d, d < 0 ? -INFINITY : INFINITY);
        char alt[512]; snprintf(alt, sizeof alt, fmt, away); msvc_exponent(alt);
        if (msvc_rounds_up(fmt, d) && !strcmp(got, alt) && r == strlen(alt)) { ties++; return; }
    }
    if (strcmp(got, want) || r != strlen(want)) {
        if (fails++ < 20) fprintf(stderr, "  FAIL sprintf(\"%s\"): got \"%s\" (%u), want \"%s\"\n", fmt, got, r, want);
    }
}

int main(int argc, char **argv) {
    const char *xbe = argc > 1 ? argv[1] : "unpackedISO/Default.xbe";
    guest_init();
    if (guest_load_xbe(xbe)) { fprintf(stderr, "cannot load %s\n", xbe); return 1; }
    kernel_init("unpackedISO", "build/test-hdd");
    kernel_call_guest(CFLTCVT_INIT, NULL, 0);

    static const char *ifmt[] = { "%d", "%i", "%u", "%x", "%X", "%o", "%5d", "%-7d|", "%08X", "%+d", "% d", "%#x",
                                  "%.3d", "%c", "[%%] %d", "%lu", "%hd", "%hu" };
    static const char *sfmt[] = { "%s", "%10s", "%-10s|", "%.3s", "<%s>" };
    static const char *dfmt[] = { "%f", "%.2f", "%10.4f", "%e", "%.3e", "%g", "%.10g", "%E", "%G", "%-12.3f|", "%+.1f" };
    for (int i = 0; i < 20000; i++) {
        uint64_t r = next();
        uint32_t v = (uint32_t)r;
        switch (r >> 60 & 3) { case 0: v &= 0xFF; break; case 1: v = (uint32_t)(int32_t)(int16_t)v; break; default: break; }
        const char *f = ifmt[(r >> 40) % (sizeof ifmt / sizeof *ifmt)];
        if (!strcmp(f, "%c") && !(v & 0xFF)) v |= 'A';
        check(f, 'i', v, NULL);
    }
    for (int i = 0; i < 5000; i++) {
        char s[64]; int len = (int)(next() % 40);
        for (int j = 0; j < len; j++) s[j] = (char)(' ' + next() % 95);
        s[len] = 0;
        check(sfmt[next() % (sizeof sfmt / sizeof *sfmt)], 's', 0, s);
    }
    long fchecks = checks, ffails = fails;
    for (int i = 0; i < 20000; i++) {
        uint64_t r = next();
        /* magnitudes 1e-6 .. 1e9, both signs, plus exact small values */
        double d = (double)(r & 0xFFFFFFF) / (double)(1u << (r >> 32 & 15)) * pow(10, (int)(r >> 40 & 7) - 3);
        if (r >> 63) d = -d;
        if ((r >> 48 & 31) == 0) d = (double)(int)(r >> 52 & 1023) / 8;
        uint64_t bits; memcpy(&bits, &d, 8);
        check(dfmt[(r >> 56) % (sizeof dfmt / sizeof *dfmt)], 'd', bits, NULL);
    }
    printf("sprintf: %ld checks (integer and string %ld, float %ld, of which %ld rounded up "
           "by MSVC's 17-digit double rounding), %ld failures\n", checks, fchecks, checks - fchecks, ties, fails);
    if (ffails) printf("  of which integer/string: %ld\n", ffails);
    return fails != 0;
}
