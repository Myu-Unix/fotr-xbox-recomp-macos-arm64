#ifndef FOTR_GUEST_H
#define FOTR_GUEST_H
#include <stdint.h>
void guest_init(void);                 /* reserve the 4 GiB guest address space at g_mem */
int guest_load_xbe(const char *path);  /* copy the XBE header and sections to their virtual addresses */

/* Write tracking of the 64 MiB of physical memory (both views, 0x80000000 and 0xF0000000), for the NV2A's dirty
 * tests (runtime/gpu/vk.c). A tested page is made read-only; the first write to it faults, sets its dirty bit for
 * every client and makes it writable again. Pages are 4 KiB (the Xbox's), protection is per host page (16 KiB). */
#define PHYS_TRACK_PAGES ((64u << 20) / 4096)
void phys_track_lock(void);
void phys_track_unlock(void);
int phys_track_test(uint32_t page, unsigned client);  /* locked: dirty since the last test? clears it, write-protects */
void phys_track_set(uint32_t page, unsigned client);  /* locked: mark dirty */
int phys_track_fault(uintptr_t host);                 /* fault handler: 1 if a tracked page (retry the access) */
void phys_track_will_write(uint32_t a, uint32_t n);   /* before the host kernel writes guest memory (read()) */
extern volatile unsigned phys_track_faults;           /* write faults taken, for FOTR_FPSLOG */
extern volatile unsigned phys_track_epoch;            /* advances whenever a tracked page becomes writable (written) */
#endif
