/* The port's own NV2A (FOTR_RENDERER=native): internal interface between its files.
 *   fifo.c    registers, the pusher, objects (RAMHT, DMA), PCRTC, PVIDEO: the backend runtime/nv2a.c calls
 *   pgraph.c  the graphics engine: methods by object class, Kelvin state
 *   draw.c    vertex state, primitive assembly, vertex fetch (to vec4 floats)
 *   vsh.c     vertex programs translated to GLSL
 *   tex.c     texture state and texel data (formats, swizzle, YUY2)
 *   psh.c     the pixel pipeline (texture stages, register combiners) translated to GLSL
 *   vk.c      the Vulkan renderer: surfaces, clears, draws, write-back */
#ifndef FOTR_GPU_H
#define FOTR_GPU_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>

#define GPU_NO_OBJECT 0xFFFFFFFFu

typedef struct { uint64_t kickoffs, stalls, methods, draws, flips, flips_read, traps, clears, syncs; } GpuStats;
extern GpuStats gpu_stats;
extern int gpu_log;                     /* FOTR_NV2A: 1 counts at exit, 2 object binds, 3 every method */

/* Objects: the instance address (in PRAMIN) of a handle, or GPU_NO_OBJECT; its class; a DMA object's range
 * (base: physical address) */
uint32_t gpu_object(uint32_t handle);
uint32_t gpu_object_class(uint32_t inst);
typedef struct { uint32_t base, limit; int ok; } GpuDma;
GpuDma gpu_dma(uint32_t handle);

extern uint32_t *gpu_pgraph_regs;       /* PGRAPH's register block (0xFD400000), stored by fifo.c */
void gpu_update_irq(void);              /* raise the GPU interrupt if a block has one pending and enabled */

/* pgraph.c: one method on a subchannel; whether the pusher must wait; a register write to PGRAPH's block (stored
 * already), 1 if it may end a stall */
void gpu_method(unsigned subch, uint32_t m, uint32_t v);
extern uint32_t gpu_kelvin[0x2000 / 4];   /* the last value of each Kelvin method */
#define K(m) gpu_kelvin[(m) / 4]
int gpu_pgraph_stalled(void);
void gpu_pgraph_dump(FILE *f);         /* why it stalls, for the watchdog (fifo.c native_dump) */
int gpu_pgraph_write(uint32_t off, uint32_t v);
void gpu_pgraph_init(void);
void gpu_pgraph_report(void);               /* method counts by class (FOTR_NV2A=1) */

/* vk.c. The render target as Kelvin's surface state describes it: guest physical addresses, formats (Kelvin's:
 * colour 1-10, zeta 1 Z16 / 2 Z24S8, 0 none), pitches, the size in memory (anti-aliasing included), swizzled. */
typedef struct {
    uint32_t color_addr, zeta_addr;
    int color_fmt, zeta_fmt, color_pitch, zeta_pitch, w, h, swz, aa_x, aa_y;
} GpuShape;
int gvk_init(void);                     /* 0: no Vulkan (the game still runs, nothing is drawn) */
/* CLEAR_SURFACE: flags as the method's (Z 1, stencil 2, colour channels 0xF0), values raw in the surface formats,
 * the rectangle in surface pixels [x0, x1) x [y0, y1) */
void gvk_clear(const GpuShape *sh, uint32_t flags, uint32_t color, uint32_t zs, int x0, int y0, int x1, int y1);
void gvk_sync(void);                    /* submit, wait, write colour surfaces back to guest memory */
void gpu_surface_shape(GpuShape *sh);   /* pgraph.c: the render target from Kelvin's state */

/* draw.c: Kelvin's vertex methods (1 if the method was one); counts at exit (FOTR_NV2A=1) */
#define GPU_VSH_SLOTS 136
int gpu_draw_method(uint32_t m, uint32_t v);
void gpu_draw_init(void);
void gpu_draw_report(void);
typedef struct { uint64_t prims, drawn, indices, skipped_ff, skipped_nocolor, skipped_bad, textured, depth_only, shadowed; } GpuDrawStats;
extern GpuDrawStats gpu_draw_stats;

/* vsh.c: the program from instruction start as GLSL statements (number of instructions, 0 on failure); the
 * helper functions those statements call */
int gpu_vsh_translate(const uint32_t (*prog)[4], int start, char *glsl, size_t cap);
extern const char gpu_vsh_helpers[];

/* tex.c: one texture stage's state. kind: what the fragment program sees; upload: how texels reach the GPU */
enum { GPU_TEX_NONE, GPU_TEX_2D, GPU_TEX_RECT, GPU_TEX_DEPTH, GPU_TEX_UNSUPPORTED, GPU_TEX_DEPTH_NONE, GPU_TEX_CUBE };
enum { GPU_UP_NONE, GPU_UP_BGRA, GPU_UP_BC1, GPU_UP_BC2, GPU_UP_BC3, GPU_UP_CONVERT };
typedef struct {
    int kind, mode, color, cube, dims, levels, w, h, pitch, bpp, linear, compressed, upload, depth_bits;
    uint32_t addr, size;                /* guest physical, bytes of all levels (of all six faces for a cube map) */
    uint32_t face_size;                 /* a cube map: bytes from one face to the next */
    uint32_t fmt, address, ctl0, filter, border;
} GpuTex;
void gpu_tex_state(int stage, GpuTex *t);
uint32_t gpu_tex_level_offset(const GpuTex *t, int level);
size_t gpu_tex_decode(const GpuTex *t, int level, uint8_t *out, int *w, int *h);

/* psh.c: the fragment program's key (zeroed, then filled: hashed whole) and its translation (the body of main) */
typedef struct {
    uint32_t control, stageprog, fin0, fin1;
    uint32_t other;                     /* SET_SHADER_OTHER_STAGE_INPUT: dot mappings 0-11, input stages 16-23 */
    uint32_t clipmode;                  /* SET_SHADER_CLIP_PLANE_MODE, if a stage is in mode 5 (clip plane) */
    uint32_t c_icw[8], c_ocw[8], a_icw[8], a_ocw[8];
    uint8_t kind[4];                    /* GPU_TEX_* per stage */
    uint8_t alpha_func;                 /* 0: no alpha test, else SET_ALPHA_FUNC & 7, plus 1 */
    uint8_t zpersp;                     /* w-buffered: depth is the interpolated w, written by the fragment shader */
    uint8_t pad[2];
} GpuPsh;
void gpu_psh_state(GpuPsh *p, const int kind[4]);
int gpu_psh_translate(const GpuPsh *p, char *glsl, size_t cap);

/* vk.c: one primitive. Vertices: stride vec4s each; attribute i is vec4 slot[i] of a vertex, or cur[i] if
 * slot[i] < 0. Indices into them, a list: topo 0 points, 1 lines, 2 triangles. The program memory and where it
 * starts; the 192 constants (raw floats) and whether they changed since the last draw that returned 1; the
 * colour write mask (Vulkan's bits: R 1, G 2, B 4, A 8). */
typedef struct {
    const float *verts; int nverts, stride, slot[16]; float cur[16][4];
    const uint32_t *idx; int nidx, topo;
    const uint32_t (*prog)[4]; int prog_start;
    const uint32_t *consts; int consts_dirty;
    uint32_t color_mask;
    GpuTex tex[4];
    GpuPsh psh;
    uint32_t cc[18];                    /* combiner constants, ARGB: c0, c1 of each stage, then the final's */
    uint32_t fog_color, alpha_ref;
    uint32_t blend_en, blend_sf, blend_df, blend_eq, blend_color;   /* SET_BLEND_* as written (GL enums) */
    /* step N5: depth and stencil (functions 0-7 as Vulkan's compare ops; stencil ops as written), culling (0 none,
     * else SET_CULL_FACE), front face (SET_FRONT_FACE), polygon offset (applied if poly_offset), the depth clip
     * range, the window clip (inclusive pixels), fog, the shadow compare function (SET_SHADOW_DEPTH_FUNC & 7) */
    uint32_t ztest, zwrite, zfunc, stest, sfunc, sref, smask_r, smask_w, sop_fail, sop_zfail, sop_zpass;
    uint32_t cull, front, poly_offset, zpersp;
    float poly_factor, poly_units, zclip_min, zclip_max;
    int win_x0, win_y0, win_x1, win_y1;
    uint32_t fog_en, fog_mode; float fog_param[2];
    uint32_t shadow_func;
    /* texture stages 1-3: the bump environment matrix (as stored: 00, 01, 11, 10), luminance scale and offset
     * (SET_TEXTURE_SET_BUMP_ENV_*, raw floats; stage 0 unused); the eye vector (SET_EYE_VECTOR) */
    uint32_t bump_mat[4][4], bump_scale[4], bump_offset[4], eye[3];
} GpuDraw;
int gvk_draw(const GpuShape *sh, const GpuDraw *d);   /* 1 if recorded */
void gvk_report(void);                  /* textures, programs, pipelines (FOTR_NV2A=1, at exit) */

#endif
