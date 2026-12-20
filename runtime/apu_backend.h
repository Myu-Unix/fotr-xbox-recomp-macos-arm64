/* The APU backend behind runtime/apu.c: the port's own (runtime/audio/). It takes the register window at
 * 0xFE800000 (offsets 0-0x7FFFF), 32-bit accesses, the guest lock held. */
#ifndef FOTR_APU_BACKEND_H
#define FOTR_APU_BACKEND_H
#include <stdint.h>

typedef struct {
    const char *name;
    void (*init)(void);
    uint32_t (*read)(uint32_t off);
    void (*write)(uint32_t off, uint32_t v);
} ApuBackend;

extern const ApuBackend apu_backend_native;

#endif
