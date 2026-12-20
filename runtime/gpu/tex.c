/* The port's own NV2A: texture state and texel data (step N4).
 *
 * Kelvin has four texture stages, each a block of methods at 0x1B00 + 0x40 * stage: OFFSET (in the DMA object),
 * FORMAT (DMA object A or B 0-1, cube map 2, border source 3, dimensionality 4-7, colour format 8-15, mipmap
 * levels 16-19, log2 width 20-23, height 24-27, depth 28-31; a cube map's six faces follow each other, each
 * face its own mip chain rounded up to 128 bytes, as xemu reads them), ADDRESS (wrap modes U 0-3, V 8-11, P 16-19), CONTROL0
 * (enable 30, LOD clamps), CONTROL1 (pitch of a linear texture 16-31), FILTER (LOD bias 0-12, minify 16-23, magnify
 * 24-27), IMAGE_RECT (a linear texture's width 16-31, height 0-15), PALETTE (DMA object 0, length 2-3, offset 6-31),
 * BORDER_COLOR. SET_CONTEXT_DMA_A/B (0x184, 0x188) name the DMA objects. Field layout from xemu's nv2a_regs.h.
 *
 * Swizzled textures (the "SZ" formats) store each mip level in the NV2A's swizzled order, one level after the
 * other; DXT textures are not swizzled (4x4 blocks in rows); linear ("LU_IMAGE") textures have one level, rows
 * `pitch` bytes apart, and are addressed in texels, not in [0, 1].
 *
 * Observed in FOTR (FOTR_NV2A=1 census, boot to Bag End, 2026-12-15): DXT1 (0x0C) and DXT3 (0x0E) for the world,
 * linear A8R8G8B8 (0x12) for the 2D menus, linear X8R8G8B8 (0x1E), YUY2 (0x24) for the movies, swizzled A8R8G8B8
 * (0x06), and linear Y16 depth (0x30), the shadow maps. Each colour format here converts to an upload format:
 * B8G8R8A8 as stored, BC1-3 as stored, or B8G8R8A8 converted on the CPU. A depth texture is not uploaded: it is the
 * zeta surface the GPU rendered, sampled where it is (step N5, vk.c). */
#include "gpu.h"
#include "../kernel.h"
#include <stdio.h>
#include <string.h>

#define PHYS_SIZE (64u << 20)

/* Per colour format: bytes per texel (block bytes for DXT), linear, depth, and how it uploads */
typedef struct { uint8_t bpp, linear, depth, up; } Fmt;
static const Fmt fmts[0x42] = {
    [0x00] = { 1, 0, 0, GPU_UP_CONVERT }, [0x01] = { 1, 0, 0, GPU_UP_CONVERT },     /* Y8, AY8 */
    [0x02] = { 2, 0, 0, GPU_UP_CONVERT }, [0x03] = { 2, 0, 0, GPU_UP_CONVERT },     /* A1R5G5B5, X1R5G5B5 */
    [0x04] = { 2, 0, 0, GPU_UP_CONVERT }, [0x05] = { 2, 0, 0, GPU_UP_CONVERT },     /* A4R4G4B4, R5G6B5 */
    [0x06] = { 4, 0, 0, GPU_UP_BGRA },    [0x07] = { 4, 0, 0, GPU_UP_CONVERT },     /* A8R8G8B8, X8R8G8B8 */
    [0x0C] = { 8, 0, 0, GPU_UP_BC1 }, [0x0E] = { 16, 0, 0, GPU_UP_BC2 }, [0x0F] = { 16, 0, 0, GPU_UP_BC3 },
    [0x10] = { 2, 1, 0, GPU_UP_CONVERT }, [0x11] = { 2, 1, 0, GPU_UP_CONVERT },     /* linear A1R5G5B5, R5G6B5 */
    [0x12] = { 4, 1, 0, GPU_UP_BGRA },    [0x13] = { 1, 1, 0, GPU_UP_CONVERT },     /* linear A8R8G8B8, Y8 */
    [0x19] = { 1, 0, 0, GPU_UP_CONVERT }, [0x1A] = { 2, 0, 0, GPU_UP_CONVERT },     /* A8, A8Y8 */
    [0x1B] = { 1, 1, 0, GPU_UP_CONVERT }, [0x1C] = { 2, 1, 0, GPU_UP_CONVERT },     /* linear AY8, X1R5G5B5 */
    [0x1D] = { 2, 1, 0, GPU_UP_CONVERT }, [0x1E] = { 4, 1, 0, GPU_UP_CONVERT },     /* linear A4R4G4B4, X8R8G8B8 */
    [0x1F] = { 1, 1, 0, GPU_UP_CONVERT }, [0x20] = { 2, 1, 0, GPU_UP_CONVERT },     /* linear A8, A8Y8 */
    [0x24] = { 2, 1, 0, GPU_UP_CONVERT }, [0x25] = { 2, 1, 0, GPU_UP_CONVERT },     /* YUY2, UYVY */
    [0x2C] = { 2, 0, 1, GPU_UP_NONE }, [0x2E] = { 4, 1, 1, GPU_UP_NONE }, [0x2F] = { 4, 1, 1, GPU_UP_NONE },
    [0x30] = { 2, 1, 1, GPU_UP_NONE }, [0x31] = { 2, 1, 1, GPU_UP_NONE },           /* depth: shadow maps */
    [0x3A] = { 4, 0, 0, GPU_UP_CONVERT }, [0x3B] = { 4, 0, 0, GPU_UP_CONVERT }, [0x3C] = { 4, 0, 0, GPU_UP_CONVERT },
    [0x3F] = { 4, 1, 0, GPU_UP_CONVERT }, [0x40] = { 4, 1, 0, GPU_UP_CONVERT }, [0x41] = { 4, 1, 0, GPU_UP_CONVERT },
};

/* An unsupported texture reads as 0,0,0,1: said once per reason (by its first letter) and colour format */
static void unsupported(GpuTex *t, const char *why) {
    static uint8_t said[26][256];
    uint8_t *once = &said[(why[0] - 'a') % 26][t->color & 0xFF];
    if (!*once) {
        *once = 1;
        fprintf(stderr, "[gpu] texture format %02X (format word %08X): %s, reads as black\n", t->color, t->fmt, why);
    }
    t->kind = GPU_TEX_UNSUPPORTED;
}

void gpu_tex_state(int i, GpuTex *t) {
    memset(t, 0, sizeof *t);
    uint32_t b = 0x1B00 + (uint32_t)i * 0x40;
    t->mode = (int)(K(0x1E70) >> (5 * i) & 0x1F);
    /* no texture: the stage is off, disabled, or passes its coordinates through (mode 4: reads no texture) */
    if (!t->mode || t->mode == 4 || !(K(b + 0x0C) >> 30 & 1)) { t->kind = GPU_TEX_NONE; return; }
    uint32_t f = K(b + 4);
    t->fmt = f; t->address = K(b + 8); t->ctl0 = K(b + 0x0C); t->filter = K(b + 0x14); t->border = K(b + 0x24);
    t->color = (int)(f >> 8 & 0xFF);
    t->cube = (int)(f >> 2 & 1);
    t->dims = (int)(f >> 4 & 0xF);
    t->levels = (int)(f >> 16 & 0xF);
    const Fmt *ff = t->color < 0x42 ? &fmts[t->color] : NULL;
    if (!ff || !ff->bpp) { unsupported(t, "format unknown"); return; }
    if (t->dims != 2) { unsupported(t, "dimensionality not 2"); return; }
    if (t->cube && (ff->linear || ff->depth)) { unsupported(t, "linear or depth cube map"); return; }
    t->bpp = ff->bpp; t->linear = ff->linear; t->upload = ff->up;
    t->compressed = ff->up == GPU_UP_BC1 || ff->up == GPU_UP_BC2 || ff->up == GPU_UP_BC3;
    if (t->linear) {
        t->w = (int)(K(b + 0x1C) >> 16); t->h = (int)(K(b + 0x1C) & 0xFFFF);
        t->pitch = (int)(K(b + 0x10) >> 16);
        t->levels = 1;
    } else {
        t->w = 1 << (f >> 20 & 0xF); t->h = 1 << (f >> 24 & 0xF);
        int maxl = 1; for (int s = t->w > t->h ? t->w : t->h; s > 1; s >>= 1) maxl++;
        if (t->levels < 1) t->levels = 1;
        if (t->levels > maxl) t->levels = maxl;
    }
    if (!t->w || !t->h || (t->linear && t->pitch < t->w * t->bpp)) { unsupported(t, "size or pitch invalid"); return; }
    GpuDma d = gpu_dma(K((f & 3) == 2 ? 0x188 : 0x184));
    if (!d.ok) { unsupported(t, "no DMA object"); return; }
    t->addr = d.base + K(b);
    t->size = gpu_tex_level_offset(t, t->levels);
    if (t->cube) {                          /* six faces, each its mip chain, 128-byte aligned (as xemu) */
        t->face_size = (t->size + 127) & ~127u;
        t->size = t->face_size * 6;
    }
    if ((uint64_t)(t->addr & 0x0FFFFFFF) + t->size > PHYS_SIZE) { unsupported(t, "past the end of memory"); return; }
    t->kind = ff->depth ? GPU_TEX_DEPTH : t->cube ? GPU_TEX_CUBE : t->linear ? GPU_TEX_RECT : GPU_TEX_2D;
    /* a depth texture is a zeta surface the GPU rendered (vk.c finds it by address): 16 or 24 bits of depth */
    if (ff->depth) t->depth_bits = ff->bpp == 2 ? 16 : 24;
}

/* Byte offset of a mip level in guest memory (of the end, for level == levels) */
uint32_t gpu_tex_level_offset(const GpuTex *t, int level) {
    if (t->linear) return level ? (uint32_t)(t->pitch * t->h) : 0;
    uint32_t off = 0;
    for (int l = 0; l < level; l++) {
        int w = t->w >> l, h = t->h >> l;
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if (t->compressed) off += (uint32_t)(((w + 3) / 4) * ((h + 3) / 4) * t->bpp);
        else off += (uint32_t)(w * h * t->bpp);
    }
    return off;
}

/* The swizzled offset of (x, y) separates: the bits of x and the bits of y land on disjoint bits */
static uint32_t swz_axis(uint32_t v, int w, int h, int is_y) {
    uint32_t off = 0; int bit = 0;
    for (int sx = 1, sy = 1; sx < w || sy < h; ) {
        if (sx < w) { if (!is_y && (v & (uint32_t)sx)) off |= 1u << bit; bit++; sx <<= 1; }
        if (sy < h) { if (is_y && (v & (uint32_t)sy)) off |= 1u << bit; bit++; sy <<= 1; }
    }
    return off;
}

static uint8_t c5(uint32_t v) { v &= 31; return (uint8_t)(v << 3 | v >> 2); }
static uint8_t c6(uint32_t v) { v &= 63; return (uint8_t)(v << 2 | v >> 4); }
static uint8_t c4(uint32_t v) { v &= 15; return (uint8_t)(v << 4 | v); }
static uint8_t clamp8(int v) { return (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v); }

/* One texel as B, G, R, A */
static void texel(int color, const uint8_t *p, uint8_t *o) {
    uint32_t v;
    switch (color) {
    case 0x00: case 0x13: o[0] = o[1] = o[2] = p[0]; o[3] = 255; break;                     /* Y8 */
    case 0x01: case 0x1B: o[0] = o[1] = o[2] = o[3] = p[0]; break;                          /* AY8 */
    case 0x19: case 0x1F: o[0] = o[1] = o[2] = 255; o[3] = p[0]; break;                     /* A8 */
    case 0x1A: case 0x20: o[0] = o[1] = o[2] = p[0]; o[3] = p[1]; break;                    /* A8Y8 */
    case 0x02: case 0x10: case 0x03: case 0x1C:                                             /* A1R5G5B5 */
        v = (uint32_t)(p[0] | p[1] << 8);
        o[0] = c5(v); o[1] = c5(v >> 5); o[2] = c5(v >> 10);
        o[3] = (color == 0x02 || color == 0x10) ? (v >> 15 ? 255 : 0) : 255;
        break;
    case 0x04: case 0x1D:
        v = (uint32_t)(p[0] | p[1] << 8);
        o[0] = c4(v); o[1] = c4(v >> 4); o[2] = c4(v >> 8); o[3] = c4(v >> 12);
        break;
    case 0x05: case 0x11:
        v = (uint32_t)(p[0] | p[1] << 8);
        o[0] = c5(v); o[1] = c6(v >> 5); o[2] = c5(v >> 11); o[3] = 255;
        break;
    case 0x07: case 0x1E: o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = 255; break;         /* X8R8G8B8 */
    case 0x3A: case 0x3F: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; break;        /* A8B8G8R8 */
    case 0x3B: case 0x40: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;        /* B8G8R8A8 */
    case 0x3C: case 0x41: o[0] = p[1]; o[1] = p[2]; o[2] = p[3]; o[3] = p[0]; break;        /* R8G8B8A8 */
    default: memcpy(o, p, 4); break;
    }
}

/* YUY2 (Y0 U Y1 V) or UYVY (U Y0 V Y1): two texels per 4 bytes. BT.601, studio range. */
static void yuv_row(const uint8_t *s, uint8_t *o, int w, int uyvy) {
    for (int x = 0; x < w; x++) {
        const uint8_t *q = s + (x & ~1) * 2;
        int y = uyvy ? q[1 + (x & 1) * 2] : q[(x & 1) * 2];
        int u = uyvy ? q[0] : q[1], v = uyvy ? q[2] : q[3];
        int c = 298 * (y - 16), d = u - 128, e = v - 128;
        o[x * 4 + 2] = clamp8((c + 409 * e + 128) >> 8);
        o[x * 4 + 1] = clamp8((c - 100 * d - 208 * e + 128) >> 8);
        o[x * 4 + 0] = clamp8((c + 516 * d + 128) >> 8);
        o[x * 4 + 3] = 255;
    }
}

/* Mip level `level` of the texture, tightly packed in its upload format (B8G8R8A8 or BC blocks) at out; returns
 * the bytes written. Width and height of the level in *w, *h. */
size_t gpu_tex_decode(const GpuTex *t, int level, uint8_t *out, int *pw, int *ph) {
    int w = t->w >> level, h = t->h >> level;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    *pw = w; *ph = h;
    const uint8_t *src = g_mem + guest_phys(t->addr) + gpu_tex_level_offset(t, level);
    if (t->compressed) {
        size_t n = (size_t)((w + 3) / 4) * ((h + 3) / 4) * t->bpp;
        memcpy(out, src, n);
        return n;
    }
    size_t row = (size_t)w * 4;
    if (t->linear) {
        for (int y = 0; y < h; y++) {
            const uint8_t *s = src + (size_t)y * t->pitch;
            uint8_t *o = out + y * row;
            if (t->upload == GPU_UP_BGRA) memcpy(o, s, row);
            else if (t->color == 0x24 || t->color == 0x25) yuv_row(s, o, w, t->color == 0x25);
            else for (int x = 0; x < w; x++) texel(t->color, s + (size_t)x * t->bpp, o + x * 4);
        }
        return row * h;
    }
    static uint32_t xs[4096], ys[4096];                     /* swizzle tables for this level */
    if (w > 4096 || h > 4096) return 0;
    for (int x = 0; x < w; x++) xs[x] = swz_axis((uint32_t)x, w, h, 0);
    for (int y = 0; y < h; y++) ys[y] = swz_axis((uint32_t)y, w, h, 1);
    for (int y = 0; y < h; y++) {
        uint8_t *o = out + y * row;
        if (t->upload == GPU_UP_BGRA)
            for (int x = 0; x < w; x++) memcpy(o + x * 4, src + (size_t)(xs[x] | ys[y]) * 4, 4);
        else
            for (int x = 0; x < w; x++) texel(t->color, src + (size_t)(xs[x] | ys[y]) * t->bpp, o + x * 4);
    }
    return row * h;
}
