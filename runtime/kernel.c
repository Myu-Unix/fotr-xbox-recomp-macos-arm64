/* The Xbox kernel exports the XBE imports, as host code. No game code here.
 *
 * Model (see docs/runtime.md):
 * - Guest threads are host pthreads. One global lock (the guest lock, `gil`) is held by whichever thread runs
 *   guest code; a thread gives it up only inside the kernel, while it waits, sleeps or yields. So guest code
 *   never runs concurrently, and `lock`-prefixed instructions need no host atomics yet.
 * - Every kernel structure the guest can see (KPCR, KTHREAD, events, critical sections, the exported
 *   variables) lives in guest memory with its Xbox layout. Waits test the dispatcher header's SignalState in
 *   guest memory, so an object the guest builds itself (a KEVENT in a struct) works like one from NtCreateEvent.
 * - Every change a waiter could be waiting for broadcasts `gcond`, whose mutex is the guest lock.
 * - File names are mapped onto the host: \Device\CdRom0 onto the disc directory, the hard disk partitions onto
 *   a writable directory.
 */
#include "kernel.h"
#include "widescreen.h"
#include "debuglog.h"
#include "guest.h"
#include "fotr_perf.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* ---------------------------------------------------------------- status codes, constants */
#define STATUS_SUCCESS                0x00000000u
#define STATUS_TIMEOUT                0x00000102u
#define STATUS_PENDING                0x00000103u
#define STATUS_OBJECT_NAME_EXISTS     0x40000000u
#define STATUS_NO_MORE_FILES          0x80000006u
#define STATUS_UNSUCCESSFUL           0xC0000001u
#define STATUS_NOT_IMPLEMENTED        0xC0000002u
#define STATUS_INVALID_HANDLE         0xC0000008u
#define STATUS_INVALID_PARAMETER      0xC000000Du
#define STATUS_END_OF_FILE            0xC0000011u
#define STATUS_NO_MEMORY              0xC0000017u
#define STATUS_CONFLICTING_ADDRESSES  0xC0000018u
#define STATUS_ACCESS_DENIED          0xC0000022u
#define STATUS_OBJECT_TYPE_MISMATCH   0xC0000024u
#define STATUS_OBJECT_NAME_INVALID    0xC0000033u
#define STATUS_OBJECT_NAME_NOT_FOUND  0xC0000034u
#define STATUS_OBJECT_NAME_COLLISION  0xC0000035u
#define STATUS_OBJECT_PATH_NOT_FOUND  0xC000003Au
#define STATUS_FILE_IS_A_DIRECTORY    0xC00000BAu
#define STATUS_NOT_A_DIRECTORY        0xC0000103u
#define STATUS_DIRECTORY_NOT_EMPTY    0xC0000101u

/* guest address space (docs/runtime.md) */
#define VM_LO     0x00300000u      /* NtAllocateVirtualMemory: above the XBE image (ends at 0x204200) */
#define VM_HI     0x7FFF0000u
#define CONT_LO   0x80100000u      /* MmAllocateContiguousMemory: 0x80000000 + physical, 1-64 MiB */
#define CONT_HI   0x84000000u
#define POOL_LO   0xD0000000u      /* ExAllocatePool */
#define POOL_HI   0xE0000000u
#define KDATA_LO  0xFE000000u      /* kernel variables and structures (bump allocated, never freed) */
#define KDATA_HI  0xFE800000u

static char g_disc[PATH_MAX], g_hdd[PATH_MAX];

/* Host time per operation kind, for FOTR_FPSLOG's long-frame lines (runtime/fotr_perf.h, runtime/framerate.c) */
double fotr_perf_t[PERF_N];
unsigned fotr_perf_n[PERF_N];
static int g_trace;

/* ---------------------------------------------------------------- guest lock, threads */
static pthread_mutex_t gil = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gcond = PTHREAD_COND_INITIALIZER;

typedef struct GThread {
    Cpu cpu;
    uint32_t kthread, kpcr, stack_lo, stack_base, tls;
    uint32_t start, ctx, sysroutine, id;
    int suspend;
    jmp_buf exit_jb;
} GThread;

static _Thread_local GThread *cur;
static GThread *all_threads[64];          /* for the SIGUSR1 register dump */
static int nall_threads;
static int g_threads_live;
static uint32_t g_next_tid = 1;

static void broadcast(void) { pthread_cond_broadcast(&gcond); }

/* Wait on gcond until deadline (host CLOCK_REALTIME ns; 0: forever). Returns 0 on timeout. */
static int gwait(uint64_t deadline) {
    if (!deadline) { pthread_cond_wait(&gcond, &gil); return 1; }
    struct timespec ts = { (time_t)(deadline / 1000000000u), (long)(deadline % 1000000000u) };
    return pthread_cond_timedwait(&gcond, &gil, &ts) != ETIMEDOUT;
}

static uint64_t now_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static uint64_t mono_ns(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}
static uint64_t g_boot_ns;

/* Xbox system time: 100 ns units since 1601 */
static uint64_t system_time(void) { return now_ns() / 100 + 116444736000000000ull; }

/* A wait timeout (PLARGE_INTEGER, NULL = forever) as a host deadline; *zero if it does not wait at all. */
static uint64_t deadline_of(uint32_t p, int *poll) {
    *poll = 0;
    if (!p) return 0;
    int64_t t = (int64_t)R64(p);
    uint64_t now = now_ns();
    if (t == 0) { *poll = 1; return now; }
    if (t < 0) return now + (uint64_t)(-t) * 100;
    uint64_t sys = system_time();
    if ((uint64_t)t <= sys) { *poll = 1; return now; }
    return now + ((uint64_t)t - sys) * 100;
}

/* ---------------------------------------------------------------- guest memory allocators */
typedef struct { uint32_t a, n; } Block;
typedef struct { uint32_t lo, hi; Block *b; int count, cap; } Arena;
static Arena vm = { VM_LO, VM_HI }, cont = { CONT_LO, CONT_HI }, pool = { POOL_LO, POOL_HI };
static uint32_t kdata_top = KDATA_LO;

static int arena_find(Arena *ar, uint32_t a) {
    for (int i = 0; i < ar->count; i++) if (ar->b[i].a == a) return i;
    return -1;
}
static int arena_containing(Arena *ar, uint32_t a) {
    for (int i = 0; i < ar->count; i++) if (a >= ar->b[i].a && a - ar->b[i].a < ar->b[i].n) return i;
    return -1;
}
static void arena_insert(Arena *ar, uint32_t a, uint32_t n) {
    if (ar->count == ar->cap) { ar->cap = ar->cap ? ar->cap * 2 : 64; ar->b = realloc(ar->b, ar->cap * sizeof(Block)); }
    int i = 0;
    while (i < ar->count && ar->b[i].a < a) i++;
    memmove(ar->b + i + 1, ar->b + i, (ar->count - i) * sizeof(Block));
    ar->b[i] = (Block){ a, n }; ar->count++;
}
/* First fit in [lo, hi) at the given alignment; at a fixed address if want != 0. 0 on failure. */
static uint32_t arena_alloc(Arena *ar, uint32_t n, uint32_t align, uint32_t lo, uint32_t hi, uint32_t want) {
    if (lo < ar->lo) lo = ar->lo;
    if (hi > ar->hi || hi == 0) hi = ar->hi;
    uint64_t p = want ? want : ((uint64_t)lo + align - 1) / align * align;
    for (int i = 0; i <= ar->count; i++) {
        uint64_t gap_end = i < ar->count ? ar->b[i].a : hi;
        if (i < ar->count && (uint64_t)ar->b[i].a + ar->b[i].n <= p) continue;
        if (p + n <= gap_end && p + n <= hi) { arena_insert(ar, (uint32_t)p, n); return (uint32_t)p; }
        if (want) return 0;
        if (i < ar->count) p = ((uint64_t)ar->b[i].a + ar->b[i].n + align - 1) / align * align;
    }
    return 0;
}
static void arena_remove(Arena *ar, int i) {
    memmove(ar->b + i, ar->b + i + 1, (ar->count - i - 1) * sizeof(Block)); ar->count--;
}

/* Zero a guest range, dropping the host pages it covers whole. */
static void guest_zero(uint32_t a, uint32_t n) {
    const uint32_t hp = 16384;
    uint32_t lo = (a + hp - 1) & ~(hp - 1), hi = (a + n) & ~(hp - 1);
    if (hi > lo + hp * 4) {
        memset(g_mem + a, 0, lo - a);
        mmap(g_mem + lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED | MAP_NORESERVE, -1, 0);
        memset(g_mem + hi, 0, a + n - hi);
    } else memset(g_mem + a, 0, n);
}

uint32_t kernel_data_alloc(uint32_t size, uint32_t align) {
    uint32_t a = (kdata_top + align - 1) & ~(align - 1);
    if (a + size > KDATA_HI) { fprintf(stderr, "kernel data region full\n"); exit(1); }
    kdata_top = a + size;
    memset(g_mem + a, 0, size);
    return a;
}

/* ---------------------------------------------------------------- handles */
enum { H_FREE, H_OBJECT, H_FILE, H_DIR, H_SYMLINK };
typedef struct {
    int kind;
    uint32_t obj;           /* H_OBJECT: guest address of the dispatcher object */
    int fd;                 /* H_FILE */
    DIR *dir;               /* H_DIR (enumeration) */
    char *mask;             /* H_DIR: the NtQueryDirectoryFile mask of the enumeration */
    char *xpath;            /* the Xbox path it was opened with (for opens relative to it), or the link target */
    char *hpath;            /* host path */
} Handle;
#define NHANDLES 8192
static Handle handles[NHANDLES];

static uint32_t handle_new(int kind) {
    for (int i = 1; i < NHANDLES; i++)
        if (handles[i].kind == H_FREE) {
            memset(&handles[i], 0, sizeof handles[i]); handles[i].kind = kind; handles[i].fd = -1;
            return (uint32_t)i * 4;
        }
    fprintf(stderr, "out of handles\n"); exit(1);
}
static Handle *handle_get(uint32_t h) {
    uint32_t i = h / 4;
    if (h & 3 || i == 0 || i >= NHANDLES || handles[i].kind == H_FREE) return NULL;
    return &handles[i];
}

/* ---------------------------------------------------------------- dispatcher objects */
/* DISPATCHER_HEADER: Type (byte 0), SignalState (dword 4). Types: 0 notification event, 1 synchronization event,
 * 2 mutant, 5 semaphore, 6 thread, 8/9 notification/synchronization timer. */
static int obj_signaled(uint32_t o) {
    uint8_t type = R8(o);
    int32_t st = (int32_t)R32(o + 4);
    if (type == 2) return st > 0 || R32(o + 0x18) == cur->kthread;   /* KMUTANT: owner at 0x18 */
    return st > 0;
}
static void obj_acquire(uint32_t o) {
    uint8_t type = R8(o);
    if (type == 1 || type == 9) W32(o + 4, 0);
    else if (type == 5) W32(o + 4, R32(o + 4) - 1);
    else if (type == 2) { W32(o + 4, R32(o + 4) - 1); W32(o + 0x18, cur->kthread); }
}

/* Wait for any (or all) of n objects. Returns STATUS_WAIT_0 + i, or STATUS_TIMEOUT. */
static uint32_t wait_objects(const uint32_t *objs, int n, int all, uint32_t timeout_p) {
    int poll; uint64_t dl = deadline_of(timeout_p, &poll);
    for (;;) {
        if (all) {
            int ok = 1;
            for (int i = 0; i < n; i++) ok &= obj_signaled(objs[i]);
            if (ok) { for (int i = 0; i < n; i++) obj_acquire(objs[i]); return STATUS_SUCCESS; }
        } else {
            for (int i = 0; i < n; i++)
                if (obj_signaled(objs[i])) { obj_acquire(objs[i]); return STATUS_SUCCESS + (uint32_t)i; }
        }
        if (poll) return STATUS_TIMEOUT;
        if (!gwait(dl) && now_ns() >= dl) poll = 1;    /* one more check after the deadline */
    }
}

static uint32_t handle_object(uint32_t h) {
    if (h == 0xFFFFFFFEu) return cur->kthread;     /* NtCurrentThread() */
    Handle *hd = handle_get(h);
    return hd && hd->kind == H_OBJECT ? hd->obj : 0;
}

/* ---------------------------------------------------------------- kernel exports: argument access */
#define ARG(i) R32(c->esp + 4 + 4 * (i))
typedef void (*Shim)(Cpu *c);

static void fatal(Cpu *c, const char *fmt, ...) __attribute__((noreturn, format(printf, 2, 3)));
static void fatal(Cpu *c, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    fprintf(stderr, "kernel: "); vfprintf(stderr, fmt, ap); fprintf(stderr, "\n");
    va_end(ap);
    kernel_dump_trace();
    fprintf(stderr, "  called from 0x%08X, esp=%08X\n", R32(c->esp), c->esp);
    guest_backtrace();
    exit(3);
}

static void rd_str(uint32_t a, char *out, size_t cap) {       /* guest C string */
    size_t i = 0;
    if (a) for (; i + 1 < cap && R8(a + i); i++) out[i] = (char)R8(a + i);
    out[i] = 0;
}
static void rd_ansi(uint32_t s, char *out, size_t cap) {      /* guest ANSI_STRING {Length, MaximumLength, Buffer} */
    size_t n = s ? R16(s) : 0, i = 0;
    uint32_t b = s ? R32(s + 4) : 0;
    for (; i < n && i + 1 < cap; i++) out[i] = (char)R8(b + i);
    out[i] = 0;
}

/* ---------------------------------------------------------------- debug output: a printf over the guest stack */
static void guest_format(char *out, size_t cap, uint32_t fmt, uint32_t args) {
    size_t o = 0;
    char spec[32], tmp[512];
    #define PUT(ch) do { if (o + 1 < cap) out[o++] = (ch); } while (0)
    for (uint32_t p = fmt; R8(p); p++) {
        char ch = (char)R8(p);
        if (ch != '%') { PUT(ch); continue; }
        size_t s = 0; spec[s++] = '%';
        p++;
        while (strchr("-+ #0123456789.", (char)R8(p)) && s < 20) spec[s++] = (char)R8(p++);
        int l = 0;
        while (R8(p) == 'l' || R8(p) == 'h' || R8(p) == 'I') { if (R8(p) == 'l') l++; p++; }
        char conv = (char)R8(p);
        if (!conv) break;
        tmp[0] = 0;
        switch (conv) {
        case 'd': case 'i': case 'u': case 'x': case 'X': case 'c': case 'o':
            spec[s++] = conv; spec[s] = 0;
            snprintf(tmp, sizeof tmp, spec, R32(args)); args += 4; break;
        case 'p': snprintf(tmp, sizeof tmp, "%08X", R32(args)); args += 4; break;
        case 's': case 'S': {
            char str[400]; rd_str(R32(args), str, sizeof str); args += 4;
            spec[s++] = 's'; spec[s] = 0; snprintf(tmp, sizeof tmp, spec, str); break; }
        case 'f': case 'g': case 'e': {
            double d; uint64_t q = R64(args); memcpy(&d, &q, 8); args += 8;
            spec[s++] = conv; spec[s] = 0; snprintf(tmp, sizeof tmp, spec, d); break; }
        case '%': strcpy(tmp, "%"); break;
        default: snprintf(tmp, sizeof tmp, "%%%c", conv);
        }
        (void)l;
        for (char *t = tmp; *t; t++) PUT(*t);
    }
    out[o] = 0;
    #undef PUT
}

/* ---------------------------------------------------------------- the trace of kernel calls */
static struct { const char *name; uint32_t ret, a0, a1; } trace_ring[32];
static unsigned trace_pos;
void kernel_dump_trace_to(FILE *f) {
    fprintf(f, "last kernel calls, all threads (oldest first):\n");
    for (unsigned i = 0; i < 32; i++) {
        unsigned k = (trace_pos + i) % 32;
        if (trace_ring[k].name)
            fprintf(f, "  %-32s from 0x%08X (%08X, %08X)\n", trace_ring[k].name, trace_ring[k].ret,
                    trace_ring[k].a0, trace_ring[k].a1);
    }
}
void kernel_dump_trace(void) { kernel_dump_trace_to(stderr); }

/* ================================================================ the exports */
#define SHIM(name) static void k_##name(Cpu *c)

/* ---- debugging, firmware */
SHIM(DbgPrint) {
    char buf[1024]; guest_format(buf, sizeof buf, ARG(0), c->esp + 8);
    size_t n = strlen(buf);
    debuglog_add("DbgPrint", buf);
    if (!n || buf[n - 1] != '\n') debuglog_add("DbgPrint", "\n");
    c->eax = 0;
}
SHIM(DbgBreakPoint) { fprintf(stderr, "[DbgBreakPoint]\n"); }
SHIM(HalReturnToFirmware) {
    fprintf(stderr, "HalReturnToFirmware(%u): the title asked to leave (reboot or dashboard)\n", ARG(0));
    kernel_dump_trace();
    exit(0);
}
SHIM(KeBugCheck) { fatal(c, "KeBugCheck(0x%08X)", ARG(0)); }
SHIM(HalInitiateShutdown) { fprintf(stderr, "HalInitiateShutdown\n"); exit(0); }
SHIM(HalIsResetOrShutdownPending) { c->eax = 0; }
SHIM(HalRegisterShutdownNotification) { c->eax = 0; }

/* ---- IRQL (fastcall: new IRQL in cl, old one returned in al) */
SHIM(KfRaiseIrql) { uint8_t o = R8(cur->kpcr + 0x24); W8(cur->kpcr + 0x24, (uint8_t)c->ecx); c->eax = o; }
SHIM(KfLowerIrql) { W8(cur->kpcr + 0x24, (uint8_t)c->ecx); }
SHIM(KeRaiseIrqlToDpcLevel) { uint8_t o = R8(cur->kpcr + 0x24); W8(cur->kpcr + 0x24, 2); c->eax = o; }

/* ---- pool, virtual and contiguous memory */
SHIM(ExAllocatePoolWithTag) {
    uint32_t n = (ARG(0) + 15) & ~15u, a = arena_alloc(&pool, n ? n : 16, 16, 0, 0, 0);
    if (a) memset(g_mem + a, 0, n);
    c->eax = a;
}
SHIM(ExAllocatePool) { k_ExAllocatePoolWithTag(c); }
SHIM(ExFreePool) {
    int i = arena_find(&pool, ARG(0));
    if (i < 0) fatal(c, "ExFreePool(0x%08X): not a pool block", ARG(0));
    arena_remove(&pool, i);
}
SHIM(ExQueryPoolBlockSize) { int i = arena_find(&pool, ARG(0)); c->eax = i < 0 ? 0 : pool.b[i].n; }

SHIM(NtAllocateVirtualMemory) {
    uint32_t pbase = ARG(0), psize = ARG(2), type = ARG(3);
    uint32_t base = R32(pbase), size = R32(psize);
    if (g_trace > 2) fprintf(stderr, "[kernel]   NtAllocateVirtualMemory base %08X size %08X type %X\n", base, size, type);
    if (!size) { c->eax = STATUS_INVALID_PARAMETER; return; }
    if ((type & 0x2000) || ((type & 0x1000) && !base)) {   /* MEM_RESERVE, or MEM_COMMIT at no address (both) */
        uint32_t want = base & ~0xFFFFu, n = ((base + size + 0xFFF) & ~0xFFFu) - want;
        if (!base) n = (size + 0xFFF) & ~0xFFFu;
        uint32_t a = arena_alloc(&vm, (n + 0xFFFF) & ~0xFFFFu, 0x10000, 0, 0, base ? want : 0);
        if (!a) { c->eax = base ? STATUS_CONFLICTING_ADDRESSES : STATUS_NO_MEMORY; return; }
        W32(pbase, a); W32(psize, n);
    } else if (type & 0x1000) {                            /* commit inside a reservation */
        if (!base || arena_containing(&vm, base) < 0) { c->eax = STATUS_CONFLICTING_ADDRESSES; return; }
        uint32_t lo = base & ~0xFFFu, hi = (base + size + 0xFFF) & ~0xFFFu;
        W32(pbase, lo); W32(psize, hi - lo);
    } else { c->eax = STATUS_INVALID_PARAMETER; return; }
    c->eax = STATUS_SUCCESS;
}
SHIM(NtFreeVirtualMemory) {
    uint32_t pbase = ARG(0), psize = ARG(1), type = ARG(2), base = R32(pbase);
    int i = arena_containing(&vm, base);
    if (i < 0) { c->eax = STATUS_INVALID_PARAMETER; return; }
    if (type & 0x8000) {                                   /* MEM_RELEASE: the whole reservation */
        Block b = vm.b[i];
        guest_zero(b.a, b.n); arena_remove(&vm, i);
        W32(pbase, b.a); W32(psize, b.n);
    } else {                                               /* MEM_DECOMMIT: contents are lost */
        uint32_t size = R32(psize), lo = base & ~0xFFFu;
        uint32_t hi = size ? (base + size + 0xFFF) & ~0xFFFu : vm.b[i].a + vm.b[i].n;
        guest_zero(lo, hi - lo); W32(pbase, lo); W32(psize, hi - lo);
    }
    c->eax = STATUS_SUCCESS;
}
SHIM(NtQueryVirtualMemory) {          /* MEMORY_BASIC_INFORMATION */
    uint32_t a = ARG(0), mbi = ARG(1);
    int i = arena_containing(&vm, a);
    if (i >= 0) {
        uint32_t pg = a & ~0xFFFu;
        W32(mbi, pg); W32(mbi + 4, vm.b[i].a); W32(mbi + 8, 4); W32(mbi + 12, vm.b[i].a + vm.b[i].n - pg);
        W32(mbi + 16, 0x1000); W32(mbi + 20, 4); W32(mbi + 24, 0x20000);
    } else {
        W32(mbi, a & ~0xFFFu); W32(mbi + 4, 0); W32(mbi + 8, 0); W32(mbi + 12, 0x1000);
        W32(mbi + 16, 0x10000); W32(mbi + 20, 1); W32(mbi + 24, 0);    /* MEM_FREE, PAGE_NOACCESS */
    }
    c->eax = STATUS_SUCCESS;
}

static uint32_t contiguous(uint32_t n, uint32_t lo, uint32_t hi, uint32_t align) {
    if (align < 0x1000) align = 0x1000;
    n = (n + 0xFFF) & ~0xFFFu;
    uint32_t a = arena_alloc(&cont, n, align, lo | 0x80000000u, hi >= 0x7FFFFFFFu ? 0 : (hi | 0x80000000u) + 1, 0);
    if (a) memset(g_mem + a, 0, n);
    return a;
}
SHIM(MmAllocateContiguousMemory) { c->eax = contiguous(ARG(0), 0, 0xFFFFFFFFu, 0x1000); }
SHIM(MmAllocateContiguousMemoryEx) { c->eax = contiguous(ARG(0), ARG(1), ARG(2), ARG(3)); }
SHIM(MmFreeContiguousMemory) {
    int i = arena_find(&cont, ARG(0));
    if (i < 0) fatal(c, "MmFreeContiguousMemory(0x%08X): not allocated", ARG(0));
    arena_remove(&cont, i);
}
SHIM(MmQueryAllocationSize) {
    int i = arena_containing(&cont, ARG(0));
    if (i < 0) i = -1, c->eax = 0; else c->eax = cont.b[i].n;
    if (i < 0) { int j = arena_containing(&vm, ARG(0)); c->eax = j < 0 ? 0 : vm.b[j].n; }
}
SHIM(MmGetPhysicalAddress) { c->eax = guest_to_phys(ARG(0)); }
SHIM(MmPersistContiguousMemory) { }
SHIM(MmQueryAddressProtect) { c->eax = 4; }             /* PAGE_READWRITE */
SHIM(MmSetAddressProtect) { }
SHIM(MmLockUnlockBufferPages) { }
SHIM(MmLockUnlockPhysicalPage) { }

/* ---- strings, memory */
SHIM(RtlInitAnsiString) {
    uint32_t d = ARG(0), s = ARG(1), n = 0;
    if (s) while (R8(s + n)) n++;
    W16(d, (uint16_t)n); W16(d + 2, (uint16_t)(s ? n + 1 : 0)); W32(d + 4, s);
}
SHIM(RtlEqualString) {
    uint32_t a = ARG(0), b = ARG(1), ci = ARG(2) & 0xFF;
    uint16_t n = R16(a);
    int eq = n == R16(b);
    for (uint16_t i = 0; eq && i < n; i++) {
        int x = R8(R32(a + 4) + i), y = R8(R32(b + 4) + i);
        if (ci) { x = toupper(x); y = toupper(y); }
        eq = x == y;
    }
    c->eax = (uint32_t)eq;
}
SHIM(RtlAnsiStringToUnicodeString) {
    uint32_t d = ARG(0), s = ARG(1), alloc = ARG(2) & 0xFF, n = R16(s);
    if (alloc) {
        uint32_t a = arena_alloc(&pool, (n * 2 + 2 + 15) & ~15u, 16, 0, 0, 0);
        if (!a) { c->eax = STATUS_NO_MEMORY; return; }
        W32(d + 4, a); W16(d + 2, (uint16_t)(n * 2 + 2));
    } else if (R16(d + 2) < n * 2) { c->eax = 0x80000005u; return; }   /* STATUS_BUFFER_OVERFLOW */
    for (uint32_t i = 0; i < n; i++) W16(R32(d + 4) + 2 * i, R8(R32(s + 4) + i));
    if (R16(d + 2) >= n * 2 + 2) W16(R32(d + 4) + 2 * n, 0);
    W16(d, (uint16_t)(n * 2));
    c->eax = STATUS_SUCCESS;
}
SHIM(RtlUnicodeStringToAnsiString) {
    uint32_t d = ARG(0), s = ARG(1), alloc = ARG(2) & 0xFF, n = R16(s) / 2;
    if (alloc) {
        uint32_t a = arena_alloc(&pool, (n + 1 + 15) & ~15u, 16, 0, 0, 0);
        if (!a) { c->eax = STATUS_NO_MEMORY; return; }
        W32(d + 4, a); W16(d + 2, (uint16_t)(n + 1));
    } else if (R16(d + 2) < n) { c->eax = 0x80000005u; return; }
    for (uint32_t i = 0; i < n; i++) { uint16_t ch = R16(R32(s + 4) + 2 * i); W8(R32(d + 4) + i, ch < 256 ? (uint8_t)ch : '?'); }
    if (R16(d + 2) > n) W8(R32(d + 4) + n, 0);
    W16(d, (uint16_t)n);
    c->eax = STATUS_SUCCESS;
}
SHIM(RtlCompareMemoryUlong) {
    uint32_t s = ARG(0), n = ARG(1) & ~3u, pat = ARG(2), i = 0;
    while (i < n && R32(s + i) == pat) i += 4;
    c->eax = i;
}
SHIM(RtlNtStatusToDosError) {
    uint32_t s = ARG(0), e;
    switch (s) {
    case STATUS_SUCCESS: e = 0; break;
    case STATUS_TIMEOUT: e = 1460; break;                       /* ERROR_TIMEOUT */
    case STATUS_PENDING: e = 997; break;                        /* ERROR_IO_PENDING */
    case STATUS_NO_MORE_FILES: e = 18; break;
    case STATUS_INVALID_HANDLE: e = 6; break;
    case STATUS_INVALID_PARAMETER: e = 87; break;
    case STATUS_END_OF_FILE: e = 38; break;
    case STATUS_NO_MEMORY: e = 8; break;
    case STATUS_ACCESS_DENIED: e = 5; break;
    case STATUS_OBJECT_NAME_NOT_FOUND: e = 2; break;
    case STATUS_OBJECT_PATH_NOT_FOUND: e = 3; break;
    case STATUS_OBJECT_NAME_COLLISION: e = 183; break;          /* ERROR_ALREADY_EXISTS */
    case STATUS_DIRECTORY_NOT_EMPTY: e = 145; break;
    case STATUS_NOT_IMPLEMENTED: e = 1; break;
    default: e = 317;                                           /* ERROR_MR_MID_NOT_FOUND */
    }
    c->eax = e;
}

/* ---- time */
SHIM(KeQuerySystemTime) { W64(ARG(0), system_time()); }
/* TIME_FIELDS: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday (shorts) */
SHIM(RtlTimeToTimeFields) {
    uint64_t t = R64(ARG(0));
    time_t s = (time_t)(t / 10000000u) - 11644473600;
    struct tm tm; gmtime_r(&s, &tm);
    uint32_t f = ARG(1);
    W16(f, (uint16_t)(tm.tm_year + 1900)); W16(f + 2, (uint16_t)(tm.tm_mon + 1)); W16(f + 4, (uint16_t)tm.tm_mday);
    W16(f + 6, (uint16_t)tm.tm_hour); W16(f + 8, (uint16_t)tm.tm_min); W16(f + 10, (uint16_t)tm.tm_sec);
    W16(f + 12, (uint16_t)(t / 10000 % 1000)); W16(f + 14, (uint16_t)tm.tm_wday);
}
SHIM(RtlTimeFieldsToTime) {
    uint32_t f = ARG(0);
    struct tm tm = {0};
    tm.tm_year = (int16_t)R16(f) - 1900; tm.tm_mon = R16(f + 2) - 1; tm.tm_mday = R16(f + 4);
    tm.tm_hour = R16(f + 6); tm.tm_min = R16(f + 8); tm.tm_sec = R16(f + 10);
    time_t s = timegm(&tm);
    W64(ARG(1), ((uint64_t)(s + 11644473600) * 1000 + R16(f + 12)) * 10000);
    c->eax = 1;
}
SHIM(KeDelayExecutionThread) {
    int poll; uint64_t dl = deadline_of(ARG(2), &poll);
    if (poll) { pthread_mutex_unlock(&gil); sched_yield(); pthread_mutex_lock(&gil); }
    else while (now_ns() < dl) gwait(dl);
    c->eax = STATUS_SUCCESS;
}
SHIM(KeStallExecutionProcessor) {
    uint32_t us = ARG(0);
    pthread_mutex_unlock(&gil); usleep(us); pthread_mutex_lock(&gil);
}
SHIM(NtYieldExecution) { pthread_mutex_unlock(&gil); sched_yield(); pthread_mutex_lock(&gil); c->eax = STATUS_SUCCESS; }

/* ---- critical sections: {DISPATCHER_HEADER Event; LockCount @0x10; RecursionCount @0x14; OwningThread @0x18} */
SHIM(RtlInitializeCriticalSection) {
    uint32_t cs = ARG(0);
    memset(g_mem + cs, 0, 0x1C); W8(cs, 1); W8(cs + 2, 4); W32(cs + 0x10, 0xFFFFFFFFu);
}
SHIM(RtlEnterCriticalSection) {
    uint32_t cs = ARG(0), me = cur->kthread;
    W32(cs + 0x10, R32(cs + 0x10) + 1);
    if (R32(cs + 0x18) == me) { W32(cs + 0x14, R32(cs + 0x14) + 1); return; }
    while (R32(cs + 0x18) != 0) gwait(0);
    W32(cs + 0x18, me); W32(cs + 0x14, 1);
}
SHIM(RtlLeaveCriticalSection) {
    uint32_t cs = ARG(0);
    W32(cs + 0x10, R32(cs + 0x10) - 1);
    if (R32(cs + 0x14) - 1 == 0) { W32(cs + 0x14, 0); W32(cs + 0x18, 0); broadcast(); }
    else W32(cs + 0x14, R32(cs + 0x14) - 1);
}
SHIM(RtlTryEnterCriticalSection) {
    uint32_t cs = ARG(0), me = cur->kthread, owner = R32(cs + 0x18);
    if (owner && owner != me) { c->eax = 0; return; }
    W32(cs + 0x10, R32(cs + 0x10) + 1);
    if (owner == me) W32(cs + 0x14, R32(cs + 0x14) + 1); else { W32(cs + 0x18, me); W32(cs + 0x14, 1); }
    c->eax = 1;
}

/* ---- events and waits */
SHIM(NtCreateEvent) {
    uint32_t ph = ARG(0), type = ARG(2), init = ARG(3) & 0xFF;
    uint32_t ev = arena_alloc(&pool, 16, 16, 0, 0, 0);
    memset(g_mem + ev, 0, 16);
    W8(ev, (uint8_t)type); W8(ev + 2, 4); W32(ev + 4, init ? 1 : 0);
    W32(ev + 8, ev + 8); W32(ev + 12, ev + 8);
    uint32_t h = handle_new(H_OBJECT); handles[h / 4].obj = ev;
    W32(ph, h);
    c->eax = STATUS_SUCCESS;
}
SHIM(KeSetEvent) {
    uint32_t ev = ARG(0); c->eax = R32(ev + 4); W32(ev + 4, 1); broadcast();
}
SHIM(NtSetEvent) {
    uint32_t ev = handle_object(ARG(0));
    if (!ev) { c->eax = STATUS_INVALID_HANDLE; return; }
    if (ARG(1)) W32(ARG(1), R32(ev + 4));
    W32(ev + 4, 1); broadcast();
    c->eax = STATUS_SUCCESS;
}
SHIM(KeWaitForSingleObject) { uint32_t o = ARG(0); c->eax = wait_objects(&o, 1, 0, ARG(4)); }
SHIM(NtWaitForSingleObjectEx) {
    uint32_t o = handle_object(ARG(0));
    if (!o) { c->eax = STATUS_INVALID_HANDLE; return; }
    c->eax = wait_objects(&o, 1, 0, ARG(3));
}
SHIM(NtWaitForSingleObject) {
    uint32_t o = handle_object(ARG(0));
    if (!o) { c->eax = STATUS_INVALID_HANDLE; return; }
    c->eax = wait_objects(&o, 1, 0, ARG(2));
}
SHIM(NtWaitForMultipleObjectsEx) {
    uint32_t n = ARG(0), hs = ARG(1), objs[64];
    if (n > 64) { c->eax = STATUS_INVALID_PARAMETER; return; }
    for (uint32_t i = 0; i < n; i++)
        if (!(objs[i] = handle_object(R32(hs + 4 * i)))) { c->eax = STATUS_INVALID_HANDLE; return; }
    c->eax = wait_objects(objs, (int)n, ARG(2) == 0, ARG(5));
}

/* ---- objects */
SHIM(ObReferenceObjectByHandle) {
    uint32_t o = handle_object(ARG(0));
    if (!o) { c->eax = STATUS_INVALID_HANDLE; return; }
    W32(ARG(2), o); c->eax = STATUS_SUCCESS;
}
SHIM(ObfDereferenceObject) { }            /* fastcall, object in ecx */
SHIM(NtClose) {
    Handle *h = handle_get(ARG(0));
    if (!h) { c->eax = STATUS_INVALID_HANDLE; return; }
    if (h->fd >= 0) close(h->fd);
    if (h->dir) closedir(h->dir);
    free(h->mask);
    free(h->xpath); free(h->hpath);
    h->kind = H_FREE;
    c->eax = STATUS_SUCCESS;
}

/* ---- threads */
static void *thread_main(void *arg);

/* A guest thread: its stack (with the TLS area at the top, as XAPI expects: StackBase - TlsDataSize), its KPCR
 * (fs), its ETHREAD. Called with the guest lock held. */
static GThread *thread_new(uint32_t stack_size, uint32_t tls_size) {
    GThread *t = calloc(1, sizeof *t);
    if (stack_size < 0x40000) stack_size = 0x40000;
    uint32_t total = (stack_size + tls_size + 0xFFFF) & ~0xFFFFu;
    t->stack_lo = arena_alloc(&vm, total, 0x10000, 0, 0, 0);
    if (!t->stack_lo) { fprintf(stderr, "no guest memory for a thread stack\n"); exit(1); }
    t->stack_base = t->stack_lo + total;
    t->tls = t->stack_base - tls_size;                         /* XapiThreadStartup: [tls] = tls + 4 */
    t->id = g_next_tid++;
    /* ETHREAD: KTHREAD (DISPATCHER_HEADER type 6 at 0, TlsData at 0x28), UniqueThread at 0x12C */
    t->kthread = kernel_data_alloc(0x140, 16);
    W8(t->kthread, 6); W8(t->kthread + 2, 0x10);
    W32(t->kthread + 8, t->kthread + 8); W32(t->kthread + 12, t->kthread + 8);
    W32(t->kthread + 0x28, t->tls);
    W32(t->kthread + 0x12C, t->id);
    /* KPCR: NT_TIB (ExceptionList 0, StackBase 4, StackLimit 8, Self 0x18), SelfPcr 0x1C, Prcb 0x20, Irql 0x24,
     * KPRCB at 0x28 (CurrentThread first) */
    t->kpcr = kernel_data_alloc(0x300, 16);
    W32(t->kpcr + 0, 0xFFFFFFFFu); W32(t->kpcr + 4, t->stack_base); W32(t->kpcr + 8, t->stack_lo);
    W32(t->kpcr + 0x18, t->kpcr); W32(t->kpcr + 0x1C, t->kpcr); W32(t->kpcr + 0x20, t->kpcr + 0x28);
    W32(t->kpcr + 0x28, t->kthread);
    t->cpu.fs_base = t->kpcr;
    if (nall_threads < 64) all_threads[nall_threads++] = t;
    t->cpu.esp = t->tls & ~15u;
    t->cpu.fcw = 0x27F;
    return t;
}

static void thread_start(GThread *t) {
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 256u << 20);                /* lifted code recurses on the host stack */
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    g_threads_live++;
    if (pthread_create(&th, &at, thread_main, t)) { perror("pthread_create"); exit(1); }
}

static void *thread_main(void *arg) {
    GThread *t = arg;
    char nm[32]; snprintf(nm, sizeof nm, "guest %u", t->id); pthread_setname_np(nm);   /* in watchdog reports */
    pthread_mutex_lock(&gil);
    cur = t;
    while (t->suspend > 0) gwait(0);
    Cpu *c = &t->cpu;
    if (!setjmp(t->exit_jb)) {
        if (t->sysroutine) {                       /* SystemRoutine(StartRoutine, StartContext), stdcall */
            PUSH32(c, t->ctx); PUSH32(c, t->start); PUSH32(c, 0xFFFFFFF0u);
            guest_call(c, t->sysroutine);
        } else {
            PUSH32(c, t->ctx); PUSH32(c, 0xFFFFFFF0u);
            guest_call(c, t->start);
        }
    }
    W32(t->kthread + 4, 1);                        /* a terminated thread is signaled */
    if (g_trace) fprintf(stderr, "[kernel] thread %u ended\n", t->id);
    g_threads_live--;
    broadcast();
    pthread_mutex_unlock(&gil);
    return NULL;
}

SHIM(PsCreateSystemThreadEx) {
    uint32_t ph = ARG(0), stack = ARG(2), tls = ARG(3), ptid = ARG(4);
    GThread *t = thread_new(stack, tls);
    t->start = ARG(5); t->ctx = ARG(6); t->suspend = ARG(7) & 0xFF ? 1 : 0; t->sysroutine = ARG(9);
    if (ph) { uint32_t h = handle_new(H_OBJECT); handles[h / 4].obj = t->kthread; W32(ph, h); }
    if (ptid) W32(ptid, t->id);
    if (g_trace) fprintf(stderr, "[kernel] thread %u: start 0x%08X(0x%08X) via 0x%08X, stack 0x%X, tls 0x%X\n",
                         t->id, t->start, t->ctx, t->sysroutine, stack, tls);
    thread_start(t);
    c->eax = STATUS_SUCCESS;
}
SHIM(PsTerminateSystemThread) { longjmp(cur->exit_jb, 1); }
SHIM(KeSetBasePriorityThread) { c->eax = 0; }

/* ---- timers and DPCs
 * KDPC: Type (short 0x13), Inserted @2, DeferredRoutine @0xC, DeferredContext @0x10, SystemArgument1/2 @0x14/0x18.
 * KTIMER: DISPATCHER_HEADER (type 8 + timer type), DueTime @0x10, Dpc @0x20, Period @0x24.
 * One host thread, itself a guest thread (stack, KPCR), expires timers and runs queued DPCs at DISPATCH_LEVEL. */
static struct { uint32_t timer; uint64_t due; } timers[256];
static int ntimers;
static uint32_t dpcq[256];
static int ndpc;
static GThread *dpc_thread;

/* Device interrupts: the KINTERRUPT connected per bus level, and the levels raised (runtime/nv2a.c) */
static uint32_t irq_objects[32], irq_pending;
static _Atomic unsigned dpc_turns;                     /* times the DPC thread has taken the guest lock */
/* The IRQL of a guest thread that gave up the lock in a polling loop (guest_spin_yield): the DPC thread then runs
 * only what would preempt it on the Xbox, service routines above that IRQL and DPCs below DISPATCH_LEVEL. */
static int preempt_irql;

static int isr_runnable(uint32_t lv, int irql) {
    uint32_t ki = irq_objects[lv];
    return !ki || !R8(ki + 0x10) || (int)R32(ki + 0xC) > irql;   /* not connected: dropped at once */
}
static int dpc_runnable(int irql) {
    for (uint32_t lv = 0; lv < 32; lv++) if ((irq_pending & (1u << lv)) && isr_runnable(lv, irql)) return 1;
    return ndpc && irql < 2;
}

static void dpc_queue(uint32_t dpc, uint32_t a1, uint32_t a2) {
    if (R8(dpc + 2)) return;                           /* already queued */
    if (ndpc == 256) { fprintf(stderr, "DPC queue full\n"); exit(1); }
    W8(dpc + 2, 1); W32(dpc + 0x14, a1); W32(dpc + 0x18, a2);
    dpcq[ndpc++] = dpc;
    broadcast();
}

/* Run the pending service routines above irql on thread t (the DPC thread), each at its own IRQL; then back to
 * the IRQL t had. Returns whether one ran. */
static int run_isrs(GThread *t, int irql) {
    int ran = 0;
    uint8_t was = R8(t->kpcr + 0x24);
    Cpu *c = &t->cpu;
    for (uint32_t lv = 0; lv < 32; lv++) {
        if (!(irq_pending & (1u << lv)) || !isr_runnable(lv, irql)) continue;
        irq_pending &= ~(1u << lv);
        ran = 1;
        uint32_t ki = irq_objects[lv];
        if (!ki || !R8(ki + 0x10)) continue;    /* not connected */
        W8(t->kpcr + 0x24, (uint8_t)R32(ki + 0xC));
        uint32_t sp = c->esp;
        PUSH32(c, R32(ki + 4)); PUSH32(c, ki); PUSH32(c, 0xFFFFFFF0u);
        guest_call(c, R32(ki));                /* stdcall BOOLEAN (Interrupt, ServiceContext) */
        c->esp = sp;
    }
    W8(t->kpcr + 0x24, was);
    return ran;
}

static void *dpc_main(void *arg) {
    GThread *t = arg;
    pthread_setname_np("guest DPC");
    pthread_mutex_lock(&gil);
    cur = t;
    Cpu *c = &t->cpu;
    for (;;) {
        dpc_turns++;
        uint64_t now = now_ns(), next = 0;
        for (int i = 0; i < ntimers; i++) {
            if (timers[i].due <= now) {
                uint32_t tm = timers[i].timer, dpc = R32(tm + 0x20), period = R32(tm + 0x24);
                W32(tm + 4, 1); broadcast();           /* signaled */
                if (period) timers[i].due = now + (uint64_t)period * 1000000u;
                else { timers[i--] = timers[--ntimers]; W8(tm + 3, 0); }
                if (dpc) dpc_queue(dpc, (uint32_t)system_time(), (uint32_t)(system_time() >> 32));
            }
        }
        for (int i = 0; i < ntimers; i++) if (!next || timers[i].due < next) next = timers[i].due;
        if (irq_pending && run_isrs(t, preempt_irql)) continue;   /* device interrupts first, at their IRQL */
        if (ndpc && preempt_irql < 2) {
            uint32_t dpc = dpcq[0];
            memmove(dpcq, dpcq + 1, --ndpc * sizeof dpcq[0]);
            W8(dpc + 2, 0);
            if (g_trace > 1) fprintf(stderr, "[kernel] DPC 0x%08X(0x%08X)\n", R32(dpc + 0xC), R32(dpc + 0x10));
            W8(t->kpcr + 0x24, 2);                     /* DISPATCH_LEVEL */
            uint32_t sp = c->esp;
            PUSH32(c, R32(dpc + 0x18)); PUSH32(c, R32(dpc + 0x14)); PUSH32(c, R32(dpc + 0x10)); PUSH32(c, dpc);
            PUSH32(c, 0xFFFFFFF0u);
            guest_call(c, R32(dpc + 0xC));             /* stdcall (Dpc, Context, Arg1, Arg2) */
            c->esp = sp;
            W8(t->kpcr + 0x24, 0);
            continue;
        }
        if (irq_pending || ndpc) {                     /* held back by preempt_irql: look again soon */
            uint64_t soon = now_ns() + 1000000u;
            if (!next || soon < next) next = soon;
        }
        gwait(next);
    }
    return NULL;
}

static void dpc_thread_start(void) {
    if (dpc_thread) return;
    dpc_thread = thread_new(0x10000, 0);
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &at, dpc_main, dpc_thread)) { perror("pthread_create"); exit(1); }
}

SHIM(KeInitializeDpc) {
    uint32_t d = ARG(0);
    memset(g_mem + d, 0, 0x1C); W16(d, 0x13); W32(d + 0xC, ARG(1)); W32(d + 0x10, ARG(2));
}
SHIM(KeInsertQueueDpc) {
    uint32_t d = ARG(0); int was = R8(d + 2);
    dpc_thread_start(); dpc_queue(d, ARG(1), ARG(2));
    c->eax = !was;
}
SHIM(KeRemoveQueueDpc) {
    uint32_t d = ARG(0); c->eax = 0;
    for (int i = 0; i < ndpc; i++)
        if (dpcq[i] == d) { memmove(dpcq + i, dpcq + i + 1, (--ndpc - i) * sizeof dpcq[0]); W8(d + 2, 0); c->eax = 1; break; }
}
/* ---- device interrupts. Vector = 0x30 + bus level (the Xbox HAL's mapping); the IRQL is not modelled beyond
 * being written to the KPCR while the service routine runs.
 * KINTERRUPT: ServiceRoutine 0, ServiceContext 4, BusInterruptLevel 8, Irql 0xC, Connected 0x10, ShareVector 0x11,
 * Mode 0x12, ServiceCount 0x14. */
SHIM(HalGetInterruptVector) {
    uint32_t level = ARG(0);
    if (ARG(1)) W8(ARG(1), (uint8_t)(0x1B - level));
    c->eax = 0x30 + level;
}
SHIM(KeInitializeInterrupt) {
    uint32_t ki = ARG(0);
    memset(g_mem + ki, 0, 0x18);
    W32(ki, ARG(1)); W32(ki + 4, ARG(2)); W32(ki + 8, ARG(3) - 0x30); W32(ki + 0xC, ARG(4) & 0xFF);
    W8(ki + 0x11, (uint8_t)ARG(6)); W8(ki + 0x12, (uint8_t)ARG(5));
}
SHIM(KeConnectInterrupt) {
    uint32_t ki = ARG(0), lv = R32(ki + 8);
    if (lv >= 32 || R8(ki + 0x10) || irq_objects[lv]) { c->eax = 0; return; }
    irq_objects[lv] = ki; W8(ki + 0x10, 1);
    dpc_thread_start();
    if (g_trace) fprintf(stderr, "[kernel] interrupt level %u connected: 0x%08X(0x%08X)\n", lv, R32(ki), R32(ki + 4));
    c->eax = 1;
}
SHIM(KeDisconnectInterrupt) {
    uint32_t ki = ARG(0), lv = R32(ki + 8);
    if (lv < 32 && irq_objects[lv] == ki) irq_objects[lv] = 0;
    c->eax = R8(ki + 0x10); W8(ki + 0x10, 0);
}
void kernel_interrupt(uint32_t level) {
    if (level < 32 && irq_objects[level]) { irq_pending |= 1u << level; broadcast(); }
}
uint32_t kernel_pool_alloc(uint32_t size) {
    uint32_t n = (size + 15) & ~15u, a = arena_alloc(&pool, n ? n : 16, 16, 0, 0, 0);
    if (!a) { fprintf(stderr, "pool exhausted\n"); exit(1); }
    memset(g_mem + a, 0, n);
    return a;
}
void kernel_pool_free(uint32_t a) { int i = arena_find(&pool, a); if (i >= 0) arena_remove(&pool, i); }
void kernel_set_event_handle(uint32_t h) {
    uint32_t ev = handle_object(h);
    if (ev) { W32(ev + 4, 1); broadcast(); }
}
void kernel_queue_dpc(uint32_t dpc) { dpc_thread_start(); dpc_queue(dpc, 0, 0); }
/* Host device threads (the PFIFO thread, timers, the vblank, the APU) take the guest lock through kernel_lock.
 * They announce themselves (gil_waiters) so that a guest thread spinning in a polling loop hands the lock over
 * instead of re-taking it at once: D3D spins on GPU progress while the PFIFO thread needs the lock to raise the
 * GPU's interrupts (NV097 NO_OPERATION notifications). */
static _Atomic int gil_waiters;
static _Atomic unsigned gil_taken;
void kernel_lock(void) {
    gil_waiters++;
    pthread_mutex_lock(&gil);
    gil_waiters--;
    gil_taken++;
}
void kernel_unlock(void) { pthread_mutex_unlock(&gil); }
/* A guest polling loop gives others a turn (runtime/x86.h, GUEST_SPIN): every 1024 passes to a waiting device
 * thread, or to the DPC thread when an interrupt or a DPC that would preempt this thread on the Xbox is pending
 * (handed over: the guest waits until the other thread has had the lock), every 65536 to anyone. The DPC thread
 * waits on gcond, not in kernel_lock, so it is not among gil_waiters. When the DPC thread itself polls, a pending
 * interrupt above its IRQL runs there and then, nested.
 * All three are needed by DSOUND's wait for a voice to stop (0x17684E: until the APU's idle-voice interrupt, ISR
 * 0x174F43, clears the voice's flag, or 500 ms): the APU thread must get the lock to raise the interrupt, then the
 * DPC thread to run the service routine, and the wait also runs inside DSOUND's DPC. Missing any of them, the
 * wait ran into its 500 ms: the freezes while walking in Bag End (docs/runtime.md). */
void guest_spin_yield(void) {
    if (cur && cur == dpc_thread && irq_pending) {
        /* The DPC thread polls (a DPC, or a service routine): a device interrupt above its IRQL preempts it there,
         * as on the Xbox, with its registers kept. DSOUND waits in its timer DPC for a voice to stop, and the
         * interrupt that reports it runs on this thread. */
        Cpu saved = cur->cpu;
        if (run_isrs(cur, R8(cur->kpcr + 0x24))) cur->cpu = saved;
    }
    if (gil_waiters > 0) {
        unsigned t = gil_taken;
        pthread_mutex_unlock(&gil);
        while (gil_waiters > 0 && gil_taken == t) sched_yield();
        pthread_mutex_lock(&gil);
    } else if (dpc_thread && cur != dpc_thread && dpc_runnable(R8(cur->kpcr + 0x24))) {
        unsigned t = dpc_turns;
        preempt_irql = R8(cur->kpcr + 0x24);
        pthread_mutex_unlock(&gil);
        for (int i = 0; i < 10000 && dpc_turns == t; i++) sched_yield();
        pthread_mutex_lock(&gil);
        preempt_irql = 0;
    } else if (guest_spins >= 0x10000u) {
        preempt_irql = cur ? R8(cur->kpcr + 0x24) : 0;
        pthread_mutex_unlock(&gil); sched_yield(); pthread_mutex_lock(&gil);
        preempt_irql = 0;
    } else {
        return;
    }
    guest_spins = 0;
}
/* KeSynchronizeExecution(Interrupt, SynchronizeRoutine, Context): the routine runs at once. Interrupt service
 * routines run on the DPC thread, which cannot run while this thread holds the guest lock. */
SHIM(KeSynchronizeExecution) {
    uint32_t sp = c->esp, ctx = ARG(2), fn = ARG(1);
    PUSH32(c, ctx); PUSH32(c, 0xFFFFFFF0u);
    guest_call(c, fn);                                 /* stdcall BOOLEAN (Context) */
    c->esp = sp;
    c->eax &= 0xFF;
}

/* ---- PCI configuration space: no device answers config writes; reads give zeros. D3D reads and rewrites the
 * NV2A's register 0x4C (bus 0, slot 1) at start-up (0x197D1C). */
SHIM(HalReadWritePCISpace) {
    uint32_t buf = ARG(3), len = ARG(4), write = ARG(5) & 0xFF;
    if (!write) memset(g_mem + buf, 0, len);
}

/* MmClaimGpuInstanceMemory(NumberOfBytes, *NumberOfPaddingBytes): the GPU's instance memory is the top of the
 * 64 MiB (the last 64 KiB pages); returns the end of that memory as a contiguous-memory address and no padding,
 * as the retail kernel does for 64 MiB. The pages are kept out of the contiguous allocator. */
SHIM(MmClaimGpuInstanceMemory) {
    uint32_t n = (ARG(0) + 0xFFF) & ~0xFFFu, top = CONT_HI;
    if (arena_containing(&cont, top - n) < 0) arena_alloc(&cont, n, 0x1000, 0, 0, top - n);
    if (ARG(1)) W32(ARG(1), 0);
    c->eax = top;
}

SHIM(KeInitializeTimerEx) {
    uint32_t t = ARG(0);
    memset(g_mem + t, 0, 0x28); W8(t, (uint8_t)(8 + ARG(1))); W8(t + 2, 10);
    W32(t + 8, t + 8); W32(t + 12, t + 8);
}
static int timer_cancel(uint32_t t) {
    for (int i = 0; i < ntimers; i++)
        if (timers[i].timer == t) { timers[i] = timers[--ntimers]; W8(t + 3, 0); return 1; }
    return 0;
}
SHIM(KeCancelTimer) { c->eax = (uint32_t)timer_cancel(ARG(0)); }
/* KeSetTimer(Timer, LARGE_INTEGER DueTime (two dwords), Dpc) */
SHIM(KeSetTimer) {
    uint32_t t = ARG(0), dpc = ARG(3);
    int64_t due = (int64_t)((uint64_t)ARG(1) | (uint64_t)ARG(2) << 32);
    int was = timer_cancel(t);
    uint64_t now = now_ns(), when;
    if (due < 0) when = now + (uint64_t)(-due) * 100;
    else { uint64_t sys = system_time(); when = (uint64_t)due > sys ? now + ((uint64_t)due - sys) * 100 : now; }
    if (ntimers == 256) fatal(c, "too many timers");
    W32(t + 4, 0); W64(t + 0x10, (uint64_t)due); W32(t + 0x20, dpc); W32(t + 0x24, 0); W8(t + 3, 1);
    timers[ntimers].timer = t; timers[ntimers++].due = when;
    dpc_thread_start(); broadcast();
    c->eax = (uint32_t)was;
}

/* ---- files */
static char *symlink_target(const char *name);

/* An Xbox object name (with the RootDirectory handle of OBJECT_ATTRIBUTES) to the host path. Returns 0 if the
 * name is on no device the runtime maps. */
static int map_path(uint32_t oa, char *xpath, size_t xcap, char *hpath, size_t hcap) {
    char name[512];
    rd_ansi(R32(oa + 4), name, sizeof name);
    uint32_t root = R32(oa);
    if (root == 0xFFFFFFFDu)                  /* ObDosDevicesDirectory(): names relative to \??\ */
        snprintf(xpath, xcap, "\\??\\%s", name);
    else if (root) {
        Handle *h = handle_get(root);
        if (!h || !h->xpath) return 0;
        snprintf(xpath, xcap, "%s%s%s", h->xpath, name[0] == '\\' ? "" : "\\", name);
    } else snprintf(xpath, xcap, "%s", name);
    return kernel_map_name(xpath, xcap, hpath, hcap);
}

/* mkdir -p: the hard disk folder (fotr.ini `hdd`, default build/hdd) may name parents that do not exist yet */
static void mkdir_parents(const char *path) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", path);
    for (char *c = p + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(p, 0755); *c = '/'; }
    mkdir(p, 0755);
}

int kernel_map_name(char *xpath, size_t xcap, char *hpath, size_t hcap) {
    /* \??\X: links */
    char tmp[600];
    if (!strncmp(xpath, "\\??\\", 4) && xpath[4] && xpath[5] == ':') {
        char link[8]; snprintf(link, sizeof link, "\\??\\%c:", toupper((unsigned char)xpath[4]));
        char *t = symlink_target(link);
        if (!t) return 0;
        snprintf(tmp, sizeof tmp, "%s%s", t, xpath + 6);
        snprintf(xpath, xcap, "%s", tmp);
    }
    size_t n = strlen(xpath);
    while (n > 1 && xpath[n - 1] == '\\') xpath[--n] = 0;
    const char *rest = NULL;
    char base[PATH_MAX];
    if (!strncasecmp(xpath, "\\Device\\CdRom0", 14) && (!xpath[14] || xpath[14] == '\\')) {
        rest = xpath + 14; snprintf(base, sizeof base, "%s", g_disc);
    } else if (!strncasecmp(xpath, "\\Device\\Harddisk0\\Partition", 27) && xpath[27] >= '0' && xpath[27] <= '9' &&
               (!xpath[28] || xpath[28] == '\\')) {
        rest = xpath + 28; mkdir_parents(g_hdd);
        if (xpath[27] == '0') {
            /* Partition0 is the raw disk: a sparse file of zeros (the cache partition table is at 0x800) */
            if (*rest) return 0;
            snprintf(hpath, hcap, "%s/partition0.raw", g_hdd);
            int fd = open(hpath, O_RDWR | O_CREAT, 0644);
            struct stat st;
            if (fd >= 0 && !fstat(fd, &st) && st.st_size == 0) ftruncate(fd, 8 << 20);
            if (fd >= 0) close(fd);
            return 1;
        }
        snprintf(base, sizeof base, "%s/partition%c", g_hdd, xpath[27]); mkdir(base, 0755);
    } else return 0;
    snprintf(hpath, hcap, "%s%s", base, rest);
    for (char *p = hpath + strlen(base); *p; p++) if (*p == '\\') *p = '/';
    return 1;
}

static void iosb(uint32_t p, uint32_t status, uint32_t info) { if (p) { W32(p, status); W32(p + 4, info); } }

static uint64_t to_nt_time(struct timespec ts) {
    return ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull + (uint64_t)ts.tv_nsec / 100;
}
/* FILE_NETWORK_OPEN_INFORMATION: 4 times, AllocationSize, EndOfFile, FileAttributes (56 bytes) */
static void put_network_info(uint32_t p, const struct stat *st) {
    uint64_t t = to_nt_time(st->st_mtimespec);
    W64(p, t); W64(p + 8, t); W64(p + 16, t); W64(p + 24, t);
    W64(p + 32, ((uint64_t)st->st_size + 0x3FFF) & ~0x3FFFull); W64(p + 40, (uint64_t)st->st_size);
    W32(p + 48, S_ISDIR(st->st_mode) ? 0x10 : 0x80);       /* DIRECTORY / NORMAL */
    W32(p + 52, 0);
}

static int under_disc(const char *hpath) { return !strncmp(hpath, g_disc, strlen(g_disc)); }

/* fotr.ini `bilbo = 1` (FOTR_BILBO): a disc file with a modded copy under build/mods/bilbo (same path, lower case;
 * made by tools/bilbo_mod.py, `make bilbo`) is read from there: the party bundle with Bilbo's model as the player's. */
#define BILBO_DIR "build/mods/bilbo"
static void mod_path(char *hpath, size_t cap) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("FOTR_BILBO");
        on = e && *e && strcmp(e, "0");
        struct stat st;
        if (on && stat(BILBO_DIR, &st)) {
            fprintf(stderr, "[kernel] bilbo = 1 but " BILBO_DIR " is missing: run `make bilbo`. Playing as Frodo.\n");
            on = 0;
        }
    }
    if (!on || !under_disc(hpath)) return;
    char m[PATH_MAX];
    int n = snprintf(m, sizeof m, BILBO_DIR "%s", hpath + strlen(g_disc));
    for (char *p = m + strlen(BILBO_DIR); *p; p++) *p = (char)tolower((unsigned char)*p);
    struct stat st;
    if (n < (int)sizeof m && (size_t)n < cap && !stat(m, &st) && S_ISREG(st.st_mode)) {
        if (g_trace) fprintf(stderr, "[kernel] %s -> %s\n", hpath, m);
        memcpy(hpath, m, (size_t)n + 1);
    }
}

/* NtCreateFile and NtOpenFile */
static uint32_t open_file(uint32_t ph, uint32_t access, uint32_t oa, uint32_t io, uint32_t disp, uint32_t opts) {
    char xpath[600], hpath[PATH_MAX];
    xpath[0] = 0;
    if (!map_path(oa, xpath, sizeof xpath, hpath, sizeof hpath)) {
        if (g_trace) {
            char name[512]; rd_ansi(R32(oa + 4), name, sizeof name);
            fprintf(stderr, "[kernel] open %s (root 0x%X, name %s): no such device\n", xpath, R32(oa), name);
        }
        iosb(io, STATUS_OBJECT_PATH_NOT_FOUND, 0);
        return STATUS_OBJECT_PATH_NOT_FOUND;
    }
    mod_path(hpath, sizeof hpath);
    struct stat st;
    int exists = stat(hpath, &st) == 0, isdir = exists && S_ISDIR(st.st_mode);
    int want_dir = opts & 1, want_file = opts & 0x40;
    uint32_t info = 1;                                            /* FILE_OPENED */
    uint32_t status = STATUS_SUCCESS;
    int disc = under_disc(hpath) || !strncmp(hpath, BILBO_DIR "/", sizeof BILBO_DIR);
    static int skip_movies = -1;                                  /* FOTR_SKIP_MOVIES=1: the logos and cutscenes are absent */
    if (skip_movies < 0) { const char *e = getenv("FOTR_SKIP_MOVIES"); skip_movies = e && *e && strcmp(e, "0"); }
    size_t hl = strlen(hpath);
    if (skip_movies && exists && hl > 4 && !strcasecmp(hpath + hl - 4, ".xmv")) {
        const char *base = strrchr(hpath, '/'); base = base ? base + 1 : hpath;
        /* the main menu's music is start_menu.xmv's sound track; attract.xmv is its idle loop: both stay */
        if (strcasecmp(base, "start_menu.xmv") && strcasecmp(base, "attract.xmv")) exists = isdir = 0;
    }
    if (exists && disp == 2) status = STATUS_OBJECT_NAME_COLLISION;              /* FILE_CREATE */
    else if (!exists && (disp == 1 || disp == 4)) status = STATUS_OBJECT_NAME_NOT_FOUND;   /* OPEN, OVERWRITE */
    else if (isdir && want_file) status = STATUS_FILE_IS_A_DIRECTORY;
    else if (exists && !isdir && want_dir) status = STATUS_NOT_A_DIRECTORY;
    else if (disc && (!exists || disp == 0 || disp >= 4)) status = STATUS_ACCESS_DENIED;
    if (status == STATUS_OBJECT_NAME_NOT_FOUND) {                 /* is it the path or the name? */
        char parent[PATH_MAX]; snprintf(parent, sizeof parent, "%s", hpath);
        char *s = strrchr(parent, '/'); if (s) *s = 0;
        if (stat(parent, &st) != 0) status = STATUS_OBJECT_PATH_NOT_FOUND;
    }
    if (status) {
        if (g_trace) fprintf(stderr, "[kernel] open %s -> %08X\n", xpath, status);
        iosb(io, status, 0); return status;
    }
    uint32_t h;
    if (isdir || (!exists && want_dir)) {
        if (!exists) { if (mkdir(hpath, 0755)) { iosb(io, STATUS_ACCESS_DENIED, 0); return STATUS_ACCESS_DENIED; } info = 2; }
        h = handle_new(H_DIR);
    } else {
        int fl = disc ? O_RDONLY : O_RDWR;
        if (!exists) { fl |= O_CREAT; info = 2; }
        else if (disp == 0 || disp >= 4) { fl |= O_TRUNC; info = disp == 0 ? 0 : 3; }
        int fd = open(hpath, fl, 0644);
        if (fd < 0 && !disc && errno == EACCES) fd = open(hpath, O_RDONLY);
        if (fd < 0) { iosb(io, STATUS_ACCESS_DENIED, 0); return STATUS_ACCESS_DENIED; }
        h = handle_new(H_FILE); handles[h / 4].fd = fd;
    }
    handles[h / 4].xpath = strdup(xpath); handles[h / 4].hpath = strdup(hpath);
    (void)access;
    if (g_trace) fprintf(stderr, "[kernel] open %s -> handle %X (%s)\n", xpath, h, hpath);
    W32(ph, h); iosb(io, STATUS_SUCCESS, info);
    return STATUS_SUCCESS;
}
SHIM(NtCreateFile) { PERF_BEGIN(o); c->eax = open_file(ARG(0), ARG(1), ARG(2), ARG(3), ARG(7), ARG(8)); PERF_END_AS(o, PERF_FILE_OPEN); }
SHIM(NtOpenFile) { PERF_BEGIN(o); c->eax = open_file(ARG(0), ARG(1), ARG(2), ARG(3), 1, ARG(5)); PERF_END_AS(o, PERF_FILE_OPEN); }

/* NtReadFile / NtWriteFile (Handle, Event, ApcRoutine, ApcContext, IoStatusBlock, Buffer, Length, ByteOffset) */
static void rw_file(Cpu *c, int write) {
    Handle *h = handle_get(ARG(0));
    uint32_t ev = ARG(1), io = ARG(4), buf = ARG(5), len = ARG(6), off = ARG(7);
    if (!h || h->kind != H_FILE) { c->eax = STATUS_INVALID_HANDLE; return; }
    if (ARG(2)) fatal(c, "Nt%sFile with an APC routine", write ? "Write" : "Read");
    if (off) {
        int64_t o = (int64_t)R64(off);
        if (o >= 0) lseek(h->fd, o, SEEK_SET);
    }
    if (!write) phys_track_will_write(buf, len);                  /* read() would fail with EFAULT on a tracked page */
    ssize_t n = write ? pwrite(h->fd, g_mem + buf, len, lseek(h->fd, 0, SEEK_CUR))
                      : read(h->fd, g_mem + buf, len);
    if (write && n > 0) lseek(h->fd, n, SEEK_CUR);
    uint32_t status = n < 0 ? STATUS_ACCESS_DENIED : (!write && n == 0 && len) ? STATUS_END_OF_FILE : STATUS_SUCCESS;
    iosb(io, status, n < 0 ? 0 : (uint32_t)n);
    if (ev) { uint32_t o = handle_object(ev); if (o) { W32(o + 4, 1); broadcast(); } }
    c->eax = status;
}
SHIM(NtReadFile) { PERF_BEGIN(r); rw_file(c, 0); PERF_END_AS(r, PERF_FILE_READ); }
SHIM(NtWriteFile) { rw_file(c, 1); }
SHIM(NtFlushBuffersFile) { Handle *h = handle_get(ARG(0)); if (h && h->fd >= 0) fsync(h->fd); iosb(ARG(1), 0, 0); c->eax = 0; }

/* NtQueryInformationFile (Handle, IoStatusBlock, FileInformation, Length, FileInformationClass) */
SHIM(NtQueryInformationFile) {
    Handle *h = handle_get(ARG(0));
    uint32_t io = ARG(1), p = ARG(2), cls = ARG(4);
    if (!h || (h->kind != H_FILE && h->kind != H_DIR)) { c->eax = STATUS_INVALID_HANDLE; return; }
    struct stat st; stat(h->hpath, &st);
    uint32_t info;
    switch (cls) {
    case 4: {                                                     /* FileBasicInformation */
        uint64_t t = to_nt_time(st.st_mtimespec);
        W64(p, t); W64(p + 8, t); W64(p + 16, t); W64(p + 24, t); W32(p + 32, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
        info = 36; break; }
    case 5:                                                       /* FileStandardInformation */
        W64(p, ((uint64_t)st.st_size + 0x3FFF) & ~0x3FFFull); W64(p + 8, (uint64_t)st.st_size);
        W32(p + 16, 1); W8(p + 20, 0); W8(p + 21, S_ISDIR(st.st_mode)); info = 24; break;
    case 14:                                                      /* FilePositionInformation */
        W64(p, h->fd >= 0 ? (uint64_t)lseek(h->fd, 0, SEEK_CUR) : 0); info = 8; break;
    case 34: put_network_info(p, &st); info = 56; break;          /* FileNetworkOpenInformation */
    default: fatal(c, "NtQueryInformationFile class %u", cls);
    }
    iosb(io, STATUS_SUCCESS, info);
    c->eax = STATUS_SUCCESS;
}
SHIM(NtSetInformationFile) {
    Handle *h = handle_get(ARG(0));
    uint32_t io = ARG(1), p = ARG(2), cls = ARG(4);
    if (!h) { c->eax = STATUS_INVALID_HANDLE; return; }
    switch (cls) {
    case 4: {   /* FileBasicInformation: 4 times (0 = keep), FileAttributes (0 = keep). XAPI's recursive
                   delete (sub_00075FE6, used when a save is overwritten) sets it to clear READONLY first */
        if (under_disc(h->hpath)) break;
        uint64_t at = R64(p + 8), mt = R64(p + 16);
        if (at || mt) {
            struct timespec ts[2] = { { 0, UTIME_OMIT }, { 0, UTIME_OMIT } };
            uint64_t v[2] = { at, mt };
            for (int i = 0; i < 2; i++)
                if (v[i] >= 116444736000000000ull) {
                    uint64_t u = v[i] - 116444736000000000ull;  /* 100 ns units since 1601 -> since 1970 */
                    ts[i].tv_sec = (time_t)(u / 10000000); ts[i].tv_nsec = (long)(u % 10000000) * 100;
                }
            utimensat(AT_FDCWD, h->hpath, ts, 0);
        }
        uint32_t attr = R32(p + 32);
        if (attr) {                                               /* only READONLY maps to the host */
            struct stat st;
            if (!stat(h->hpath, &st))
                chmod(h->hpath, (attr & 1) ? (st.st_mode & 07555) : (st.st_mode | S_IWUSR));
        }
        break; }
    case 14: lseek(h->fd, (off_t)R64(p), SEEK_SET); break;       /* FilePositionInformation */
    case 19: case 20:                                             /* FileAllocation/EndOfFileInformation */
        if (cls == 20 && ftruncate(h->fd, (off_t)R64(p))) { c->eax = STATUS_ACCESS_DENIED; return; }
        break;
    case 13:                                                      /* FileDispositionInformation */
        if (R8(p) && !under_disc(h->hpath)) { if (h->kind == H_DIR) rmdir(h->hpath); else unlink(h->hpath); }
        break;
    default: fatal(c, "NtSetInformationFile class %u", cls);
    }
    iosb(io, STATUS_SUCCESS, 0);
    c->eax = STATUS_SUCCESS;
}
SHIM(NtQueryFullAttributesFile) {
    char xpath[600], hpath[PATH_MAX]; struct stat st;
    if (!map_path(ARG(0), xpath, sizeof xpath, hpath, sizeof hpath)) { c->eax = STATUS_OBJECT_PATH_NOT_FOUND; return; }
    if (stat(hpath, &st)) { c->eax = STATUS_OBJECT_NAME_NOT_FOUND; return; }
    put_network_info(ARG(1), &st);
    c->eax = STATUS_SUCCESS;
}
/* NtQueryVolumeInformationFile (Handle, IoStatusBlock, FsInformation, Length, FsInformationClass) */
/* The cluster size a hard disk partition was formatted with (XapiFormatFATVolume, runtime/xapi.c), kept in
 * <hdd>/partitionN.cluster; 16 KiB if never formatted. */
uint32_t kernel_cluster_size(char partition, uint32_t set) {
    char p[PATH_MAX]; snprintf(p, sizeof p, "%s/partition%c.cluster", g_hdd, partition);
    uint32_t v = 0x4000;
    if (set) { FILE *f = fopen(p, "w"); if (f) { fprintf(f, "%u\n", set); fclose(f); } return set; }
    FILE *f = fopen(p, "r");
    if (f) { if (fscanf(f, "%u", &v) != 1) v = 0x4000; fclose(f); }
    return v;
}

SHIM(NtQueryVolumeInformationFile) {
    uint32_t io = ARG(1), p = ARG(2), cls = ARG(4);
    Handle *h = handle_get(ARG(0));
    if (!h || !h->xpath) { c->eax = STATUS_INVALID_HANDLE; return; }
    if (cls == 3 || cls == 7) {          /* FileFsSizeInformation / FileFsFullSizeInformation: say 1 GiB free */
        uint32_t cluster = 0x4000;
        if (!strncasecmp(h->xpath, "\\Device\\Harddisk0\\Partition", 27)) cluster = kernel_cluster_size(h->xpath[27], 0);
        else if (!strncasecmp(h->xpath, "\\Device\\CdRom0", 14)) cluster = 2048;
        uint32_t spc = cluster / 512;
        uint64_t total = 0x40000000ull / cluster, avail = total;
        W64(p, total); W64(p + 8, avail);
        if (cls == 7) { W64(p + 16, avail); W32(p + 24, spc); W32(p + 28, 512); }
        else { W32(p + 16, spc); W32(p + 20, 512); }
        iosb(io, 0, cls == 7 ? 32 : 24); c->eax = 0; return;
    }
    fatal(c, "NtQueryVolumeInformationFile class %u", cls);
}

/* NtDeviceIoControlFile (Handle, Event, ApcRoutine, ApcContext, IoStatusBlock, IoControlCode, InputBuffer,
 * InputBufferLength, OutputBuffer, OutputBufferLength) */
SHIM(NtDeviceIoControlFile) {
    uint32_t io = ARG(4), code = ARG(5), in = ARG(6);
    if (code == 0x4D014) {          /* IOCTL_SCSI_PASS_THROUGH_DIRECT: SCSI_PASS_THROUGH_DIRECT in InputBuffer */
        uint32_t len = R32(in + 0xC), buf = R32(in + 0x14), cdb = in + 0x1C;
        if (R8(cdb) == 0x5A && (R8(cdb + 2) & 0x3F) == 0x3E) {
            /* MODE SENSE(10), page 0x3E: the DVD security page XAPI checks at start-up. Answer as the Xbox drive
             * does for an authenticated game disc (XAPI 0x75AD2 tests bytes 10, 11 and 12 of the reply). */
            memset(g_mem + buf, 0, len);
            W16(buf, __builtin_bswap16((uint16_t)(len - 2)));
            if (len > 12) { W8(buf + 8, 0x3E); W8(buf + 9, (uint8_t)(len - 10)); W8(buf + 10, 1); W8(buf + 11, 1); W8(buf + 12, 1); }
            iosb(io, STATUS_SUCCESS, len); c->eax = STATUS_SUCCESS; return;
        }
        fatal(c, "SCSI pass-through, CDB opcode 0x%02X", R8(cdb));
    }
    fatal(c, "NtDeviceIoControlFile code 0x%X", code);
}

/* ---- symbolic links: \??\X: names */
static struct { char name[16]; char *target; } links[32];
static int nlinks;
static char *symlink_target(const char *name) {
    for (int i = 0; i < nlinks; i++) if (!strcasecmp(links[i].name, name)) return links[i].target;
    return NULL;
}
static void symlink_set(const char *name, const char *target) {
    for (int i = 0; i < nlinks; i++)
        if (!strcasecmp(links[i].name, name)) { free(links[i].target); links[i].target = strdup(target); return; }
    if (nlinks < 32) { snprintf(links[nlinks].name, 16, "%s", name); links[nlinks++].target = strdup(target); }
}
SHIM(IoCreateSymbolicLink) {
    char name[64], target[512];
    rd_ansi(ARG(0), name, sizeof name); rd_ansi(ARG(1), target, sizeof target);
    if (g_trace) fprintf(stderr, "[kernel] symlink %s -> %s\n", name, target);
    if (symlink_target(name)) { c->eax = STATUS_OBJECT_NAME_COLLISION; return; }
    symlink_set(name, target);
    c->eax = STATUS_SUCCESS;
}
SHIM(NtOpenSymbolicLinkObject) {
    char name[64]; rd_ansi(R32(ARG(1) + 4), name, sizeof name);
    char *t = symlink_target(name);
    if (!t) { c->eax = STATUS_OBJECT_NAME_NOT_FOUND; return; }
    uint32_t h = handle_new(H_SYMLINK); handles[h / 4].xpath = strdup(t);
    W32(ARG(0), h); c->eax = STATUS_SUCCESS;
}
SHIM(NtQuerySymbolicLinkObject) {
    Handle *h = handle_get(ARG(0));
    uint32_t s = ARG(1), pret = ARG(2);
    if (!h || h->kind != H_SYMLINK) { c->eax = STATUS_INVALID_HANDLE; return; }
    uint32_t n = (uint32_t)strlen(h->xpath), cap = R16(s + 2);
    if (pret) W32(pret, n);
    if (n > cap) { c->eax = 0xC0000023u; return; }                /* STATUS_BUFFER_TOO_SMALL */
    memcpy(g_mem + R32(s + 4), h->xpath, n); W16(s, (uint16_t)n);
    c->eax = STATUS_SUCCESS;
}

/* Wildcard match, case-insensitive: '*' any run, '?' one character (the masks XAPI's FindFirstFile passes) */
static int wild_match(const char *m, const char *s) {
    if (!*m) return !*s;
    if (*m == '*') { for (;; s++) { if (wild_match(m + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return 0;
    if (*m != '?' && toupper((unsigned char)*m) != toupper((unsigned char)*s)) return 0;
    return wild_match(m + 1, s + 1);
}
/* NtQueryDirectoryFile(FileHandle, Event, ApcRoutine, ApcContext, IoStatusBlock, FileInformation, Length,
 * FileInformationClass, FileMask (OBJECT_STRING), RestartScan). One entry per call, as on the Xbox. Supported
 * class: FileDirectoryInformation (1): NextEntryOffset 0, FileIndex 4, four times 8, EndOfFile 0x28,
 * AllocationSize 0x30, FileAttributes 0x38, FileNameLength 0x3C, FileName (8-bit characters) 0x40. The mask is
 * given on the first call and kept for the enumeration. */
SHIM(NtQueryDirectoryFile) {
    Handle *h = handle_get(ARG(0));
    uint32_t io = ARG(4), out = ARG(5), len = ARG(6), cls = ARG(7), pmask = ARG(8), restart = ARG(9) & 0xFF;
    if (!h || h->kind != H_DIR) { c->eax = STATUS_INVALID_HANDLE; iosb(io, c->eax, 0); return; }
    if (cls != 1) fatal(c, "NtQueryDirectoryFile: information class %u", cls);
    if (!h->dir || restart) {
        if (h->dir) closedir(h->dir);
        h->dir = opendir(h->hpath);
        if (!h->dir) { c->eax = STATUS_NO_MORE_FILES; iosb(io, c->eax, 0); return; }
    }
    if (pmask && (!h->mask || restart)) {
        char m[260]; rd_ansi(pmask, m, sizeof m);
        free(h->mask); h->mask = strdup(m[0] ? m : "*");
    }
    struct dirent *e;
    while ((e = readdir(h->dir))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (h->mask && !wild_match(h->mask, e->d_name)) continue;
        char p[PATH_MAX]; struct stat st;
        snprintf(p, sizeof p, "%s/%s", h->hpath, e->d_name);
        if (stat(p, &st)) continue;
        uint32_t n = (uint32_t)strlen(e->d_name);
        if (0x40 + n > len) { c->eax = 0x80000005u; iosb(io, c->eax, 0); return; }   /* STATUS_BUFFER_OVERFLOW */
        memset(g_mem + out, 0, 0x40);
        put_network_info(out + 8, &st);                     /* times, sizes, attributes at the same offsets */
        W32(out + 0x3C, n);
        memcpy(g_mem + out + 0x40, e->d_name, n);
        if (g_trace) fprintf(stderr, "[kernel] directory %s: %s\n", h->xpath, e->d_name);
        c->eax = STATUS_SUCCESS; iosb(io, c->eax, 0x40 + n);
        return;
    }
    if (g_trace) fprintf(stderr, "[kernel] directory %s: no more files (mask %s)\n", h->xpath, h->mask ? h->mask : "*");
    c->eax = STATUS_NO_MORE_FILES; iosb(io, c->eax, 0);
}

/* ---- exceptions */
SHIM(RtlRaiseException) {
    uint32_t er = ARG(0), n = R32(er + 0x10);
    fprintf(stderr, "RtlRaiseException: code 0x%08X flags %u address 0x%08X, %u parameters:", R32(er), R32(er + 4),
            R32(er + 0xC), n);
    for (uint32_t i = 0; i < n && i < 15; i++) fprintf(stderr, " %08X", R32(er + 0x14 + 4 * i));
    fprintf(stderr, "\n  guest stack:");
    for (int i = 0; i < 48; i++) { uint32_t v = R32(c->esp + 4 * i); if (v >= 0x11000 && v < 0x1C6000) fprintf(stderr, " %08X", v); }
    fprintf(stderr, "\n");
    fatal(c, "exception dispatch is not implemented");
}

/* ---- settings, A/V */
/* FOTR_LANG=en|de|fr|es|it (default en): the dashboard language; the disc has text and voices for these five */
static uint32_t xc_language(void) {
    static const struct { const char *name; uint32_t code; } langs[] = {
        {"en", 1}, {"de", 3}, {"fr", 4}, {"es", 5}, {"it", 6},
    };
    const char *e = getenv("FOTR_LANG");
    if (!e || !*e) return 1;
    for (size_t i = 0; i < sizeof langs / sizeof *langs; i++)
        if (!strcasecmp(e, langs[i].name)) return langs[i].code;
    fprintf(stderr, "FOTR_LANG=%s: unknown (en, de, fr, es, it); English\n", e);
    return 1;
}
SHIM(ExQueryNonVolatileSetting) {
    uint32_t idx = ARG(0), ptype = ARG(1), val = ARG(2), len = ARG(3), pres = ARG(4), v = 0;
    switch (idx) {
    case 7: v = xc_language(); break;           /* XC_LANGUAGE: 1 en, 3 de, 4 fr, 5 es, 6 it */
    case 8: v = widescreen() ? 0x00010000 : 0; break;  /* XC_VIDEO_FLAGS (high word): WIDESCREEN; runtime/widescreen.c */
    case 0x103: v = 0x00400100; break;          /* XC_FACTORY_AV_REGION: NTSC-M, 60 Hz */
    case 0x104: v = 1; break;                   /* XC_FACTORY_GAME_REGION: North America */
    default: v = 0;
    }
    if (ptype) W32(ptype, 4);                   /* REG_DWORD */
    if (len >= 4) W32(val, v);
    if (pres) W32(pres, 4);
    c->eax = STATUS_SUCCESS;
}
/* ULONG AvSetDisplayMode(RegisterBase, Step, Mode, Format, Pitch, FrameBuffer): programs the CRTC and the TV
 * encoder in steps; returns the next step, 0 when done (D3D loops at 0x192A54). The CRTC is not programmed: the
 * format and pitch are kept for the display (runtime/nv2a.c), which shows the frame D3D writes to PCRTC_START. */
uint32_t g_av_format, g_av_pitch;
SHIM(AvSetDisplayMode) {
    g_av_format = ARG(3); g_av_pitch = ARG(4);      /* read by runtime/nv2a.c (nv2a_frame) */
    if (g_trace) fprintf(stderr, "[kernel] AvSetDisplayMode(mode 0x%08X, format 0x%X, pitch %u, fb 0x%08X)\n",
                         ARG(2), ARG(3), ARG(4), ARG(5));
    c->eax = 0;
}
SHIM(AvGetSavedDataAddress) { c->eax = 0; }
SHIM(AvSetSavedDataAddress) { }
SHIM(AvSendTVEncoderOption) {
    uint32_t opt = ARG(1), pres = ARG(3);
    /* AV_QUERY_AV_CAPABILITIES (6): standard A/V pack, NTSC-M, 60 Hz */
    if (pres) W32(pres, opt == 6 ? 0x00400101u : 0);
}
SHIM(FscSetCacheSize) { c->eax = STATUS_SUCCESS; }
SHIM(XeLoadSection) { c->eax = STATUS_SUCCESS; }     /* every section is loaded at start */
SHIM(XeUnloadSection) { c->eax = STATUS_SUCCESS; }

/* XcSHAInit(ctx) / XcSHAUpdate(ctx, data, len) / XcSHAFinal(ctx, digest[20]): SHA-1. The context is a guest buffer
 * (XC_SERVICE_SHA_CONTEXT_SIZE, 116 bytes) opaque to the caller; kept here as h[5] at +0, a 64-bit byte count at
 * +20, the partial block at +28 (92 bytes). XAPI builds its save signatures (HMAC-SHA1) on it. */
static uint32_t sha_rol(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }
static void sha1_block(uint32_t h[5], const uint8_t *p) {
    uint32_t w[80], a, b, cc, d, e, t;
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4*i] << 24 | p[4*i+1] << 16 | p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 80; i++) w[i] = sha_rol(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
    a = h[0]; b = h[1]; cc = h[2]; d = h[3]; e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20)      { f = (b & cc) | (~b & d);           k = 0x5A827999; }
        else if (i < 40) { f = b ^ cc ^ d;                    k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
        else             { f = b ^ cc ^ d;                    k = 0xCA62C1D6; }
        t = sha_rol(a, 5) + f + e + k + w[i]; e = d; d = cc; cc = sha_rol(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += cc; h[3] += d; h[4] += e;
}
static void sha1_update(uint32_t ctx, const uint8_t *src, uint32_t n) {
    uint32_t h[5]; for (int i = 0; i < 5; i++) h[i] = R32(ctx + 4 * i);
    uint64_t cnt = R64(ctx + 20);
    uint8_t *buf = g_mem + ctx + 28;
    while (n) {
        uint32_t used = (uint32_t)(cnt & 63), take = 64 - used < n ? 64 - used : n;
        memcpy(buf + used, src, take); src += take; n -= take; cnt += take;
        if ((cnt & 63) == 0) sha1_block(h, buf);
    }
    for (int i = 0; i < 5; i++) W32(ctx + 4 * i, h[i]);
    W64(ctx + 20, cnt);
}
SHIM(XcSHAInit) {
    static const uint32_t iv[5] = { 0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0 };
    uint32_t ctx = ARG(0);
    for (int i = 0; i < 5; i++) W32(ctx + 4 * i, iv[i]);
    W64(ctx + 20, 0);
}
SHIM(XcSHAUpdate) {
    uint32_t ctx = ARG(0), src = ARG(1), n = ARG(2);
    uint8_t tmp[256];
    while (n) { uint32_t k = n < sizeof tmp ? n : sizeof tmp; memcpy(tmp, g_mem + src, k); sha1_update(ctx, tmp, k); src += k; n -= k; }
}
SHIM(XcSHAFinal) {
    uint32_t ctx = ARG(0), out = ARG(1);
    uint64_t bits = R64(ctx + 20) * 8;
    uint8_t pad[72] = { 0x80 }, len[8];
    uint32_t used = (uint32_t)(R64(ctx + 20) & 63), np = used < 56 ? 56 - used : 120 - used;
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha1_update(ctx, pad, np); sha1_update(ctx, len, 8);
    for (int i = 0; i < 5; i++) { uint32_t v = R32(ctx + 4 * i);
        W8(out + 4*i, v >> 24); W8(out + 4*i + 1, v >> 16); W8(out + 4*i + 2, v >> 8); W8(out + 4*i + 3, v); }
}

/* ================================================================ the export table */
typedef struct { uint16_t ord; const char *name; uint8_t args; uint8_t var; Shim fn; } Export;
#define F(o, n, a, fn) { o, #n, a, 0, fn }
#define V(o, n)        { o, #n, 0, 1, NULL }
/* args: dwords the callee pops (stdcall); 0xFF for cdecl (DbgPrint). fastcall exports take ecx/edx. */
static const Export exports[] = {
    F(0x001, AvGetSavedDataAddress, 0, k_AvGetSavedDataAddress), F(0x002, AvSendTVEncoderOption, 4, k_AvSendTVEncoderOption),
    F(0x003, AvSetDisplayMode, 6, k_AvSetDisplayMode), F(0x004, AvSetSavedDataAddress, 1, k_AvSetSavedDataAddress),
    F(0x005, DbgBreakPoint, 0, k_DbgBreakPoint), F(0x008, DbgPrint, 0xFF, k_DbgPrint),
    F(0x00E, ExAllocatePool, 1, k_ExAllocatePool), F(0x00F, ExAllocatePoolWithTag, 2, k_ExAllocatePoolWithTag),
    V(0x010, ExEventObjectType), F(0x011, ExFreePool, 1, k_ExFreePool),
    F(0x017, ExQueryPoolBlockSize, 1, k_ExQueryPoolBlockSize), F(0x018, ExQueryNonVolatileSetting, 5, k_ExQueryNonVolatileSetting),
    F(0x025, FscSetCacheSize, 1, k_FscSetCacheSize), V(0x028, HalDiskCachePartitionCount),
    F(0x02C, HalGetInterruptVector, 2, k_HalGetInterruptVector), F(0x02E, HalReadWritePCISpace, 6, k_HalReadWritePCISpace),
    F(0x02F, HalRegisterShutdownNotification, 2, k_HalRegisterShutdownNotification),
    F(0x031, HalReturnToFirmware, 1, k_HalReturnToFirmware),
    F(0x041, IoCreateDevice, 6, NULL), F(0x043, IoCreateSymbolicLink, 2, k_IoCreateSymbolicLink),
    V(0x047, IoFileObjectType), F(0x04A, IoInvalidDeviceRequest, 2, NULL), F(0x051, IoStartNextPacket, 1, NULL),
    F(0x053, IoStartPacket, 3, NULL), F(0x057, IofCompleteRequest, 0, NULL),
    F(0x05F, KeBugCheck, 1, k_KeBugCheck), F(0x061, KeCancelTimer, 1, k_KeCancelTimer), F(0x062, KeConnectInterrupt, 1, k_KeConnectInterrupt),
    F(0x063, KeDelayExecutionThread, 3, k_KeDelayExecutionThread), F(0x064, KeDisconnectInterrupt, 1, k_KeDisconnectInterrupt),
    F(0x06B, KeInitializeDpc, 3, k_KeInitializeDpc), F(0x06D, KeInitializeInterrupt, 7, k_KeInitializeInterrupt), F(0x071, KeInitializeTimerEx, 2, k_KeInitializeTimerEx),
    F(0x077, KeInsertQueueDpc, 3, k_KeInsertQueueDpc), F(0x080, KeQuerySystemTime, 1, k_KeQuerySystemTime),
    F(0x081, KeRaiseIrqlToDpcLevel, 0, k_KeRaiseIrqlToDpcLevel), F(0x089, KeRemoveQueueDpc, 1, k_KeRemoveQueueDpc),
    F(0x08B, KeRestoreFloatingPointState, 1, NULL), F(0x08E, KeSaveFloatingPointState, 1, NULL),
    F(0x08F, KeSetBasePriorityThread, 2, k_KeSetBasePriorityThread), F(0x091, KeSetEvent, 3, k_KeSetEvent),
    F(0x095, KeSetTimer, 4, k_KeSetTimer), F(0x097, KeStallExecutionProcessor, 1, k_KeStallExecutionProcessor),
    F(0x099, KeSynchronizeExecution, 3, k_KeSynchronizeExecution), V(0x09C, KeTickCount),
    F(0x09F, KeWaitForSingleObject, 5, k_KeWaitForSingleObject), F(0x0A0, KfRaiseIrql, 0, k_KfRaiseIrql),
    F(0x0A1, KfLowerIrql, 0, k_KfLowerIrql), V(0x0A4, LaunchDataPage),
    F(0x0A5, MmAllocateContiguousMemory, 1, k_MmAllocateContiguousMemory),
    F(0x0A6, MmAllocateContiguousMemoryEx, 5, k_MmAllocateContiguousMemoryEx),
    F(0x0A8, MmClaimGpuInstanceMemory, 2, k_MmClaimGpuInstanceMemory), F(0x0AB, MmFreeContiguousMemory, 1, k_MmFreeContiguousMemory),
    F(0x0AD, MmGetPhysicalAddress, 1, k_MmGetPhysicalAddress), F(0x0AF, MmLockUnlockBufferPages, 3, k_MmLockUnlockBufferPages),
    F(0x0B0, MmLockUnlockPhysicalPage, 2, k_MmLockUnlockPhysicalPage),
    F(0x0B2, MmPersistContiguousMemory, 3, k_MmPersistContiguousMemory),
    F(0x0B3, MmQueryAddressProtect, 1, k_MmQueryAddressProtect), F(0x0B4, MmQueryAllocationSize, 1, k_MmQueryAllocationSize),
    F(0x0B6, MmSetAddressProtect, 3, k_MmSetAddressProtect),
    F(0x0B8, NtAllocateVirtualMemory, 5, k_NtAllocateVirtualMemory), F(0x0BB, NtClose, 1, k_NtClose),
    F(0x0BD, NtCreateEvent, 4, k_NtCreateEvent), F(0x0BE, NtCreateFile, 9, k_NtCreateFile),
    F(0x0C4, NtDeviceIoControlFile, 10, k_NtDeviceIoControlFile), F(0x0C6, NtFlushBuffersFile, 2, k_NtFlushBuffersFile),
    F(0x0C7, NtFreeVirtualMemory, 3, k_NtFreeVirtualMemory), F(0x0C8, NtFsControlFile, 10, NULL),
    F(0x0CA, NtOpenFile, 6, k_NtOpenFile), F(0x0CB, NtOpenSymbolicLinkObject, 2, k_NtOpenSymbolicLinkObject),
    F(0x0CF, NtQueryDirectoryFile, 10, k_NtQueryDirectoryFile), F(0x0D2, NtQueryFullAttributesFile, 2, k_NtQueryFullAttributesFile),
    F(0x0D3, NtQueryInformationFile, 5, k_NtQueryInformationFile),
    F(0x0D7, NtQuerySymbolicLinkObject, 3, k_NtQuerySymbolicLinkObject),
    F(0x0D9, NtQueryVirtualMemory, 2, k_NtQueryVirtualMemory),
    F(0x0DA, NtQueryVolumeInformationFile, 5, k_NtQueryVolumeInformationFile), F(0x0DB, NtReadFile, 8, k_NtReadFile),
    F(0x0E0, NtResumeThread, 2, NULL), F(0x0E1, NtSetEvent, 2, k_NtSetEvent),
    F(0x0E2, NtSetInformationFile, 5, k_NtSetInformationFile), F(0x0E7, NtSuspendThread, 2, NULL),
    F(0x0E9, NtWaitForSingleObject, 3, k_NtWaitForSingleObject),
    F(0x0EA, NtWaitForSingleObjectEx, 4, k_NtWaitForSingleObjectEx),
    F(0x0EB, NtWaitForMultipleObjectsEx, 6, k_NtWaitForMultipleObjectsEx), F(0x0EC, NtWriteFile, 8, k_NtWriteFile),
    F(0x0EE, NtYieldExecution, 0, k_NtYieldExecution),
    F(0x0F6, ObReferenceObjectByHandle, 3, k_ObReferenceObjectByHandle), F(0x0FA, ObfDereferenceObject, 0, k_ObfDereferenceObject),
    F(0x0FF, PsCreateSystemThreadEx, 10, k_PsCreateSystemThreadEx),
    F(0x102, PsTerminateSystemThread, 1, k_PsTerminateSystemThread), V(0x103, PsThreadObjectType),
    F(0x104, RtlAnsiStringToUnicodeString, 3, k_RtlAnsiStringToUnicodeString),
    F(0x10D, RtlCompareMemoryUlong, 3, k_RtlCompareMemoryUlong), F(0x115, RtlEnterCriticalSection, 1, k_RtlEnterCriticalSection),
    F(0x117, RtlEqualString, 3, k_RtlEqualString), F(0x121, RtlInitAnsiString, 2, k_RtlInitAnsiString),
    F(0x123, RtlInitializeCriticalSection, 1, k_RtlInitializeCriticalSection),
    F(0x126, RtlLeaveCriticalSection, 1, k_RtlLeaveCriticalSection),
    F(0x12D, RtlNtStatusToDosError, 1, k_RtlNtStatusToDosError), F(0x12E, RtlRaiseException, 1, k_RtlRaiseException),
    F(0x130, RtlTimeFieldsToTime, 2, k_RtlTimeFieldsToTime), F(0x131, RtlTimeToTimeFields, 2, k_RtlTimeToTimeFields),
    F(0x132, RtlTryEnterCriticalSection, 1, k_RtlTryEnterCriticalSection),
    F(0x134, RtlUnicodeStringToAnsiString, 3, k_RtlUnicodeStringToAnsiString), F(0x138, RtlUnwind, 4, NULL),
    V(0x142, XboxHardwareInfo), V(0x143, XboxHDKey), V(0x144, XboxKrnlVersion), V(0x145, XboxSignatureKey),
    F(0x147, XeLoadSection, 1, k_XeLoadSection), F(0x148, XeUnloadSection, 1, k_XeUnloadSection),
    F(0x14F, XcSHAInit, 1, k_XcSHAInit), F(0x150, XcSHAUpdate, 3, k_XcSHAUpdate), F(0x151, XcSHAFinal, 2, k_XcSHAFinal),
    V(0x162, XboxAlternateSignatureKeys), V(0x164, HalBootSMCVideoMode), V(0x165, IdexChannelObject),
    F(0x166, HalIsResetOrShutdownPending, 0, k_HalIsResetOrShutdownPending),
    F(0x167, IoMarkIrpMustComplete, 1, NULL), F(0x168, HalInitiateShutdown, 0, k_HalInitiateShutdown),
};
#define NEXPORTS (sizeof exports / sizeof exports[0])

static const Export *export_of(uint32_t ord) {
    for (size_t i = 0; i < NEXPORTS; i++) if (exports[i].ord == ord) return &exports[i];
    return NULL;
}

static uint32_t g_tick_var;       /* KeTickCount */

void kernel_call(Cpu *c, uint32_t target) {
    uint32_t ord = (target - KSHIM_BASE) / 16;
    const Export *e = export_of(ord);
    unsigned k = trace_pos++ % 32;
    trace_ring[k].name = e ? e->name : "?"; trace_ring[k].ret = R32(c->esp);
    trace_ring[k].a0 = R32(c->esp + 4); trace_ring[k].a1 = R32(c->esp + 8);
    if (!e || !e->fn) {
        fprintf(stderr, "\n*** missing kernel function: %s (ordinal %u) ***\n", e ? e->name : "?", ord);
        kernel_dump_trace();
        fprintf(stderr, "  thread %u, esp=%08X\n", cur ? cur->id : 0, c->esp);
        guest_backtrace();
        exit(2);
    }
    if (g_trace > 1) fprintf(stderr, "[kernel] %s from 0x%08X (%08X, %08X, %08X)\n", e->name, R32(c->esp),
                             R32(c->esp + 4), R32(c->esp + 8), R32(c->esp + 12));
    e->fn(c);
    if (g_trace > 2) fprintf(stderr, "[kernel]   -> %08X\n", c->eax);
    c->esp += 4 + (e->args == 0xFF ? 0 : 4u * e->args);
}

/* ================================================================ start-up */
static uint32_t var_addr[0x170];

static void *ticker(void *arg) {
    (void)arg;
    for (;;) {                       /* KeTickCount: milliseconds since boot (an aligned store, no lock needed) */
        W32(g_tick_var, (uint32_t)((mono_ns() - g_boot_ns) / 1000000u));
        usleep(1000);
    }
    return NULL;
}

/* kill -USR1 <pid>: print each guest thread's registers (as last stored by lifted code: a register held in a host
 * register inside a lifted function can be stale) and its top of stack. For finding where a run spins. */
void kernel_dump_threads(FILE *f) {
    for (int i = 0; i < nall_threads; i++) {
        GThread *t = all_threads[i]; Cpu *c = &t->cpu;
        fprintf(f, "thread %u: eax=%08X ecx=%08X edx=%08X ebx=%08X esp=%08X ebp=%08X esi=%08X edi=%08X\n  stack:",
                t->id, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
        for (int k = 0; k < 12; k++) fprintf(f, " %08X", R32(c->esp + 4 * k));
        fprintf(f, "\n");
    }
}
static void dump_threads(int sig) { (void)sig; kernel_dump_threads(stderr); }

void kernel_init(const char *disc_dir, const char *hdd_dir) {
    signal(SIGUSR1, dump_threads);
    snprintf(g_disc, sizeof g_disc, "%s", disc_dir);
    snprintf(g_hdd, sizeof g_hdd, "%s", hdd_dir);
    const char *tr = getenv("FOTR_TRACE");
    g_trace = tr ? atoi(tr) : 0;
    g_boot_ns = mono_ns();
    /* exported variables */
    for (size_t i = 0; i < NEXPORTS; i++) if (exports[i].var) var_addr[exports[i].ord] = kernel_data_alloc(0x100, 16);
    uint32_t v;
    v = var_addr[0x144]; W16(v, 1); W16(v + 2, 0); W16(v + 4, 5838); W16(v + 6, 1);   /* XboxKrnlVersion 1.0.5838.1 */
    v = var_addr[0x142]; W32(v, 0x20); W8(v + 4, 0xD2); W8(v + 5, 0xD4);              /* XboxHardwareInfo */
    W32(var_addr[0x028], 3);                                                           /* HalDiskCachePartitionCount */
    W32(var_addr[0x0A4], 0);                                                           /* LaunchDataPage: none */
    W32(var_addr[0x164], 0);
    g_tick_var = var_addr[0x09C];
    /* the thunk table: header 0x158, XOR the retail key; ordinals with the high bit, zero-terminated */
    uint32_t thunk = R32(0x10158) ^ 0x5B6D40B6u;
    for (uint32_t a = thunk; R32(a); a += 4) {
        uint32_t ord = R32(a) & 0x7FFFFFFFu;
        const Export *e = export_of(ord);
        if (!e) { fprintf(stderr, "kernel import %u is not in the export table\n", ord); exit(1); }
        W32(a, e->var ? var_addr[ord] : KSHIM_BASE + 16 * ord);
    }
    symlink_set("\\??\\D:", "\\Device\\CdRom0");          /* the kernel maps D: to the XBE's directory */
    pthread_t th; pthread_create(&th, NULL, ticker, NULL);
}

uint32_t kernel_call_guest(uint32_t fn, const uint32_t *args, int nargs) {
    static GThread *t;
    pthread_mutex_lock(&gil);
    if (!t) t = thread_new(0x10000, 0x100);
    cur = t;
    Cpu *c = &t->cpu;
    uint32_t sp = c->esp;
    for (int i = nargs - 1; i >= 0; i--) PUSH32(c, args[i]);
    PUSH32(c, 0xFFFFFFF0u);
    guest_call(c, fn);
    c->esp = sp;
    pthread_mutex_unlock(&gil);
    return c->eax;
}

int kernel_boot(uint32_t entry) {
    pthread_mutex_lock(&gil);
    GThread *t = thread_new(0x10000, 0);
    t->start = entry;
    /* the entry point takes no argument: a plain call with a sentinel return address */
    t->ctx = 0;
    if (g_trace) fprintf(stderr, "[kernel] boot: entry 0x%08X\n", entry);
    thread_start(t);
    while (g_threads_live > 0) gwait(0);
    pthread_mutex_unlock(&gil);
    fprintf(stderr, "all guest threads ended\n");
    return 0;
}
