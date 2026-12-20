/* The port's executable: load Default.xbe into guest memory, replace the kernel and the hardware, run the entry
 * point on a guest thread, and show the picture in a window on the main thread.
 *
 *   build/bin/fotr [unpackedISO]        (FOTR_TRACE=1 or 2 logs kernel activity; FOTR_WINDOW=0 runs headless)
 *
 * Settings come from ./fotr.ini (runtime/config.c), each overridden by its FOTR_<KEY> environment variable; the disc
 * folder from the command line, else the file's `disc`, else unpackedISO.
 */
#include "config.h"
#include "watchdog.h"
#include "guest.h"
#include "kernel.h"
#include "nv2a.h"
#include "apu.h"
#include "display.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <unistd.h>

static uint32_t g_entry;
static volatile int g_guest_running = 1;

static void *boot_main(void *arg) {
    (void)arg;
    int rc = kernel_boot(g_entry);
    g_guest_running = 0;
    exit(rc);
}
static int guest_running(void) { return g_guest_running; }

int main(int argc, char **argv) {
    config_load();                                   /* first: it exports fotr.ini's settings as FOTR_* variables */
    const char *disc = argc > 1 ? argv[1] : config_get("disc") && *config_get("disc") ? config_get("disc") : "unpackedISO";
    char xbe[PATH_MAX], disc_abs[PATH_MAX], hdd[PATH_MAX];
    if (!realpath(disc, disc_abs)) { perror(disc); return 1; }
    snprintf(xbe, sizeof xbe, "%s/Default.xbe", disc_abs);
    const char *h = getenv("FOTR_HDD");
    char cwd[PATH_MAX];
    if (h && *h) snprintf(hdd, sizeof hdd, "%s", h);
    else snprintf(hdd, sizeof hdd, "%s/build/hdd", getcwd(cwd, sizeof cwd) ? cwd : ".");
    guest_init();
    if (guest_load_xbe(xbe)) { fprintf(stderr, "cannot load %s\n", xbe); return 1; }
    kernel_init(disc_abs, hdd);
    /* The APU first: its CoreAudio output failed to start (AudioQueueStart error 'what') when opened while the
     * NV2A's PFIFO thread was creating the Vulkan device on MoltenVK. */
    apu_init();
    nv2a_init();
    g_entry = R32(0x10128) ^ 0xA8FC57ABu;            /* retail XOR key */
    pthread_attr_t at; pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, boot_main, NULL)) { perror("pthread_create"); return 1; }
    watchdog_init();                                 /* freezes and Ctrl-C leave a report (runtime/watchdog.c) */
    display_run(guest_running);
    exit(0);
}
