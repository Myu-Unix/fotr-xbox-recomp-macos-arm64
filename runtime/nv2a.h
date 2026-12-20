/* The NV2A GPU under D3D (runtime/nv2a.c), the port's own (runtime/gpu/). */
#ifndef FOTR_NV2A_H
#define FOTR_NV2A_H
#include <stdint.h>
void nv2a_init(void);      /* the GPU, its register ranges and the vertical blank */
const char *nv2a_renderer(void);   /* "native" */
/* The frame being scanned out, downloaded from the renderer into guest memory, or at a resolution scale above 1
 * the renderer's scaled display image (rgba: pixels are R8G8B8A8, width and height scaled). 0 if there is none yet.
 * start: PCRTC's start address. */
typedef struct { const uint8_t *pixels; int width, height, pitch, bpp, rgba, scale; uint32_t start; } Nv2aFrame;
int nv2a_frame(Nv2aFrame *f);
/* Resolution scale: surfaces rendered at n times the game's size (1 to 4; the native renderer: 1 only, for now). Call it without
 * the guest lock held (it takes it): it waits for the GPU to write its surfaces back. */
void nv2a_set_scale(int n);
int nv2a_scale(void);
int nv2a_scale_supported(void);
#include <stdio.h>
const char *nv2a_renderer_name(void);
void nv2a_dump(FILE *f);              /* the renderer's state, for the watchdog (read without the guest lock) */      /* 0: the backend renders at 1x only (native, for now) */
#endif
