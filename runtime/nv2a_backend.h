/* The GPU backend behind runtime/nv2a.c (internal to the GPU files): the port's own NV2A (runtime/gpu/). It reads
 * the push buffer D3D and the game write; nothing above this interface knows how it renders. */
#ifndef FOTR_NV2A_BACKEND_H
#define FOTR_NV2A_BACKEND_H
#include "nv2a.h"
#include <stdint.h>
#include <stdio.h>

#define NV_BASE    0xFD000000u
#define NV_PRAMIN  0x00700000u        /* instance memory window, 1 MiB, plain guest memory */
#define NV_VRAM_SIZE (64u << 20)

/* The video overlay (PVIDEO: XMV movies) as scanned out. format 0: YUY2 (LE_CR8YB8CB8YA8). */
typedef struct {
    uint32_t addr, pitch;
    int format, in_w, in_h, in_s, in_t, out_x, out_y, out_w, out_h, color_key_enabled;
    uint32_t color_key;
    float scale_x, scale_y;
} Nv2aOverlay;

typedef struct {
    const char *name;
    void (*init)(void);
    void (*vblank)(void);             /* guest lock held */
    int (*frame)(Nv2aFrame *f);       /* the picture to show (nv2a_frame) */
    void (*set_scale)(int n);         /* NULL: 1x only */
    void (*dump)(FILE *f);            /* state for the watchdog's report; NULL: none (no guest lock taken) */
} Nv2aBackend;

extern const Nv2aBackend nv2a_backend_native;

/* Shared by the backends (runtime/nv2a.c) */
/* Size and depth of the frame from the mode AvSetDisplayMode was given (it does not program the CRTC). 0: none. */
int nv2a_av_mode(int *w, int *h, int *pitch, int *bpp);
/* Fill f with the frame at physical address start (32/16/15 bpp), with the overlay composited on a copy when o is
 * given and on. 0 if the frame is not a valid one. */
int nv2a_compose(Nv2aFrame *f, uint32_t start, int w, int h, int pitch, int bpp, const Nv2aOverlay *o);
int nv2a_debug(void);                 /* FOTR_NV2A_DEBUG set */

#endif
