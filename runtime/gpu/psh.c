/* The port's own NV2A: the pixel pipeline (texture shader stages and register combiners) translated to GLSL
 * (step N4).
 *
 * Texture stages (SET_SHADER_STAGE_PROGRAM, 5 bits per stage): 0 none (t = 0,0,0,1), 1 2D projective, 2 3D
 * projective (on a 2D texture: projected by w as well), 4 pass-through (t = the clamped coordinates). A linear
 * texture is addressed in texels: its coordinates are scaled by 1/size first. A depth texture (shadow map) is a
 * comparison: in 3D projective mode the texel against r/q (both in the texture's depth units), in 2D projective mode
 * against 0, as xemu's psh.c does; 1 where it passes. The comparison runs in the sampler (vk.c), so a linear filter
 * blends the results of the 2x2 texels (percentage closer). A shadow map whose surface is not on the GPU reads as 1
 * (lit). A cube map read by a 2D or 3D projective stage samples the direction (1, t, -s), as xemu does; mode 3
 * (cube map) samples the coordinates. Mode 5 (clip plane) discards by the sign of each coordinate; modes 6 and 7
 * (bump environment map, without and with luminance) offset the coordinates by an earlier stage's texel through a
 * 2x2 matrix; the dot product modes are below. BRDF (8) and DOT_STR_3D (13, a 3D texture) are reported and read as
 * 0,0,0,1, as is any mode on a texture kind it does not take.
 *
 * Register combiners: up to 8 general stages (SET_COMBINER_CONTROL bits 0-7), each an RGB and an alpha part. Each
 * part reads four inputs A-D (one byte each in the ICW: register 0-3, alpha 4, mapping 5-7) from the registers
 * zero, c0, c1, fog, v0, v1, t0-t3, r0, r1, computes A*B (or A.B), C*D (or C.D) and their sum or a mux on r0.a,
 * applies the output shift/bias, clamps to [-1, 1] and writes up to three registers (OCW: CD 0-3, AB 4-7, sum 8-11,
 * CD dot 12, AB dot 13, mux 14, mapping 15-17, CD and AB blue to alpha 18, 19). Every input of a stage is read
 * before any write. The final combiner (SET_COMBINER_SPECULAR_FOG_CW0/1): rgb = D + mix(C, B, A), alpha = G, with
 * E*F and v1+r0 as extra inputs. r0.a starts as t0.a. Semantics read from xemu (pgraph/glsl/psh.c, psh_regs.h);
 * the code is the port's own.
 *
 * The generated body runs in a fixed main() (vk.c): vD0, vD1, vT[4], vFog (the fog factor) in; tex0-tex3 samplers
 * (sampler2DShadow for a shadow map); pc.cc[18] the
 * combiner constants (c0, c1 of stage i at 2i, 2i+1; the final combiner's at 16, 17); pc.tscale[i].xy; pc.fog;
 * pc.aref. It writes o. */
#include "gpu.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>

typedef struct { char *p; size_t left; int overflow; } Out;
static void emit(Out *o, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(o->p, o->left, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= o->left) { o->overflow = 1; o->left = 0; return; }
    o->p += n; o->left -= (size_t)n;
}

static const char *reg_name(int r, int stage, uint32_t control, char *buf) {
    switch (r) {
    case 0: return "vec4(0.0)";
    case 1: snprintf(buf, 32, "pc.cc[%d]", (stage == 8 ? 16 : (control >> 12 & 1) ? 2 * stage : 0)); return buf;
    case 2: snprintf(buf, 32, "pc.cc[%d]", (stage == 8 ? 17 : (control >> 16 & 1) ? 2 * stage + 1 : 1)); return buf;
    case 3: return "fog";
    case 4: return "v0";
    case 5: return "v1";
    case 8: return "t0";
    case 9: return "t1";
    case 10: return "t2";
    case 11: return "t3";
    case 12: return "r0";
    case 13: return "r1";
    case 14: return "sumv1r0";
    case 15: return "efprod";
    }
    return "vec4(0.0)";
}

/* An input byte as a GLSL expression: rgb (vec3) or alpha (float) */
static void input(Out *o, uint8_t in, int alpha, int stage, uint32_t control) {
    char buf[32], v[64];
    const char *r = reg_name(in & 0xF, stage, control, buf);
    snprintf(v, sizeof v, "%s.%s", r, alpha ? ((in & 0x10) ? "a" : "b") : ((in & 0x10) ? "aaa" : "rgb"));
    switch (in >> 5) {
    case 0: emit(o, "max(%s, 0.0)", v); break;
    case 1: emit(o, "(1.0 - clamp(%s, 0.0, 1.0))", v); break;
    case 2: emit(o, "(2.0 * max(%s, 0.0) - 1.0)", v); break;
    case 3: emit(o, "(1.0 - 2.0 * max(%s, 0.0))", v); break;
    case 4: emit(o, "(max(%s, 0.0) - 0.5)", v); break;
    case 5: emit(o, "(0.5 - max(%s, 0.0))", v); break;
    case 6: emit(o, "%s", v); break;
    case 7: emit(o, "(-%s)", v); break;
    }
}

static const char *out_map(uint32_t flags) {
    switch (flags & 0x38) {
    case 0x08: return "(%s - 0.5)";
    case 0x10: return "(%s * 2.0)";
    case 0x18: return "((%s - 0.5) * 2.0)";
    case 0x20: return "(%s * 4.0)";
    case 0x30: return "(%s * 0.5)";
    }
    return "%s";
}

/* One part (rgb or alpha) of a general stage: computes into ab_, cd_, ms_ (suffix c or a), returns the writes in
 * `writes` (applied after both parts computed) */
static void stage_part(Out *o, Out *writes, uint32_t icw, uint32_t ocw, int alpha, int stage, uint32_t control) {
    const char *T = alpha ? "float" : "vec3", *sfx = alpha ? "a" : "c", *mask = alpha ? "a" : "rgb";
    uint32_t flags = ocw >> 12;
    int cd_dst = (int)(ocw & 0xF), ab_dst = (int)(ocw >> 4 & 0xF), ms_dst = (int)(ocw >> 8 & 0xF);
    if (!cd_dst && !ab_dst && !ms_dst) return;
    int ab_dot = !alpha && (flags & 2), cd_dot = !alpha && (flags & 1), mux = flags & 4;
    const char *map = out_map(flags);
    char e[1024];
    /* the products, unmapped */
    emit(o, "  %s ab%s_ = %s(", T, sfx, ab_dot ? "vec3(dot" : "");
    input(o, (uint8_t)(icw >> 24), alpha, stage, control); emit(o, ab_dot ? ", " : " * ");
    input(o, (uint8_t)(icw >> 16), alpha, stage, control); emit(o, ")%s;\n", ab_dot ? ")" : "");
    emit(o, "  %s cd%s_ = %s(", T, sfx, cd_dot ? "vec3(dot" : "");
    input(o, (uint8_t)(icw >> 8), alpha, stage, control); emit(o, cd_dot ? ", " : " * ");
    input(o, (uint8_t)icw, alpha, stage, control); emit(o, ")%s;\n", cd_dot ? ")" : "");
    if (mux) {
        const char *sel = (control >> 8 & 1) ? "r0.a >= 0.5" : "(uint(r0.a * 255.0) & 1u) == 1u";
        emit(o, "  %s ms%s_ = (%s) ? cd%s_ : ab%s_;\n", T, sfx, sel, sfx, sfx);
    } else emit(o, "  %s ms%s_ = ab%s_ + cd%s_;\n", T, sfx, sfx, sfx);
    struct { int dst; const char *name; int bta; } outs[3] = {
        { ab_dst, "ab", !alpha && (flags & 0x80) }, { cd_dst, "cd", !alpha && (flags & 0x40) }, { ms_dst, "ms", 0 } };
    for (int i = 0; i < 3; i++) {
        if (!outs[i].dst) continue;
        char v[32]; snprintf(v, sizeof v, "%s%s_", outs[i].name, sfx);
        snprintf(e, sizeof e, map, v);
        emit(o, "  %s%s_ = clamp(%s, -1.0, 1.0);\n", outs[i].name, sfx, e);
        char buf[32];
        const char *d = reg_name(outs[i].dst, stage, control, buf);
        if (outs[i].dst < 4 || outs[i].dst > 13 || outs[i].dst == 6 || outs[i].dst == 7) continue;   /* read-only */
        emit(writes, "  %s.%s = %s%s_;\n", d, mask, outs[i].name, sfx);
        if (outs[i].bta) emit(writes, "  %s.a = %s%s_.b;\n", d, outs[i].name, sfx);
    }
}

static int warned_mode[32];

/* The dot product stages (modes 9-17; as xemu's psh.c): a stage dots its texture coordinates (xyz) with an earlier
 * stage's texel, mapped to a vector by the stage's dot mapping (SET_SHADER_OTHER_STAGE_INPUT bits 4(i-1)): 0 the
 * colour as it is, 1-3 signed (-1..1, three roundings), 4 HILO (16-bit pairs), 5-7 hemisphere (as xemu: unmapped).
 * The input stage: stage 1 reads stage 0; stages 2 and 3 the one in bits 16-19 and 20-23. */
static void dot_named(Out *o, const GpuPsh *p, int i, const char *name) {
    int map = (int)(p->other >> (4 * (i - 1)) & 0xF);
    int in = i == 1 ? 0 : i == 2 ? (int)(p->other >> 16 & 0xF) : (int)(p->other >> 20 & 0xF);
    if (in >= i || in > 2) in = i == 3 ? 2 : i - 1;      /* DOT_RFLCT_DIFF reads stage 3's part before t3 exists */
    emit(o, "  float %s;\n  { vec4 col = t%d; vec3 x = col.rgb * 255.0, m;\n", name, in);
    switch (map) {
    case 1: emit(o, "    m = (x - 128.0) / 127.0;\n"); break;
    case 2: emit(o, "    m = mix((x + 0.5) / 127.5, (x - 255.5) / 127.5, step(128.0, x));\n"); break;
    case 3: emit(o, "    m = mix(x / 127.0, (x - 256.0) / 127.0, step(128.0, x));\n"); break;
    case 4: emit(o, "    uvec4 b = uvec4(floor(col * 255.0 + 0.5));\n"
                    "    m = vec3(float(b.a << 8 | b.r) / 65535.0, float(b.g << 8 | b.b) / 65535.0, 1.0);\n"); break;
    default: emit(o, "    m = col.rgb;\n");
    }
    emit(o, "    %s = dot(vT[%d].xyz, m);\n  }\n", name, i);
}
static void dot_of(Out *o, const GpuPsh *p, int i) {
    char name[8]; snprintf(name, sizeof name, "dot%d", i);
    dot_named(o, p, i, name);
}

/* Modes 9-17 at stage i: 1 if t<i> is declared, 0 if the mode is not one of them */
static int dot_stage(Out *o, const GpuPsh *p, int i, int mode) {
    int kind = p->kind[i];
    switch (mode) {
    case 0x11:                                                  /* DOTPRODUCT: feeds the stages after it only */
        if (i < 1 || i > 2) break;
        dot_of(o, p, i);
        emit(o, "  vec4 t%d = vec4(0.0);\n", i);
        return 1;
    case 0x09:                                                  /* DOT_ST: (dot i-1, dot i) into a 2D texture */
        if (i < 2 || kind != GPU_TEX_2D) break;
        dot_of(o, p, i);
        emit(o, "  vec4 t%d = texture(tex%d, vec2(dot%d, dot%d) * pc.tscale[%d].xy);\n", i, i, i - 1, i, i);
        return 1;
    case 0x0B:                                                  /* DOT_RFLCT_DIFF: (dot1, dot2, stage 3's dot) */
        if (i != 2 || kind != GPU_TEX_CUBE) break;
        dot_of(o, p, i);
        dot_named(o, p, 3, "dotn2");
        emit(o, "  vec4 t%d = texture(tex%d, vec3(dot1, dot2, dotn2));\n", i, i);
        return 1;
    case 0x0A:                                                  /* DOT_ZW: depth = dot i-1 / dot i (a DOTPRODUCT
                                                                 * stage before it); in [0, 1] (inferred: D3D's
                                                                 * texm3x2depth); xemu leaves depth alone */
        if (i < 2) break;
        dot_of(o, p, i);
        emit(o, "  gl_FragDepth = clamp(dot%d / dot%d, 0.0, 1.0);\n  vec4 t%d = vec4(0.0);\n", i - 1, i, i);
        return 1;
    case 0x0C:                                                  /* DOT_RFLCT_SPEC: the eye vector reflected */
    case 0x12:                                                  /* DOT_RFLCT_SPEC_CONST: a constant eye vector */
    case 0x0E:                                                  /* DOT_STR_CUBE: (dot1, dot2, dot3) */
        if (i != 3 || kind != GPU_TEX_CUBE) break;
        dot_of(o, p, i);
        emit(o, "  vec3 n3 = vec3(dot1, dot2, dot3);\n");
        if (mode == 0x0C || mode == 0x12)
            emit(o, "  vec3 e3 = %s;\n"
                    "  n3 = 2.0 * n3 * dot(n3, e3) / dot(n3, n3) - e3;\n",
                 mode == 0x0C ? "vec3(vT[1].w, vT[2].w, vT[3].w)" : "pc.eye.xyz");
        emit(o, "  vec4 t%d = texture(tex%d, n3);\n", i, i);
        return 1;
    case 0x0F: case 0x10: {                                     /* DPNDNT_AR / _GB: an earlier texel as coordinates */
        int in = i == 1 ? 0 : i == 2 ? (int)(p->other >> 16 & 0xF) : (int)(p->other >> 20 & 0xF);
        if (i < 1 || in >= i || kind != GPU_TEX_2D) break;
        emit(o, "  vec4 t%d = texture(tex%d, t%d.%s * pc.tscale[%d].xy);\n", i, i, in, mode == 0x0F ? "ar" : "gb", i);
        return 1;
    }
    default: return 0;
    }
    if (!warned_mode[mode]++)
        fprintf(stderr, "[gpu] texture stage mode %d at stage %d (texture kind %d): not implemented (0,0,0,1)\n",
                mode, i, kind);
    emit(o, "  vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
    return 1;
}

/* Bump environment map (6) and with luminance (7), stages 1-3, as xemu's psh.c: the input stage's texel (stage 1
 * reads stage 0, stages 2 and 3 the one SET_SHADER_OTHER_STAGE_INPUT names) gives du, dv from blue and green, read
 * as signed bytes; the matrix (pc.bump) turns them into an offset added to the stage's coordinates, unprojected. With
 * luminance, the texel's rgb is then scaled by scale × red + offset (pc.bumpl). 1 if t<i> is declared. */
static int bump_stage(Out *o, const GpuPsh *p, int i, int mode) {
    int in = i == 1 ? 0 : i == 2 ? (int)(p->other >> 16 & 0xF) : (int)(p->other >> 20 & 0xF);
    int kind = p->kind[i];
    if (i < 1 || in >= i || (kind != GPU_TEX_2D && kind != GPU_TEX_RECT)) {
        if (!warned_mode[mode]++)
            fprintf(stderr, "[gpu] texture stage mode %d at stage %d (texture kind %d): not implemented (0,0,0,1)\n",
                    mode, i, kind);
        emit(o, "  vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
        return 1;
    }
    emit(o, "  vec4 t%d;\n  { vec3 x = t%d.rgb * 255.0;\n"
            "    vec2 d = mix(x.bg / 127.0, (x.bg - 256.0) / 127.0, step(128.0, x.bg));\n"
            "    d = mat2(pc.bump[%d].xy, pc.bump[%d].zw) * d;\n"
            "    t%d = texture(tex%d, (vT[%d].xy + d) * pc.tscale[%d].xy);\n", i, in, i, i, i, i, i, i);
    if (mode == 7) emit(o, "    t%d.rgb *= pc.bumpl[%d].x * t%d.r + pc.bumpl[%d].y;\n", i, i, in, i);
    emit(o, "  }\n");
    return 1;
}

int gpu_psh_translate(const GpuPsh *p, char *glsl, size_t cap) {
    Out o = { glsl, cap, 0 };
    char wbuf[8192];
    /* texture stages */
    /* w-buffered depth (SET_CONTROL0 Z_PERSPECTIVE_ENABLE): the interpolated w (1 / gl_FragCoord.w) plus the
     * polygon offset, culled outside the clip range, stored over zmax (pc.surf.z); pc.zclip: min, max, offset */
    if (p->zpersp)
        emit(&o, "  {\n"
                 "    float zv = 1.0 / gl_FragCoord.w + pc.zclip.z;\n"
                 "    if (isnan(zv) || isinf(zv)) zv = uintBitsToFloat(0x7F7FFFFFu);\n"
                 "    if (zv < pc.zclip.x || zv > pc.zclip.y) discard;\n"
                 "    gl_FragDepth = clamp(zv / pc.surf.z, 0.0, 1.0);\n"
                 "  }\n");
    for (int i = 0; i < 4; i++) {
        int mode = (int)(p->stageprog >> (5 * i) & 0x1F), kind = p->kind[i];
        if (mode == 4) { emit(&o, "  vec4 t%d = clamp(vT[%d], 0.0, 1.0);\n", i, i); continue; }   /* no texture read */
        if (mode == 5) {                /* clip plane: discard where a coordinate is < 0 (mode bit 0) or >= 0 (1) */
            emit(&o, "  vec4 t%d = vec4(0.0);\n", i);
            for (int j = 0; j < 4; j++)
                emit(&o, "  if (vT[%d].%c %s 0.0) discard;\n", i, "xyzw"[j], (p->clipmode >> (4 * i + j) & 1) ? ">=" : "<");
            continue;
        }
        if ((mode == 6 || mode == 7) && bump_stage(&o, p, i, mode)) continue;
        if (mode >= 9 && dot_stage(&o, p, i, mode)) continue;
        if (!mode || kind == GPU_TEX_NONE) { emit(&o, "  vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i); continue; }
        if (kind == GPU_TEX_DEPTH_NONE) { emit(&o, "  vec4 t%d = vec4(1.0);\n", i); continue; }
        if (kind == GPU_TEX_DEPTH) {
            /* a shadow map: the stage's sampler compares (vk.c). 3D projective compares with r/q, scaled to the
             * texture's depth range (pc.tscale.z) and clamped; 2D projective with 0 */
            if (mode == 2)
                emit(&o, "  vec4 t%d = vec4(texture(tex%d, vec3(vT[%d].xy / vT[%d].w * pc.tscale[%d].xy, "
                         "clamp(vT[%d].z / vT[%d].w / pc.tscale[%d].z, 0.0, 1.0))));\n", i, i, i, i, i, i, i, i);
            else if (mode == 1)
                emit(&o, "  vec4 t%d = vec4(texture(tex%d, vec3(vT[%d].xy / vT[%d].w * pc.tscale[%d].xy, 0.0)));\n",
                     i, i, i, i, i);
            else {
                if (!warned_mode[mode]++) fprintf(stderr, "[gpu] shadow map in stage mode %d: reads as lit\n", mode);
                emit(&o, "  vec4 t%d = vec4(1.0);\n", i);
            }
            continue;
        }
        if (kind == GPU_TEX_UNSUPPORTED) { emit(&o, "  vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i); continue; }
        if (kind == GPU_TEX_CUBE) {
            /* a cube map in a 2D (or 3D) projective stage: the direction (1, t, -s) of s, t = xy / w, as xemu's
             * remap2DToCube (observed in FOTR: Bag End's hearth); in the cube map mode, the coordinates themselves */
            if (mode == 1 || mode == 2)
                emit(&o, "  vec4 t%d = texture(tex%d, normalize(vec3(1.0, vT[%d].y / vT[%d].w, -vT[%d].x / vT[%d].w)));\n",
                     i, i, i, i, i, i);
            else if (mode == 3) emit(&o, "  vec4 t%d = texture(tex%d, vT[%d].xyz);\n", i, i, i);
            else {
                if (!warned_mode[mode]++) fprintf(stderr, "[gpu] cube map in stage mode %d: reads as black\n", mode);
                emit(&o, "  vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
            }
            continue;
        }
        switch (mode) {
        case 1:
            emit(&o, "  vec4 t%d = textureProj(tex%d, vec3(vT[%d].xy * pc.tscale[%d].xy, vT[%d].w));\n", i, i, i, i, i);
            break;
        case 2:
            emit(&o, "  vec4 t%d = textureProj(tex%d, vec4(vT[%d].xy * pc.tscale[%d].xy, vT[%d].z, vT[%d].w));\n",
                 i, i, i, i, i, i);
            break;
        default:
            if (!warned_mode[mode]++) fprintf(stderr, "[gpu] texture stage mode %d: not implemented (0,0,0,1)\n", mode);
            emit(&o, "  vec4 t%d = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
        }
    }
    int t0 = (p->stageprog & 0x1F) && p->kind[0] != GPU_TEX_NONE;
    emit(&o, "  vec4 v0 = vD0, v1 = vD1;\n"
             "  vec4 fog = vec4(pc.fog.rgb, clamp(vFog, 0.0, 1.0));\n"   /* the factor from the vertex shader */
             "  vec4 r0 = vec4(0.0, 0.0, 0.0, %s), r1 = vec4(0.0);\n", t0 ? "t0.a" : "1.0");
    int n = (int)(p->control & 0xFF);
    if (n > 8) n = 8;
    for (int s = 0; s < n; s++) {
        Out w = { wbuf, sizeof wbuf, 0 };
        wbuf[0] = 0;
        emit(&o, "  {\n");
        stage_part(&o, &w, p->c_icw[s], p->c_ocw[s], 0, s, p->control);
        stage_part(&o, &w, p->a_icw[s], p->a_ocw[s], 1, s, p->control);
        if (w.overflow) return 0;
        emit(&o, "%s  }\n", wbuf);
    }
    if (p->fin0 || p->fin1) {
        uint32_t f = p->fin1 & 0xFF;
        emit(&o, "  vec4 sumv1r0 = vec4(%s(%s.rgb + %s.rgb%s), 0.0);\n", (f & 0x80) ? "clamp" : "",
             (f & 0x40) ? "(1.0 - v1)" : "v1", (f & 0x20) ? "(1.0 - r0)" : "r0", (f & 0x80) ? ", 0.0, 1.0" : "");
        emit(&o, "  vec4 efprod = vec4(");
        input(&o, (uint8_t)(p->fin1 >> 24), 0, 8, p->control); emit(&o, " * ");
        input(&o, (uint8_t)(p->fin1 >> 16), 0, 8, p->control); emit(&o, ", 0.0);\n");
        emit(&o, "  o.rgb = ");
        input(&o, (uint8_t)p->fin0, 0, 8, p->control); emit(&o, " + mix(");
        input(&o, (uint8_t)(p->fin0 >> 8), 0, 8, p->control); emit(&o, ", ");
        input(&o, (uint8_t)(p->fin0 >> 16), 0, 8, p->control); emit(&o, ", ");
        input(&o, (uint8_t)(p->fin0 >> 24), 0, 8, p->control); emit(&o, ");\n  o.a = ");
        input(&o, (uint8_t)(p->fin1 >> 8), 1, 8, p->control); emit(&o, ";\n");
    } else emit(&o, "  o = r0;\n");
    if (p->alpha_func) {
        static const char *ops[] = { NULL, "<", "==", "<=", ">", "!=", ">=", NULL };
        int fn = p->alpha_func - 1;
        if (fn == 0) emit(&o, "  discard;\n");
        else if (ops[fn]) emit(&o, "  if (!(int(round(clamp(o.a, 0.0, 1.0) * 255.0)) %s pc.aref)) discard;\n", ops[fn]);
    }
    return !o.overflow;
}

/* The pixel pipeline's state from Kelvin's methods: the fragment program's key */
void gpu_psh_state(GpuPsh *p, const int kind[4]) {
    memset(p, 0, sizeof *p);
    p->control = K(0x1E60) & 0x000111FF;
    p->stageprog = K(0x1E70) & 0xFFFFF;
    p->fin0 = K(0x0288); p->fin1 = K(0x028C);
    for (int i = 0; i < 4; i++) {                     /* read only by the modes that use them: kept out of the key */
        int mode = (int)(p->stageprog >> (5 * i) & 0x1F);
        if (i && (mode >= 6 && mode != 8)) p->other = K(0x1E78) & 0x00FF0FFF;   /* bump and dot product modes */
        if (mode == 5) p->clipmode = K(0x17F8) & 0xFFFF;
    }
    int n = (int)(p->control & 0xFF);
    for (int s = 0; s < n && s < 8; s++) {
        p->c_icw[s] = K(0x0AC0 + 4 * s); p->c_ocw[s] = K(0x1E40 + 4 * s);
        p->a_icw[s] = K(0x0260 + 4 * s); p->a_ocw[s] = K(0x0AA0 + 4 * s);
    }
    for (int i = 0; i < 4; i++) p->kind[i] = (uint8_t)kind[i];
    if (K(0x0300) & 1) p->alpha_func = (uint8_t)((K(0x033C) & 7) + 1);    /* SET_ALPHA_TEST_ENABLE, _FUNC */
    if (p->alpha_func == 8) p->alpha_func = 0;                             /* ALWAYS */
}
