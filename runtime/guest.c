/* Minimal host side for lifted code: the 4 GiB guest address space, the XBE image loaded at its
 * virtual addresses, and fault reporting. No game code here. */
#include <unistd.h>
#include <fcntl.h>
#include "x86.h"
#include "guest.h"
#include "kernel.h"
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <execinfo.h>
#include <dlfcn.h>

uint8_t *g_mem;

void guest_init(void) {
    /* 4 GiB plus a page, so an 8-byte access at 0xFFFFFFFF stays inside the mapping. Pages are
     * committed on first touch. */
    size_t size = (1ull << 32) + 4096;
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) { perror("mmap guest memory"); exit(1); }
    g_mem = p;
    /* The 64 MiB of physical memory are seen twice, as on the Xbox: cached at 0x80000000 (contiguous memory, what
     * the NV2A reads) and write-combined at 0xF0000000 (XMV writes its decoded frames there). Both views map one
     * shared memory object. */
    char name[64];
    snprintf(name, sizeof name, "/fotr-phys-%d", (int)getpid());
    int fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0) { perror("shm_open physical memory"); exit(1); }
    shm_unlink(name);
    if (ftruncate(fd, 64u << 20)) { perror("ftruncate physical memory"); exit(1); }
    if (mmap(g_mem + 0x80000000u, 64u << 20, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED ||
        mmap(g_mem + 0xF0000000u, 64u << 20, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        perror("mmap physical memory"); exit(1);
    }
    close(fd);
}

/* ---------------------------------------------------------------- physical memory write tracking (guest.h) */
#define PT_HOST_PAGE 16384u
#define PT_HPAGES ((64u << 20) / PT_HOST_PAGE)
#define PT_PER_HP (PT_HOST_PAGE / 4096)
static uint8_t pt_dirty[PHYS_TRACK_PAGES] = { [0 ... PHYS_TRACK_PAGES - 1] = 0xFF };  /* bit per client; never tested: dirty */
static volatile uint8_t pt_prot[PT_HPAGES];                                          /* 1: read-only */
static volatile int pt_spin;
volatile unsigned phys_track_faults;
volatile unsigned phys_track_epoch;

/* A spin lock: also taken in the fault handler, so not a pthread mutex. Held only for a few page operations. */
void phys_track_lock(void) { while (__atomic_exchange_n(&pt_spin, 1, __ATOMIC_ACQUIRE)) while (pt_spin) ; }
void phys_track_unlock(void) { __atomic_store_n(&pt_spin, 0, __ATOMIC_RELEASE); }

static void pt_protect(uint32_t hp, int ro) {
    int prot = ro ? PROT_READ : PROT_READ | PROT_WRITE;
    if (mprotect(g_mem + 0x80000000u + hp * PT_HOST_PAGE, PT_HOST_PAGE, prot) ||
        mprotect(g_mem + 0xF0000000u + hp * PT_HOST_PAGE, PT_HOST_PAGE, prot)) { perror("phys_track: mprotect"); abort(); }
    pt_prot[hp] = (uint8_t)ro;
}
/* Unprotect a host page and mark its pages dirty for every client (locked). The order matters: a tester
 * write-protects before it clears a bit, and this sets the bits before the page is writable again. */
static void pt_unprotect(uint32_t hp) {
    for (uint32_t p = hp * PT_PER_HP; p < (hp + 1) * PT_PER_HP; p++) pt_dirty[p] = 0xFF;
    phys_track_epoch++;
    pt_protect(hp, 0);
}
int phys_track_test(uint32_t page, unsigned client) {
    uint32_t hp = page / PT_PER_HP;
    if (!pt_prot[hp]) pt_protect(hp, 1);
    int d = pt_dirty[page] >> client & 1;
    pt_dirty[page] &= (uint8_t)~(1u << client);
    return d;
}
void phys_track_set(uint32_t page, unsigned client) { pt_dirty[page] |= (uint8_t)(1u << client); }

int phys_track_fault(uintptr_t host) {
    uintptr_t base;
    if (host - (uintptr_t)(g_mem + 0x80000000u) < (64u << 20)) base = (uintptr_t)(g_mem + 0x80000000u);
    else if (host - (uintptr_t)(g_mem + 0xF0000000u) < (64u << 20)) base = (uintptr_t)(g_mem + 0xF0000000u);
    else return 0;
    uint32_t hp = (uint32_t)((host - base) / PT_HOST_PAGE);
    phys_track_lock();
    int ours = pt_prot[hp];
    if (ours) { pt_unprotect(hp); phys_track_faults++; }
    phys_track_unlock();
    (void)ours;     /* not protected any more: another thread unprotected it meanwhile; retry the access */
    return 1;
}
void phys_track_will_write(uint32_t a, uint32_t n) {
    if (!n) return;
    uint32_t lo = 0, hi = 0;
    if (a >= 0x80000000u && a < 0x84000000u) lo = a - 0x80000000u;
    else if (a >= 0xF0000000u && a < 0xF4000000u) lo = a - 0xF0000000u;
    else return;
    hi = lo + n > (64u << 20) ? (64u << 20) : lo + n;
    phys_track_lock();
    for (uint32_t hp = lo / PT_HOST_PAGE; hp <= (hi - 1) / PT_HOST_PAGE; hp++) if (pt_prot[hp]) pt_unprotect(hp);
    phys_track_unlock();
}

static uint32_t rd32(const uint8_t *b, uint32_t o) { uint32_t v; memcpy(&v, b + o, 4); return v; }

int guest_load_xbe(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) { perror(path); return -1; }
    fseek(fp, 0, SEEK_END); long n = ftell(fp); fseek(fp, 0, SEEK_SET);
    uint8_t *b = malloc(n);
    if (fread(b, 1, n, fp) != (size_t)n) { fclose(fp); free(b); return -1; }
    fclose(fp);
    if (memcmp(b, "XBEH", 4)) { free(b); return -1; }
    uint32_t base = rd32(b, 0x104), hdr = rd32(b, 0x108), nsec = rd32(b, 0x11C), sh = rd32(b, 0x120) - base;
    memcpy(g_mem + base, b, hdr);                          /* the header is mapped at the base address */
    for (uint32_t i = 0; i < nsec; i++) {
        const uint8_t *s = b + sh + i * 56;
        uint32_t va = rd32(s, 4), vsize = rd32(s, 8), raw = rd32(s, 12), rawsize = rd32(s, 16);
        memcpy(g_mem + va, b + raw, rawsize < vsize ? rawsize : vsize);   /* the rest stays zero */
    }
    free(b);
    return 0;
}

GuestFn guest_lookup(uint32_t va) {
    uint32_t lo = 0, hi = g_lifted_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (g_lifted[mid].va < va) lo = mid + 1; else hi = mid;
    }
    return lo < g_lifted_count && g_lifted[lo].va == va ? g_lifted[lo].fn : NULL;
}

/* The kernel (runtime/kernel.c) replaces these; the tests run without it. */
__attribute__((weak)) void kernel_call(Cpu *c, uint32_t target) { x86_fault(c, target, "kernel call without a kernel"); }
__attribute__((weak)) void kernel_dump_trace(void) { }
__thread uint32_t guest_spins;
/* A polling loop's turn to let other guest threads run: the kernel gives up the guest lock (weak: no-op in tests) */
__attribute__((weak)) void guest_spin_yield(void) { guest_spins = 0; }

/* Host functions with a guest address, for vtables of objects the runtime hands to guest code */
#define HOSTFN_MAX 1024
static GuestFn hostfns[HOSTFN_MAX];
static uint32_t nhostfns;
uint32_t guest_host_fn(GuestFn fn) {
    for (uint32_t i = 0; i < nhostfns; i++) if (hostfns[i] == fn) return HOSTFN_BASE + 16 * i;
    if (nhostfns == HOSTFN_MAX) { fprintf(stderr, "too many host functions\n"); exit(1); }
    hostfns[nhostfns] = fn;
    return HOSTFN_BASE + 16 * nhostfns++;
}

/* setjmp records, per host thread (x86.h). A record is keyed by the guest esp at the setjmp call (pointing at the
 * return address) and that return address; the guest longjmp leaves esp 4 above it. A newer record at the same esp
 * replaces an older one (its frame is gone); the oldest is dropped when the table is full. */
#define SJ_MAX 32
static __thread struct { uint32_t esp, ret; jmp_buf jb; } sj[SJ_MAX];
static __thread unsigned sj_n;
jmp_buf *guest_setjmp_record(uint32_t esp, uint32_t ret) {
    unsigned i;
    for (i = 0; i < sj_n && i < SJ_MAX; i++) if (sj[i].esp == esp) break;
    if (i == SJ_MAX || i >= sj_n) i = sj_n++ % SJ_MAX;
    sj[i].esp = esp; sj[i].ret = ret;
    return &sj[i].jb;
}
static void guest_longjmp_to(Cpu *c, uint32_t target) {
    for (unsigned i = 0; i < sj_n && i < SJ_MAX; i++)
        if (sj[i].ret == target && sj[i].esp + 4 == c->esp) {
            sj[i].esp = 0;                                    /* each one taken once: a new setjmp records again */
            longjmp(sj[i].jb, 1);
        }
}

void guest_call(Cpu *c, uint32_t target) {
    if (target >= KSHIM_BASE && target < KSHIM_END) { kernel_call(c, target); return; }
    if (target >= HOSTFN_BASE && target < HOSTFN_BASE + 16 * nhostfns && !(target & 15)) {
        hostfns[(target - HOSTFN_BASE) / 16](c); return;
    }
    GuestFn fn = guest_lookup(target);
    if (!fn) {
        guest_longjmp_to(c, target);                          /* a guest longjmp back to a setjmp call site */
        x86_fault(c, target, "call to a function that is not lifted");
    }
    fn(c);
}

uint64_t guest_rdtsc(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 733333333u + (uint64_t)ts.tv_nsec * 733u / 1000u;
}

/* No device behind any port yet. D3D's miniport writes 1 to 0x80C0 at start-up and reads it in its interrupt
 * routine (an SMC/ACPI register in the MCPX's I/O space; inferred from the code at 0x197D2C and 0x19877C). */
__attribute__((weak)) uint32_t guest_port_in(Cpu *c, uint16_t port, int size) { (void)c; (void)port; (void)size; return 0; }
__attribute__((weak)) void guest_port_out(Cpu *c, uint16_t port, int size, uint32_t v) { (void)c; (void)port; (void)size; (void)v; }

/* The guest call chain, read from the host stack: lifted functions are host functions named f_XXXXXXXX */
void guest_backtrace(void) {
    void *pcs[128];
    int n = backtrace(pcs, 128);
    fprintf(stderr, "  guest call chain (innermost first):");
    for (int i = 0; i < n; i++) {
        Dl_info di;
        if (dladdr(pcs[i], &di) && di.dli_sname && (di.dli_sname[0] == 'f' || di.dli_sname[0] == 'o') && di.dli_sname[1] == '_')
            fprintf(stderr, " %s", di.dli_sname + 2);
    }
    fprintf(stderr, "\n");
}

void x86_fault(Cpu *c, uint32_t va, const char *what) {
    fprintf(stderr, "guest fault at 0x%08X: %s\n  eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n",
            va, what, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    fprintf(stderr, "  stack:");
    for (int i = 0; i < 8; i++) fprintf(stderr, " %08X", R32(c->esp + 4 * i));
    fprintf(stderr, "\n");
    guest_backtrace();
    kernel_dump_trace();
    abort();
}
