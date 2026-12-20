/* The Xbox kernel, replaced by host code (milestone 5). See docs/runtime.md.
 *
 * The XBE imports 120 kernel exports through its thunk table. kernel_init() writes, into each slot of the table,
 * either the address of a variable the runtime keeps in guest memory, or a fake code address in the KSHIM range
 * that guest_call() routes to kernel_call(). Guest threads are host threads; only one runs guest code at a time
 * (the guest lock), and it is released while a thread blocks in the kernel. */
#ifndef FOTR_KERNEL_H
#define FOTR_KERNEL_H
#include "x86.h"

#define KSHIM_BASE 0xFF000000u           /* fake code address of kernel export n: KSHIM_BASE + 16 * n */
#define KSHIM_END  0xFF002000u

/* Host paths: the disc (unpackedISO/) and a writable directory for the hard disk partitions. */
void kernel_init(const char *disc_dir, const char *hdd_dir);
/* Run the XBE entry point on a boot thread, then wait for the guest threads. Returns the exit code. */
int kernel_boot(uint32_t entry);
void kernel_call(Cpu *c, uint32_t target);
/* Call a guest function from host code on a guest thread of its own (for tests): args pushed right to left,
 * the stack restored after (cdecl or stdcall alike). Returns eax. */
uint32_t kernel_call_guest(uint32_t fn, const uint32_t *args, int nargs);
/* The kernel calls that led here, for fault reports. */
void kernel_dump_trace(void);
#include <stdio.h>
void kernel_dump_trace_to(FILE *f);   /* the same, to f (the watchdog's report) */
void kernel_dump_threads(FILE *f);    /* each guest thread's registers and top of stack (also kill -USR1) */
/* An Xbox object name (\??\D:\..., \Device\...) to a host path; xpath is rewritten to the device form.
 * Returns 0 if no device the runtime maps holds it. */
int kernel_map_name(char *xpath, size_t xcap, char *hpath, size_t hcap);
/* Cluster size of hard disk partition N (a digit): read it, or record it if set != 0 */
uint32_t kernel_cluster_size(char partition, uint32_t set);
/* Physical addresses (MmGetPhysicalAddress) are guest addresses with the top bit flipped, so contiguous memory
 * (0x80000000 + n) is at physical n, as on the Xbox, and any other guest page still has a physical address of
 * its own. Devices (NV2A, APU) turn a physical address back into a guest address with guest_phys. Physical
 * addresses below 256 MiB are contiguous memory, whatever their high bits (D3D masks them, 0x0FFFFFFF). */
static inline uint32_t guest_phys(uint32_t pa) { return pa < 0x10000000u ? pa | 0x80000000u : pa ^ 0x80000000u; }
static inline uint32_t guest_to_phys(uint32_t a) { return a ^ 0x80000000u; }
/* Guest allocation for runtime code (zeroed, never freed): kernel data region */
uint32_t kernel_data_alloc(uint32_t size, uint32_t align);
/* Pool memory (ExAllocatePool's arena) for runtime objects guest code sees: zeroed, 16-byte aligned */
uint32_t kernel_pool_alloc(uint32_t size);
void kernel_pool_free(uint32_t a);
/* Signal the event behind a guest handle, as NtSetEvent (guest lock held) */
void kernel_set_event_handle(uint32_t handle);
/* Queue a KDPC (guest address, initialized by the caller) to run on the DPC thread (guest lock held) */
void kernel_queue_dpc(uint32_t dpc);
/* The guest lock, for host threads that touch guest state (devices) */
void kernel_lock(void);
void kernel_unlock(void);
/* Raise a device interrupt (bus interrupt level, e.g. 3 for the GPU): its connected service routine runs on the
 * DPC thread, at the next chance. Called with the guest lock held. */
void kernel_interrupt(uint32_t level);

#endif
