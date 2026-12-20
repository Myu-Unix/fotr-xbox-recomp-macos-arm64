/* Device registers in the guest address space, trapped by page protection (runtime/mmio.c). */
#ifndef FOTR_MMIO_H
#define FOTR_MMIO_H
#include <stdint.h>

typedef uint32_t (*MmioRead)(uint32_t addr, int size);
typedef void (*MmioWrite)(uint32_t addr, int size, uint32_t v);
/* Route guest accesses to [lo, hi) (16 KiB aligned: host pages) to rd/wr. An 8-byte access is two 4-byte calls. */
void mmio_map(uint32_t lo, uint32_t hi, MmioRead rd, MmioWrite wr);

#endif
