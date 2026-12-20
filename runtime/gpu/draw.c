/* The port's own NV2A: Kelvin's vertex state and primitive assembly (step N3).
 *
 * State kept here: the transform program memory (136 instructions; SET_TRANSFORM_PROGRAM_LOAD, the 32 program
 * methods, _START), the 192 transform constants (SET_TRANSFORM_CONSTANT_LOAD and its 32 methods; the viewport
 * offset and scale methods write rows 0x3B and 0x3A, the composite matrix rows 0-3, as on the hardware: D3D's
 * programs read the viewport from c[-37] and c[-38]), the execution mode (2: program), the 16 vertex attributes
 * (format: type 0-3, count 4-7, stride 8-31; offset, bit 31 selecting the vertex B DMA object; the current value
 * set by SET_VERTEX_DATA*).
 *
 * A primitive is everything between SET_BEGIN_END(primitive) and SET_BEGIN_END(0). Its vertices come from one
 * of: the vertex arrays, by index (ARRAY_ELEMENT16/32) or by range (DRAW_ARRAYS); the vertex data inline in the
 * push buffer (INLINE_ARRAY, the enabled attributes packed in order); immediate vertices (SET_VERTEX_DATA* on
 * attribute 0 emits a vertex with every current value). The ranges and indices of one primitive form one
 * stream: a strip continues across DRAW_ARRAYS methods.
 *
 * At the end, the vertices used are converted on the CPU to vec4 floats (the enabled attributes only; the others
 * are the current values, passed to the shader as constants), the primitive is turned into a point, line or
 * triangle list of indices, and both are handed to the renderer (gvk_draw). Observed in FOTR (census, 2026-12-15):
 * no fixed-function transform (no composite matrix method in 917 M methods), so the fixed-function path is not
 * implemented: such draws are counted and skipped. */
#include "gpu.h"
#include "../kernel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define PHYS_SIZE (64u << 20)              /* physical memory as runtime/guest.c maps it */

static uint32_t prog[GPU_VSH_SLOTS][4];
static int prog_load, prog_start, exec_mode;
static uint32_t consts[192][4];
static int const_load, consts_dirty = 1;

typedef struct { int type, count, stride, dma_b; uint32_t offset; float cur[4]; } Attr;
static Attr attr[16];

static int prim;                            /* the open primitive, 0 if none */
static uint32_t *elems; static size_t n_elems, cap_elems;
static uint32_t *inl; static size_t n_inl, cap_inl;
static float *imm; static size_t n_imm, cap_imm;          /* immediate vertices: 16 vec4 each */
static float *verts; static size_t cap_verts;             /* floats */
static uint32_t *idx; static size_t cap_idx;

GpuDrawStats gpu_draw_stats;

static void *grow(void *p, size_t *cap, size_t need, size_t elem) {
    if (need <= *cap) return p;
    size_t c = *cap ? *cap : 4096;
    while (c < need) c *= 2;
    p = realloc(p, c * elem);
    if (!p) { fprintf(stderr, "[gpu] out of memory\n"); abort(); }
    *cap = c;
    return p;
}

static int type_size(int type) {
    switch (type) {
    case 0: case 4: return 1;               /* UB_D3D (BGRA), UB_OGL */
    case 1: case 5: return 2;               /* S1 (normalized), S32K */
    case 2: case 6: return 4;               /* F, CMP (11:11:10 signed normalized) */
    }
    return 0;
}

/* One attribute's value from its bytes in memory */
static void fetch(const Attr *a, const uint8_t *p, float *out) {
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    int n = a->count > 4 ? 4 : a->count;
    switch (a->type) {
    case 0:                                                 /* D3DCOLOR: B, G, R, A in memory */
        out[0] = p[2] / 255.f; out[1] = p[1] / 255.f; out[2] = p[0] / 255.f; out[3] = p[3] / 255.f;
        break;
    case 4: for (int i = 0; i < n; i++) out[i] = p[i] / 255.f; break;
    case 1: for (int i = 0; i < n; i++) { int16_t s; memcpy(&s, p + 2 * i, 2); out[i] = fmaxf(-1.f, s / 32767.f); } break;
    case 5: for (int i = 0; i < n; i++) { int16_t s; memcpy(&s, p + 2 * i, 2); out[i] = s; } break;
    case 2: memcpy(out, p, (size_t)n * 4); break;
    case 6: {
        int32_t v; memcpy(&v, p, 4);
        int32_t x = v << 21 >> 21, y = v << 10 >> 21, z = v >> 22;
        out[0] = fmaxf(-1.f, x / 1023.f); out[1] = fmaxf(-1.f, y / 1023.f); out[2] = fmaxf(-1.f, z / 511.f);
        break;
    }
    }
}

static void set_cur(int slot, int i, float v) { if (slot < 16 && i < 4) attr[slot].cur[i] = v; }

/* SET_VERTEX_DATA* with attribute 0 inside a primitive: one immediate vertex with every current value */
static void immediate_vertex(int slot) {
    if (slot || !prim) return;
    imm = grow(imm, &cap_imm, (n_imm + 1) * 64, sizeof *imm);
    for (int i = 0; i < 16; i++) memcpy(imm + n_imm * 64 + i * 4, attr[i].cur, 16);
    n_imm++;
}

/* ---------------------------------------------------------------- primitive assembly */

/* The NV2A primitive (1 points ... 10 polygon) over vertices 0..n-1 of the stream as a list: indices into idx,
 * returns their count; *topo 0 points, 1 lines, 2 triangles */
static size_t assemble(int p, const uint32_t *s, size_t n, int *topo) {
    size_t k = 0;
    idx = grow(idx, &cap_idx, n * 6 + 6, sizeof *idx);
#define T(a, b, c) (idx[k++] = s[a], idx[k++] = s[b], idx[k++] = s[c])
#define L(a, b) (idx[k++] = s[a], idx[k++] = s[b])
    switch (p) {
    case 1: *topo = 0; for (size_t i = 0; i < n; i++) idx[k++] = s[i]; break;
    case 2: *topo = 1; for (size_t i = 0; i + 1 < n; i += 2) L(i, i + 1); break;
    case 3: case 4:
        *topo = 1;
        for (size_t i = 0; i + 1 < n; i++) L(i, i + 1);
        if (p == 3 && n > 2) L(n - 1, 0);
        break;
    case 5: *topo = 2; for (size_t i = 0; i + 2 < n; i += 3) T(i, i + 1, i + 2); break;
    case 6: *topo = 2;                                          /* odd triangles swapped: the strip's winding kept */
        for (size_t i = 0; i + 2 < n; i++) { if (i & 1) T(i + 1, i, i + 2); else T(i, i + 1, i + 2); }
        break;
    case 7: case 10: *topo = 2; for (size_t i = 1; i + 1 < n; i++) T(0, i, i + 1); break;
    case 8: *topo = 2; for (size_t i = 0; i + 3 < n; i += 4) { T(i, i + 1, i + 2); T(i, i + 2, i + 3); } break;
    case 9: *topo = 2;                                          /* quad i: 2i, 2i+1, 2i+3, 2i+2 */
        for (size_t i = 0; i + 3 < n; i += 2) { T(i, i + 1, i + 3); T(i, i + 3, i + 2); }
        break;
    default: *topo = 2; break;
    }
#undef T
#undef L
    return k;
}

static uint32_t *seq; static size_t cap_seq;
static const uint32_t *sequence(size_t n) {
    if (n > cap_seq) { seq = grow(seq, &cap_seq, n, sizeof *seq); for (size_t i = 0; i < cap_seq; i++) seq[i] = (uint32_t)i; }
    return seq;
}

static float f32(uint32_t v);

/* Step N5: depth, stencil, culling, polygon offset, window clip, fog from Kelvin's state. Values as written: depth
 * and stencil functions are OpenGL's (0x200 + n, the same order as Vulkan's compare ops), stencil operations
 * OpenGL's, cull face 0x404 front / 0x405 back / 0x408 both, front face 0x900 CW / 0x901 CCW. */
static void depth_state(GpuDraw *d, int p) {
    d->ztest = K(0x030C) & 1; d->zwrite = K(0x035C) & 1; d->zfunc = K(0x0354) & 7;
    d->stest = K(0x032C) & 1; d->sfunc = K(0x0364) & 7; d->sref = K(0x0368) & 0xFF;
    d->smask_r = K(0x036C) & 0xFF; d->smask_w = (K(0x0290) & 1) ? K(0x0360) & 0xFF : 0;   /* SET_CONTROL0 bit 0 */
    d->sop_fail = K(0x0370); d->sop_zfail = K(0x0374); d->sop_zpass = K(0x0378);
    d->cull = (K(0x0308) & 1) ? K(0x039C) : 0; d->front = K(0x03A0);
    /* SET_POLY_OFFSET_POINT/LINE/FILL_ENABLE by primitive class */
    d->poly_offset = K(p == 1 ? 0x0330 : (p >= 2 && p <= 4) ? 0x0334 : 0x0338) & 1;
    d->poly_factor = f32(K(0x0384)); d->poly_units = f32(K(0x0388));
    d->zpersp = K(0x0290) >> 16 & 1;                                    /* SET_CONTROL0: Z_PERSPECTIVE_ENABLE */
    if (K(0x0290) & 0x1000) {
        static int warned;
        if (!warned++) fprintf(stderr, "[gpu] floating-point depth (SET_CONTROL0 Z_FORMAT): stored as fixed point\n");
    }
    d->zclip_min = f32(K(0x0394)); d->zclip_max = f32(K(0x0398));
    /* window 0 only (inclusive); the other seven are not used by FOTR (census) */
    if (K(0x02B4) & 1) {
        static int warned;
        if (!warned++) fprintf(stderr, "[gpu] exclusive window clip: ignored\n");
        d->win_x0 = d->win_y0 = 0; d->win_x1 = d->win_y1 = 0xFFF;
    } else {
        d->win_x0 = (int)(K(0x02C0) & 0xFFF); d->win_x1 = (int)(K(0x02C0) >> 16 & 0xFFF);
        d->win_y0 = (int)(K(0x02E0) & 0xFFF); d->win_y1 = (int)(K(0x02E0) >> 16 & 0xFFF);
    }
    d->fog_en = K(0x02A4) & 1; d->fog_mode = K(0x029C);
    d->fog_param[0] = f32(K(0x09C0)); d->fog_param[1] = f32(K(0x09C4));
    d->shadow_func = K(0x1E6C) & 7;
}

static void end_primitive(void) {
    int p = prim;
    prim = 0;
    gpu_draw_stats.prims++;
    if (exec_mode != 2) { gpu_draw_stats.skipped_ff++; return; }
    GpuShape sh; gpu_surface_shape(&sh);
    uint32_t mask = K(0x0358);                              /* SET_COLOR_MASK: A 24, R 16, G 8, B 0 */
    uint32_t cmask = (mask & 0x00FF0000 ? 1 : 0) | (mask & 0x0000FF00 ? 2 : 0) | (mask & 0xFF ? 4 : 0) |
                     (mask & 0xFF000000 ? 8 : 0);
    if (!sh.color_fmt) cmask = 0;
    int ztest = K(0x030C) & 1, stest = K(0x032C) & 1;
    if (!cmask && (!sh.zeta_fmt || !(ztest || stest))) { gpu_draw_stats.skipped_nocolor++; return; }   /* draws nothing */
    if (!cmask) gpu_draw_stats.depth_only++;

    GpuDraw d = { 0 };
    depth_state(&d, p);
    d.prog = (const uint32_t (*)[4])prog; d.prog_start = prog_start;
    d.consts = &consts[0][0]; d.consts_dirty = consts_dirty;
    d.color_mask = cmask;
    for (int i = 0; i < 16; i++) { d.slot[i] = -1; memcpy(d.cur[i], attr[i].cur, 16); }
    /* the pixel pipeline: textures, combiners, blending */
    int kind[4];
    for (int i = 0; i < 4; i++) { gpu_tex_state(i, &d.tex[i]); kind[i] = d.tex[i].kind; }
    gpu_psh_state(&d.psh, kind);
    d.psh.zpersp = (uint8_t)d.zpersp;
    if (kind[0] == GPU_TEX_DEPTH || kind[1] == GPU_TEX_DEPTH || kind[2] == GPU_TEX_DEPTH || kind[3] == GPU_TEX_DEPTH)
        gpu_draw_stats.shadowed++;
    for (int s = 0; s < 8; s++) { d.cc[2 * s] = K(0x0A60 + 4 * s); d.cc[2 * s + 1] = K(0x0A80 + 4 * s); }
    d.cc[16] = K(0x1E20); d.cc[17] = K(0x1E24);                 /* SET_SPECULAR_FOG_FACTOR */
    d.fog_color = K(0x02A8); d.alpha_ref = K(0x0340) & 0xFF;
    for (int i = 1; i < 4; i++) {
        for (int j = 0; j < 4; j++) d.bump_mat[i][j] = K(0x1B28 + 64 * i + 4 * j);
        d.bump_scale[i] = K(0x1B38 + 64 * i); d.bump_offset[i] = K(0x1B3C + 64 * i);
    }
    for (int j = 0; j < 3; j++) d.eye[j] = K(0x181C + 4 * j);
    d.blend_en = K(0x0304) & 1; d.blend_sf = K(0x0344); d.blend_df = K(0x0348);
    d.blend_eq = K(0x0350); d.blend_color = K(0x034C);
    if (kind[0] == GPU_TEX_2D || kind[0] == GPU_TEX_RECT) gpu_draw_stats.textured++;

    size_t nv = 0, ni = 0;
    if (n_imm) {                                            /* immediate vertices: all 16 attributes */
        for (int i = 0; i < 16; i++) d.slot[i] = i;
        d.stride = 16; nv = n_imm;
        verts = grow(verts, &cap_verts, nv * 64, sizeof *verts);
        memcpy(verts, imm, nv * 64 * sizeof *verts);
        ni = assemble(p, sequence(nv), nv, &d.topo);
    } else if (n_inl) {                                     /* inline array: enabled attributes packed */
        int on[16], n_on = 0; size_t vsize = 0;
        for (int i = 0; i < 16; i++)
            if (attr[i].count) { on[n_on] = i; d.slot[i] = n_on++; vsize += (size_t)type_size(attr[i].type) * attr[i].count; }
        if (!vsize) { gpu_draw_stats.skipped_bad++; return; }
        d.stride = n_on; nv = n_inl * 4 / vsize;
        verts = grow(verts, &cap_verts, nv * n_on * 4, sizeof *verts);
        const uint8_t *src = (const uint8_t *)inl;
        for (size_t v = 0; v < nv; v++)
            for (int j = 0; j < n_on; j++) {
                const Attr *a = &attr[on[j]];
                fetch(a, src, verts + (v * n_on + j) * 4);
                src += (size_t)type_size(a->type) * a->count;
            }
        ni = assemble(p, sequence(nv), nv, &d.topo);
    } else if (n_elems) {                                   /* vertex arrays, by element */
        uint32_t lo = UINT32_MAX, hi = 0;
        for (size_t i = 0; i < n_elems; i++) { if (elems[i] < lo) lo = elems[i]; if (elems[i] > hi) hi = elems[i]; }
        nv = (size_t)hi - lo + 1;
        if (nv > (1u << 20)) { gpu_draw_stats.skipped_bad++; return; }
        int on[16], n_on = 0;
        const uint8_t *base[16];
        GpuDma da = gpu_dma(K(0x019C)), db = gpu_dma(K(0x01A0));
        for (int i = 0; i < 16; i++) {
            if (!attr[i].count) continue;
            GpuDma *dm = attr[i].dma_b ? &db : &da;
            uint64_t first = (uint64_t)(dm->base & 0x0FFFFFFF) + attr[i].offset + (uint64_t)lo * attr[i].stride;
            uint64_t last = first + (uint64_t)(hi - lo) * attr[i].stride + 16;
            if (!dm->ok || last > PHYS_SIZE) { gpu_draw_stats.skipped_bad++; return; }
            base[n_on] = g_mem + guest_phys((uint32_t)first);
            on[n_on] = i; d.slot[i] = n_on++;
        }
        d.stride = n_on;
        verts = grow(verts, &cap_verts, nv * (n_on ? n_on : 1) * 4, sizeof *verts);
        for (int j = 0; j < n_on; j++) {
            const Attr *a = &attr[on[j]];
            const uint8_t *s = base[j];
            float *o = verts + j * 4;
            for (size_t v = 0; v < nv; v++, s += a->stride, o += n_on * 4) fetch(a, s, o);
        }
        for (size_t i = 0; i < n_elems; i++) elems[i] -= lo;
        ni = assemble(p, elems, n_elems, &d.topo);
    }
    if (!ni) return;
    d.verts = verts; d.nverts = (int)nv; d.idx = idx; d.nidx = (int)ni;
    if (gvk_draw(&sh, &d)) { consts_dirty = 0; gpu_draw_stats.drawn++; gpu_draw_stats.indices += ni; }
}

/* ---------------------------------------------------------------- methods */

static void store_const(int row, int i, uint32_t v) {
    if (row < 0 || row >= 192) return;
    if (consts[row][i] != v) { consts[row][i] = v; consts_dirty = 1; }
}

static float f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

int gpu_draw_method(uint32_t m, uint32_t v) {
    if (m >= 0x0680 && m < 0x06C0) { int s = (int)(m - 0x0680) / 4; store_const(s / 4, s % 4, v); return 1; }   /* composite */
    if (m >= 0x0A20 && m < 0x0A30) { store_const(0x3B, (int)(m - 0x0A20) / 4, v); return 1; }   /* viewport offset */
    if (m >= 0x0AF0 && m < 0x0B00) { store_const(0x3A, (int)(m - 0x0AF0) / 4, v); return 1; }   /* viewport scale */
    if (m >= 0x0B00 && m < 0x0B80) {                                    /* SET_TRANSFORM_PROGRAM */
        int s = (int)(m - 0x0B00) / 4;
        if (prog_load < GPU_VSH_SLOTS) prog[prog_load][s % 4] = v;
        if (s % 4 == 3) prog_load++;
        return 1;
    }
    if (m >= 0x0B80 && m < 0x0C00) {                                    /* SET_TRANSFORM_CONSTANT */
        int s = (int)(m - 0x0B80) / 4;
        store_const(const_load, s % 4, v);
        if (s % 4 == 3) const_load++;
        return 1;
    }
    if (m >= 0x1720 && m < 0x1760) {                                    /* SET_VERTEX_DATA_ARRAY_OFFSET */
        Attr *a = &attr[(m - 0x1720) / 4];
        a->offset = v & 0x7FFFFFFF; a->dma_b = (int)(v >> 31);
        return 1;
    }
    if (m >= 0x1760 && m < 0x17A0) {                                    /* SET_VERTEX_DATA_ARRAY_FORMAT */
        Attr *a = &attr[(m - 0x1760) / 4];
        a->type = (int)(v & 0xF); a->count = (int)(v >> 4 & 0xF); a->stride = (int)(v >> 8);
        if (a->count && !type_size(a->type)) {
            static int warned;
            if (!warned++) fprintf(stderr, "[gpu] vertex attribute type %d: unknown, disabled\n", a->type);
            a->count = 0;
        }
        return 1;
    }
    switch (m) {
    case 0x17FC:                                                        /* SET_BEGIN_END */
        if (v) { prim = (int)v; n_elems = n_inl = n_imm = 0; }
        else if (prim) end_primitive();
        return 1;
    case 0x1800:                                                        /* ARRAY_ELEMENT16: two indices */
        elems = grow(elems, &cap_elems, n_elems + 2, sizeof *elems);
        elems[n_elems++] = v & 0xFFFF; elems[n_elems++] = v >> 16;
        return 1;
    case 0x1808:                                                        /* ARRAY_ELEMENT32 */
        elems = grow(elems, &cap_elems, n_elems + 1, sizeof *elems);
        elems[n_elems++] = v;
        return 1;
    case 0x1810: {                                                      /* DRAW_ARRAYS: start 0-23, count-1 24-31 */
        uint32_t start = v & 0xFFFFFF, count = (v >> 24) + 1;
        elems = grow(elems, &cap_elems, n_elems + count, sizeof *elems);
        for (uint32_t i = 0; i < count; i++) elems[n_elems++] = start + i;
        return 1;
    }
    case 0x1818:                                                        /* INLINE_ARRAY */
        inl = grow(inl, &cap_inl, n_inl + 1, sizeof *inl);
        inl[n_inl++] = v;
        return 1;
    case 0x1E94: exec_mode = (int)(v & 3); return 1;                    /* SET_TRANSFORM_EXECUTION_MODE */
    case 0x1E9C: prog_load = (int)v; return 1;                          /* SET_TRANSFORM_PROGRAM_LOAD */
    case 0x1EA0: prog_start = v < GPU_VSH_SLOTS ? (int)v : 0; return 1; /* SET_TRANSFORM_PROGRAM_START */
    case 0x1EA4: const_load = (int)v; return 1;                         /* SET_TRANSFORM_CONSTANT_LOAD */
    }
    /* the current value of an attribute (and immediate vertices) */
    if (m >= 0x1500 && m < 0x1528) {                                    /* SET_VERTEX3F, SET_VERTEX4F: attribute 0 */
        int four = m >= 0x1518, s = (int)(m - (four ? 0x1518 : 0x1500)) / 4;
        set_cur(0, s, f32(v));
        if (!four) attr[0].cur[3] = 1;
        if (s == (four ? 3 : 2)) immediate_vertex(0);
        return 1;
    }
    if (m >= 0x1880 && m < 0x1900) {                                    /* SET_VERTEX_DATA2F_M */
        int s = (int)(m - 0x1880) / 4, a = s / 2;
        set_cur(a, s % 2, f32(v)); attr[a].cur[2] = 0; attr[a].cur[3] = 1;
        if (s % 2 == 1) immediate_vertex(a);
        return 1;
    }
    if (m >= 0x1900 && m < 0x1940) {                                    /* SET_VERTEX_DATA2S */
        int a = (int)(m - 0x1900) / 4;
        set_cur(a, 0, (int16_t)(v & 0xFFFF)); set_cur(a, 1, (int16_t)(v >> 16)); attr[a].cur[2] = 0; attr[a].cur[3] = 1;
        immediate_vertex(a);
        return 1;
    }
    if (m >= 0x1940 && m < 0x1980) {                                    /* SET_VERTEX_DATA4UB */
        int a = (int)(m - 0x1940) / 4;
        for (int i = 0; i < 4; i++) set_cur(a, i, (v >> (8 * i) & 0xFF) / 255.f);
        immediate_vertex(a);
        return 1;
    }
    if (m >= 0x1980 && m < 0x1A00) {                                    /* SET_VERTEX_DATA4S_M */
        int s = (int)(m - 0x1980) / 4, a = s / 2;
        set_cur(a, (s % 2) * 2, (int16_t)(v & 0xFFFF)); set_cur(a, (s % 2) * 2 + 1, (int16_t)(v >> 16));
        if (s % 2 == 1) immediate_vertex(a);
        return 1;
    }
    if (m >= 0x1A00 && m < 0x1B00) {                                    /* SET_VERTEX_DATA4F_M */
        int s = (int)(m - 0x1A00) / 4, a = s / 4;
        set_cur(a, s % 4, f32(v));
        if (s % 4 == 3) immediate_vertex(a);
        return 1;
    }
    return 0;
}

void gpu_draw_init(void) {
    for (int i = 0; i < 16; i++) attr[i].cur[3] = 1;
}

void gpu_draw_report(void) {
    GpuDrawStats *s = &gpu_draw_stats;
    fprintf(stderr, "[gpu] primitives %llu: drawn %llu (%llu indices, %llu textured on stage 0, %llu depth only, %llu "
            "reading a shadow map), skipped: fixed function %llu, no colour or depth write %llu, bad %llu\n",
            (unsigned long long)s->prims, (unsigned long long)s->drawn, (unsigned long long)s->indices,
            (unsigned long long)s->textured, (unsigned long long)s->depth_only, (unsigned long long)s->shadowed,
            (unsigned long long)s->skipped_ff, (unsigned long long)s->skipped_nocolor, (unsigned long long)s->skipped_bad);
    gvk_report();
}
