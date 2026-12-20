/* Freeze watchdog and Ctrl-C.
 *
 * A freeze used to leave nothing behind: the window stopped, Ctrl-C did nothing (SDL turns SIGINT into a quit event,
 * which a stuck main thread never reads), and only kill -9 ended it. Now:
 * - If no frame has been presented (D3DDevice_Swap, runtime/framerate.c) for FOTR_WATCHDOG seconds (default 10;
 *   0: off) after the first one, a report goes to build/hang-<date>-<time>.log (or the current directory without
 *   build/), and its path and the renderer's state to stderr. Once per freeze: frames coming back re-arm it. The game
 *   is left running (a long load is not a freeze).
 * - Ctrl-C (or SIGTERM) asks the window loop to return, as closing the window does. If the process has not ended
 *   2 s later, the report is written ("did not quit") and the process exits (130). A second Ctrl-C exits at once.
 *
 * The report: the GPU backend's state (nv2a_dump: the native renderer's pusher, stall reason, last jumps and calls),
 * each guest thread's registers and top of stack, the last kernel calls, then every host thread's call stack (game
 * threads are named "guest N" / "guest DPC"; lifted functions show as their guest address, other functions by
 * name). Host stacks are read by suspending one thread at a time and walking its frame records (arm64 keeps the
 * frame pointer); symbols are looked up after it is resumed, so a thread stopped inside malloc or dyld cannot block
 * the watchdog. */
#include "watchdog.h"
#include "kernel.h"
#include "nv2a.h"
#include "framerate.h"
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static atomic_int sigs;              /* Ctrl-C / SIGTERM received */
static atomic_int quit_req;
static double hang_after = 10;

int watchdog_quit_requested(void) { return atomic_load(&quit_req); }

static void on_signal(int s) {
    (void)s;
    if (atomic_fetch_add(&sigs, 1) > 0) _exit(130);       /* the second one: at once */
    atomic_store(&quit_req, 1);
}

static double now_s(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---------------------------------------------------------------- host stacks */
#define MAX_FRAMES 64
static int read_stack(thread_act_t th, uintptr_t *pcs) {
#if defined(__arm64__)
    arm_thread_state64_t st;
    mach_msg_type_number_t cnt = ARM_THREAD_STATE64_COUNT;
    if (thread_suspend(th) != KERN_SUCCESS) return 0;
    int n = 0;
    if (thread_get_state(th, ARM_THREAD_STATE64, (thread_state_t)&st, &cnt) == KERN_SUCCESS) {
        const uintptr_t mask = 0x00007FFFFFFFFFFFull;      /* no pointer authentication bits */
        pcs[n++] = (uintptr_t)arm_thread_state64_get_pc(st) & mask;
        pcs[n++] = (uintptr_t)arm_thread_state64_get_lr(st) & mask;
        uintptr_t fp = (uintptr_t)arm_thread_state64_get_fp(st) & mask;
        while (n < MAX_FRAMES && fp && !(fp & 7)) {         /* frame record: [fp] caller's fp, [fp+8] return address */
            uintptr_t next = ((uintptr_t *)fp)[0] & mask, ret = ((uintptr_t *)fp)[1] & mask;
            if (!ret) break;
            pcs[n++] = ret;
            if (next <= fp || next - fp > (64u << 20)) break;   /* stacks grow down; stop at anything else */
            fp = next;
        }
    }
    thread_resume(th);
    return n;
#else
    (void)th; (void)pcs;
    return 0;
#endif
}

static void print_frames(FILE *f, const uintptr_t *pcs, int n) {
    int col = 4;
    fputs("   ", f);
    for (int i = 0; i < n; i++) {
        char item[160];
        Dl_info di;
        if (i == 1 && n > 2 && pcs[1] == pcs[2]) continue;      /* lr already in the first frame record */
        if (dladdr((void *)pcs[i], &di) && di.dli_sname) {
            const char *s = di.dli_sname;
            if ((s[0] == 'f' || s[0] == 'o') && s[1] == '_') snprintf(item, sizeof item, " %s", s + 2);
            else snprintf(item, sizeof item, " [%s+0x%lx]", s, (unsigned long)(pcs[i] - (uintptr_t)di.dli_saddr));
        } else snprintf(item, sizeof item, " %#lx", (unsigned long)pcs[i]);
        int len = (int)strlen(item);
        if (col + len > 118) { fputs("\n   ", f); col = 4; }
        fputs(item, f); col += len;
    }
    fputc('\n', f);
}

static void host_threads(FILE *f) {
    thread_act_array_t list; mach_msg_type_number_t count;
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) { fprintf(f, "(task_threads failed)\n"); return; }
    thread_act_t self = mach_thread_self();
    fprintf(f, "host threads (%u), innermost call first; plain hex numbers are guest functions:\n", count);
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        if (list[i] == self) continue;
        uintptr_t pcs[MAX_FRAMES];
        int n = read_stack(list[i], pcs);
        char name[64] = "";
        pthread_t pt = pthread_from_mach_thread_np(list[i]);
        if (pt) pthread_getname_np(pt, name, sizeof name);
        fprintf(f, "- thread %u%s%s%s\n", i, name[0] ? " \"" : "", name, name[0] ? "\"" : "");
        print_frames(f, pcs, n);
    }
    for (mach_msg_type_number_t i = 0; i < count; i++) mach_port_deallocate(mach_task_self(), list[i]);
    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof *list);
}

/* ---------------------------------------------------------------- the report */
void watchdog_report(FILE *f, const char *reason) {
    time_t t = time(NULL); char when[32];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&t));
    fprintf(f, "=== FOTR watchdog report, %s: %s\n", when, reason);
    double last = framerate_last_swap();
    fprintf(f, "frames presented: %u; the last %.1f s ago\n\n", framerate_swaps(), last > 0 ? now_s() - last : -1.0);
    fprintf(f, "--- GPU (%s)\n", nv2a_renderer_name());
    nv2a_dump(f);
    fprintf(f, "\n--- guest threads (registers as last stored by lifted code)\n");
    kernel_dump_threads(f);
    fprintf(f, "\n--- ");
    kernel_dump_trace_to(f);
    fprintf(f, "\n--- ");
    host_threads(f);
    fflush(f);
}

/* Write the report to a file and say where; the GPU part to stderr too */
static void report(const char *reason) {
    char path[256], stamp[32];
    time_t t = time(NULL);
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&t));
    struct stat sb;
    snprintf(path, sizeof path, "%shang-%s.log", stat("build", &sb) == 0 && S_ISDIR(sb.st_mode) ? "build/" : "", stamp);
    FILE *f = fopen(path, "w");
    fprintf(stderr, "\n[watchdog] %s\n", reason);
    fprintf(stderr, "[watchdog] GPU (%s):\n", nv2a_renderer_name());
    nv2a_dump(stderr);
    if (f) { watchdog_report(f, reason); fclose(f); fprintf(stderr, "[watchdog] full report: %s\n", path); }
    else { perror(path); watchdog_report(stderr, reason); }
}

static void *watchdog_main(void *arg) {
    (void)arg;
    pthread_setname_np("watchdog");
    int reported = 0;
    double quit_at = 0;
    for (;;) {
        usleep(100000);
        if (atomic_load(&quit_req)) {
            if (!quit_at) quit_at = now_s();
            else if (now_s() - quit_at > 2.0) {
                report("Ctrl-C: the game did not quit within 2 s");
                _exit(130);
            }
            continue;
        }
        double last = framerate_last_swap();
        if (hang_after <= 0 || last <= 0) continue;
        double idle = now_s() - last;
        if (idle < hang_after) { reported = 0; continue; }
        if (!reported) {
            char why[96]; snprintf(why, sizeof why, "no frame for %.1f s (the game looks frozen)", idle);
            report(why);
            reported = 1;
        }
    }
    return NULL;
}

void watchdog_init(void) {
    const char *e = getenv("FOTR_WATCHDOG");
    if (e) hang_after = atof(e);
    pthread_setname_np("main (window)");                  /* called on the main thread */
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    pthread_t th;
    pthread_create(&th, NULL, watchdog_main, NULL);
}
