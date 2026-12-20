/* The port's own NV2A: the Vulkan renderer (MoltenVK on macOS, called directly: no loader). See
 * docs/recompilation.md ("Native renderer").
 *
 * - One device and queue; commands are recorded into one command buffer as the push buffer runs (on the game's
 *   thread, or the DPC thread, always under the guest lock) and submitted at the end of a frame (gvk_sync).
 * - Surfaces (render targets) are images, found by guest physical address and shape. A new colour surface starts
 *   with the content of guest memory; after each frame the colour surfaces drawn into are written back to guest
 *   memory (the window shows guest memory, runtime/nv2a.c). Zeta surfaces stay on the GPU. All images live in
 *   VK_IMAGE_LAYOUT_GENERAL, and every operation is separated by a full barrier: correctness first.
 * - Drawing uses dynamic rendering (core in Vulkan 1.3, VK_KHR_dynamic_rendering before). Consecutive draws to
 *   the same surface share one rendering instance; a clear, another surface or the end of the frame ends it.
 * - Draws (step N3): no vertex input state. Each draw's vertices (vec4 floats), the 192 constants (when they
 *   changed) and its indices go into one host-visible ring buffer, bound once as a storage buffer; push constants
 *   give the draw's offsets in it and the constant attributes. The vertex shader is the vertex program translated
 *   to GLSL (vsh.c), compiled by glslang, cached by the program's hash. The ring restarts after each submit.
 * - Pixels (step N4): the fragment shader is the texture stages and register combiners translated to GLSL (psh.c),
 *   cached by their state; pipelines are cached by both shaders, topology, colour format, write mask and blend
 *   state. Textures are images found by guest address and format word; their texels are converted (tex.c) into the
 *   ring and copied into the image inside the frame's command buffer. A texture is checked again only after some
 *   write to physical memory (phys_track_epoch); then its pages are tested (write tracking, client 7, the same
 *   mechanism xemu's backend uses) and it is uploaded again only if its content hash changed. A texture overlapping
 *   a colour surface drawn into in this frame syncs first (the surface written back to guest memory). The four
 *   stages are bound as push descriptors (VK_KHR_push_descriptor), with samplers cached by filter, address modes
 *   and border colour. Textures unused for 300 frames are destroyed after a submit once there are over 1024.
 * - Depth (step N5): a rendering instance has the colour surface (unless the draw writes no colour) and the zeta
 *   surface (whenever the shape has one, tests on or off, so that toggling them does not end the instance); depth-only
 *   draws (the shadow maps) have no colour attachment. Pipelines also carry depth and stencil state, culling and the
 *   slope part of the polygon offset (dynamic depth bias); the constant part is added to the screen z in the vertex
 *   shader. W-buffered draws (SET_CONTROL0 bit 16) write the interpolated w from the fragment shader, with depth
 *   clamp so z does not clip them. The window clip is the scissor. A shadow map is sampled where it was rendered: the
 *   zeta surface at the texture's address, through a depth-only view and a comparison sampler. Cube maps are images of
 *   six layers.
 * Formats: A8R8G8B8 / X8R8G8B8 are B8G8R8A8 in memory; R5G6B5 is R5G6B5_UNORM_PACK16; X1R5G5B5 is A1R5G5B5;
 * Z16 is D16; Z24S8 is D32_SFLOAT_S8_UINT (Apple GPUs have no D24S8). */
#include "gpu.h"
#include "../kernel.h"
#include "../guest.h"
#include <vulkan/vulkan.h>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STAGING_SIZE (32u << 20)
#define RING_SIZE (64u << 20)

static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkCommandPool pool;
static VkCommandBuffer cmd, once_cmd;
static VkFence fence;
static int recording, ok, tint;
static PFN_vkCmdBeginRendering begin_rendering;
static PFN_vkCmdEndRendering end_rendering;
static VkPhysicalDeviceMemoryProperties memprops;
static VkBuffer staging;
static VkDeviceMemory staging_mem;
static uint8_t *staging_ptr;
static VkBuffer ring;                   /* vertices, constants, indices of the frame's draws */
static VkDeviceMemory ring_mem;
static uint8_t *ring_ptr;
static size_t ring_off;
static long const_off = -1;             /* the constants last uploaded, in this frame's ring */
static VkDescriptorSetLayout dsl;
static VkPipelineLayout playout;
static VkDescriptorPool dpool;
static VkDescriptorSet dset;
static VkDescriptorSetLayout dsl_tex;  /* set 1: the four texture stages, push descriptors */
static PFN_vkCmdPushDescriptorSetKHR push_desc;
static float max_lod_bias;
static unsigned sync_count;
static int bc_ok;                       /* BC1-3 sampled images (DXT) */
static int bound_valid;                 /* the texture descriptors pushed in this command buffer */
static VkPipeline last_pipeline;
static int pass_open;                   /* a rendering instance is open on pass_c and pass_z (either may be NULL) */
static struct Surf *pass_c, *pass_z;
static VkRect2D last_scissor;
static int depth_clamp_ok;              /* VkPhysicalDeviceFeatures.depthClamp: w-buffered pipelines need it */

typedef struct Surf {
    uint32_t addr;                      /* guest physical */
    int zeta, fmt, pitch, w, h, swz, bpp;
    VkFormat vf;
    VkImageAspectFlags aspect;
    VkImage img;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageView sview;                  /* zeta: the depth aspect alone, to sample it as a shadow map */
    int gpu_newer;                      /* drawn into since the last write-back */
    struct Surf *next;
} Surf;
static Surf *surfaces;

#define CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
    fprintf(stderr, "[gpu] %s: VkResult %d\n", #x, r_); return 0; } } while (0)

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; i++)
        if ((bits & 1u << i) && (memprops.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static void barrier(VkCommandBuffer c) {
    VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT };
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         1, &b, 0, NULL, 0, NULL);
}

static void end_pass(void) {
    if (pass_open) { end_rendering(cmd); pass_open = 0; pass_c = pass_z = NULL; }
}

static void ensure_recording(void) {
    if (recording) return;
    last_pipeline = VK_NULL_HANDLE;
    bound_valid = 0;
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    vkBeginCommandBuffer(cmd, &bi);
    recording = 1;
}

static int submit_wait(VkCommandBuffer c) {
    vkEndCommandBuffer(c);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &c, 0, NULL };
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, UINT64_MAX));
    vkResetFences(dev, 1, &fence);
    return 1;
}

/* ---------------------------------------------------------------- swizzle
 * The NV2A's swizzled layout: the bits of x and y interleaved (x in the lowest bit) for as long as both
 * dimensions have bits left, the larger dimension's remaining bits on top. */
static uint32_t swz_offset(uint32_t x, uint32_t y, int w, int h) {
    uint32_t off = 0; int bit = 0;
    for (int sx = 1, sy = 1; sx < w || sy < h; ) {
        if (sx < w) { if (x & sx) off |= 1u << bit; bit++; sx <<= 1; }
        if (sy < h) { if (y & sy) off |= 1u << bit; bit++; sy <<= 1; }
    }
    return off;
}

/* guest memory <-> tightly packed rows (staging) */
static void copy_surface(Surf *s, uint8_t *packed, int to_guest) {
    uint8_t *g = g_mem + guest_phys(s->addr);
    size_t row = (size_t)s->w * s->bpp;
    if (!s->swz) {
        for (int y = 0; y < s->h; y++) {
            if (to_guest) memcpy(g + (size_t)y * s->pitch, packed + y * row, row);
            else memcpy(packed + y * row, g + (size_t)y * s->pitch, row);
        }
        return;
    }
    for (int y = 0; y < s->h; y++)
        for (int x = 0; x < s->w; x++) {
            uint8_t *gp = g + (size_t)swz_offset((uint32_t)x, (uint32_t)y, s->w, s->h) * s->bpp;
            uint8_t *pp = packed + y * row + (size_t)x * s->bpp;
            if (to_guest) memcpy(gp, pp, (size_t)s->bpp); else memcpy(pp, gp, (size_t)s->bpp);
        }
}

/* ---------------------------------------------------------------- surfaces */
static VkFormat color_format(int fmt, int *bpp) {
    switch (fmt) {
    case 1: case 2: *bpp = 2; return VK_FORMAT_A1R5G5B5_UNORM_PACK16;
    case 3: *bpp = 2; return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 4: case 5: case 6: case 7: case 8: *bpp = 4; return VK_FORMAT_B8G8R8A8_UNORM;
    case 9: *bpp = 1; return VK_FORMAT_R8_UNORM;
    case 10: *bpp = 2; return VK_FORMAT_R8G8_UNORM;
    }
    return VK_FORMAT_UNDEFINED;
}

static void destroy_surface(Surf *s) {
    if (s->sview) vkDestroyImageView(dev, s->sview, NULL);
    vkDestroyImageView(dev, s->view, NULL);
    vkDestroyImage(dev, s->img, NULL);
    vkFreeMemory(dev, s->mem, NULL);
    free(s);
}

static Surf *create_surface(uint32_t addr, int zeta, int fmt, int pitch, int w, int h, int swz) {
    Surf *s = calloc(1, sizeof *s);
    s->addr = addr; s->zeta = zeta; s->fmt = fmt; s->pitch = pitch; s->w = w; s->h = h; s->swz = swz;
    if (zeta) {
        s->vf = fmt == 1 ? VK_FORMAT_D16_UNORM : VK_FORMAT_D32_SFLOAT_S8_UINT;
        s->bpp = fmt == 1 ? 2 : 4;
        s->aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (fmt == 1 ? 0 : VK_IMAGE_ASPECT_STENCIL_BIT);
    } else {
        s->vf = color_format(fmt, &s->bpp);
        s->aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    }
    if (s->vf == VK_FORMAT_UNDEFINED) { free(s); return NULL; }
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = s->vf; ii.extent = (VkExtent3D){ (uint32_t)w, (uint32_t)h, 1 };
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               (zeta ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(dev, &ii, NULL, &s->img) != VK_SUCCESS) { free(s); return NULL; }
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, s->img, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    vkAllocateMemory(dev, &ai, NULL, &s->mem);
    vkBindImageMemory(dev, s->img, s->mem, 0);
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = s->img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = s->vf;
    vi.subresourceRange = (VkImageSubresourceRange){ s->aspect, 0, 1, 0, 1 };
    vkCreateImageView(dev, &vi, NULL, &s->view);
    if (zeta) {
        VkImageViewCreateInfo si = vi;
        si.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
        vkCreateImageView(dev, &si, NULL, &s->sview);
    }

    /* to GENERAL, with the guest memory's content for a colour surface (zeta formats differ in memory) */
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    vkBeginCommandBuffer(once_cmd, &bi);
    VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = s->img; ib.subresourceRange = vi.subresourceRange;
    vkCmdPipelineBarrier(once_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                         0, NULL, 0, NULL, 1, &ib);
    size_t size = (size_t)w * h * s->bpp;
    if (!zeta && size <= STAGING_SIZE) {
        copy_surface(s, staging_ptr, 0);
        VkBufferImageCopy r = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
                                { (uint32_t)w, (uint32_t)h, 1 } };
        vkCmdCopyBufferToImage(once_cmd, staging, s->img, VK_IMAGE_LAYOUT_GENERAL, 1, &r);
    }
    submit_wait(once_cmd);
    if (gpu_log) fprintf(stderr, "[gpu] new %s surface %08X fmt %d %dx%d pitch %d%s\n", zeta ? "zeta" : "colour",
                         addr, fmt, w, h, pitch, swz ? " swizzled" : "");
    return s;
}

/* The surface at addr, created or recreated to the shape given */
static Surf *surface(uint32_t addr, int zeta, int fmt, int pitch, int w, int h, int swz) {
    Surf **pp = &surfaces;
    for (Surf *s = surfaces; s; pp = &s->next, s = s->next) {
        if (s->addr != addr || s->zeta != zeta) continue;
        if (s->fmt == fmt && s->pitch == pitch && s->w == w && s->h == h && s->swz == swz) return s;
        gvk_sync();                                     /* written back, then replaced */
        *pp = s->next;
        destroy_surface(s);
        break;
    }
    Surf *s = create_surface(addr, zeta, fmt, pitch, w, h, swz);
    if (s) { s->next = surfaces; surfaces = s; }
    return s;
}

/* ---------------------------------------------------------------- operations */
static float unorm(uint32_t v, int bits) { return (float)(v & ((1u << bits) - 1)) / (float)((1u << bits) - 1); }

void gvk_clear(const GpuShape *sh, uint32_t flags, uint32_t color, uint32_t zs, int x0, int y0, int x1, int y1) {
    if (!ok) return;
    int want_color = (flags & 0xF0) && sh->color_fmt, want_zeta = (flags & 3) && sh->zeta_fmt;
    Surf *c = want_color ? surface(sh->color_addr, 0, sh->color_fmt, sh->color_pitch, sh->w, sh->h, sh->swz) : NULL;
    Surf *z = want_zeta ? surface(sh->zeta_addr, 1, sh->zeta_fmt, sh->zeta_pitch, sh->w, sh->h, sh->swz) : NULL;
    if (!c && !z) return;
    if (c && (flags & 0xF0) != 0xF0) {
        static int warned;
        if (!warned++) fprintf(stderr, "[gpu] clear with colour mask %X: all channels cleared\n", flags >> 4 & 0xF);
    }
    int w = c ? c->w : z->w, h = c ? c->h : z->h;
    if (c && z && (z->w != w || z->h != h)) { w = w < z->w ? w : z->w; h = h < z->h ? h : z->h; }
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x0 >= x1 || y0 >= y1) return;

    VkClearAttachment att[2]; int n = 0;
    if (c) {
        /* FOTR_NV2A_TINT: a colour per surface shape, not per address (the two back buffers alternate every frame:
         * per address, the screen flashed) */
        if (tint) color = 0xFF000000u | (((uint32_t)c->w * 31u + (uint32_t)c->h * 17u + (uint32_t)c->fmt) * 2654435761u >> 8);
        VkClearAttachment a = { VK_IMAGE_ASPECT_COLOR_BIT, 0 };
        float *f = a.clearValue.color.float32;
        switch (c->fmt) {                               /* the value is raw, in the surface's format */
        case 1: case 2: f[0] = unorm(color >> 10, 5); f[1] = unorm(color >> 5, 5); f[2] = unorm(color, 5);
                        f[3] = c->fmt == 2; if (tint) { f[0] = unorm(color >> 16, 8); f[1] = unorm(color >> 8, 8);
                        f[2] = unorm(color, 8); } break;
        case 3: f[0] = unorm(color >> 11, 5); f[1] = unorm(color >> 5, 6); f[2] = unorm(color, 5); f[3] = 1;
                if (tint) { f[0] = unorm(color >> 16, 8); f[1] = unorm(color >> 8, 8); f[2] = unorm(color, 8); }
                break;
        default: f[0] = unorm(color >> 16, 8); f[1] = unorm(color >> 8, 8); f[2] = unorm(color, 8);
                 f[3] = c->fmt == 8 ? unorm(color >> 24, 8) : (c->fmt == 5 || c->fmt == 7); break;
        }
        att[n++] = a;
    }
    if (z) {
        VkClearAttachment a = { 0 };
        if (flags & 1) a.aspectMask |= VK_IMAGE_ASPECT_DEPTH_BIT;
        if ((flags & 2) && (z->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) a.aspectMask |= VK_IMAGE_ASPECT_STENCIL_BIT;
        a.clearValue.depthStencil.depth = z->fmt == 1 ? unorm(zs, 16) : unorm(zs >> 8, 24);
        a.clearValue.depthStencil.stencil = z->fmt == 1 ? 0 : zs & 0xFF;
        if (a.aspectMask) att[n++] = a;
    }
    ensure_recording();
    end_pass();
    barrier(cmd);
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO }, za = ca;
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    ri.renderArea = (VkRect2D){ { 0, 0 }, { (uint32_t)w, (uint32_t)h } };
    ri.layerCount = 1;
    if (c) {
        ca.imageView = c->view; ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        c->gpu_newer = 1;
    }
    if (z) {
        za.imageView = z->view; za.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = &za;
        if (z->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &za;
    }
    begin_rendering(cmd, &ri);
    VkClearRect r = { { { x0, y0 }, { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } }, 0, 1 };
    vkCmdClearAttachments(cmd, (uint32_t)n, att, 1, &r);
    end_rendering(cmd);
    gpu_stats.clears++;
}

/* ---------------------------------------------------------------- shaders and pipelines */
static VkShaderModule compile(glslang_stage_t stage, const char *src) {
    glslang_input_t in = {
        .language = GLSLANG_SOURCE_GLSL, .stage = stage, .client = GLSLANG_CLIENT_VULKAN,
        .client_version = GLSLANG_TARGET_VULKAN_1_2, .target_language = GLSLANG_TARGET_SPV,
        .target_language_version = GLSLANG_TARGET_SPV_1_5, .code = src, .default_version = 450,
        .default_profile = GLSLANG_NO_PROFILE, .messages = GLSLANG_MSG_DEFAULT_BIT,
        .resource = glslang_default_resource(),
    };
    glslang_shader_t *sh = glslang_shader_create(&in);
    glslang_program_t *pr = NULL;
    VkShaderModule m = VK_NULL_HANDLE;
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        fprintf(stderr, "[gpu] GLSL: %s\n%s\n", glslang_shader_get_info_log(sh), src);
        goto out;
    }
    pr = glslang_program_create();
    glslang_program_add_shader(pr, sh);
    if (!glslang_program_link(pr, GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT)) {
        fprintf(stderr, "[gpu] GLSL link: %s\n", glslang_program_get_info_log(pr));
        goto out;
    }
    glslang_program_SPIRV_generate(pr, stage);
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0,
                                    glslang_program_SPIRV_get_size(pr) * 4, glslang_program_SPIRV_get_ptr(pr) };
    if (vkCreateShaderModule(dev, &mi, NULL, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
out:
    if (pr) glslang_program_delete(pr);
    glslang_shader_delete(sh);
    return m;
}

/* What the vertex shader gets besides the ring: std430, as the GLSL block below */
typedef struct {
    float cur[16][4];                   /* attributes without data: their current value */
    int32_t slot[16];                   /* vec4 index of each attribute in a vertex, -1: cur */
    float surf[4];                      /* surface width, height (pixels), z range (zmax) */
    int32_t stride, vbase, cbase, aref; /* vec4s per vertex; first vertex and constants, vec4 index in the ring;
                                         * the alpha test's reference */
    float cc[18][4];                    /* fragment: combiner constants (RGBA) */
    float tscale[4][4];                 /* per stage: texture coordinate scale (1/size for a linear texture), a
                                         * shadow map's depth range */
    float fog[4];                       /* fog colour */
    float zclip[4];                     /* depth clip min, max; polygon offset for w (fragment), for z (vertex) */
    float fogp[4];                      /* fog parameters 0 and 1, mode (0 linear, 1 exp, 2 exp2, 3-5 the same on
                                         * |factor|), enabled */
    float bump[4][4];                   /* per stage: the bump environment matrix m00, m01, m10, m11 */
    float bumpl[4][4];                  /* per stage: luminance scale, offset */
    float eye[4];                       /* the eye vector (DOT_RFLCT_SPEC_CONST) */
} PushC;
#define PC_BLOCK "layout(push_constant) uniform PC { vec4 cur[16]; ivec4 slot[4]; vec4 surf; " \
                 "int stride, vbase, cbase, aref; vec4 cc[18]; vec4 tscale[4]; vec4 fog; vec4 zclip; vec4 fogp; " \
                 "vec4 bump[4]; vec4 bumpl[4]; vec4 eye; } pc;\n"
#define VARYINGS(io) "layout(location = 0) " io " vec4 vD0;\nlayout(location = 1) " io " vec4 vD1;\n" \
                     "layout(location = 2) " io " vec4 vT[4];\nlayout(location = 6) " io " float vFog;\n"

static const char vs_head[] =
    "#version 450\n"
    PC_BLOCK
    "layout(set = 0, binding = 0, std430) readonly buffer Ring { vec4 d[]; };\n"
    VARYINGS("out")
    "#define C(i) d[pc.cbase + (i)]\n"
    "float clampAwayZeroInf(float t) {     // |w| in [2^-64, 2^64], as the NV2A\n"
    "  return t > 0.0 || floatBitsToUint(t) == 0u ? clamp(t, 5.42101086e-20, 1.84467441e19)\n"
    "                                              : clamp(t, -1.84467441e19, -5.42101086e-20);\n"
    "}\n";
static const char vs_main[] =
    "void main() {\n"
    "  vec4 v[16];\n"
    "  for (int i = 0; i < 16; i++) {\n"
    "    int s = pc.slot[i >> 2][i & 3];\n"
    "    v[i] = s < 0 ? pc.cur[i] : d[pc.vbase + gl_VertexIndex * pc.stride + s];\n"
    "  }\n"
    "  vec4 R[13];\n"
    "  for (int i = 0; i < 12; i++) R[i] = vec4(0.0);\n"
    "  R[12] = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  vec4 O[16];\n"
    "  for (int i = 0; i < 16; i++) O[i] = vec4(0.0, 0.0, 0.0, 1.0);\n"
    "  int A0 = 0;\n";
/* The program leaves oPos in screen space (pixels, z in 0..zmax, divided by w); back to clip space. The constant
 * polygon offset is added to the screen z (z is linear in screen space, so every fragment gets it; the slope part
 * is Vulkan's depth bias). Fog: the program's oFog.x is the distance, turned into the factor by the mode, per
 * vertex, as xemu does (vsh.c: the NV2A's parameters encode the formulas with the -1 and -1.5 terms). */
static const char vs_tail[] =
    "  vec4 p = R[12];\n"
    "  p.xy = trunc(p.xy * 16.0) / 16.0;           // 4 fractional bits, truncated\n"
    "  p.w = clampAwayZeroInf(p.w);\n"
    "  p.xy = (2.0 * p.xy - pc.surf.xy) / pc.surf.xy;\n"
    "  p.z = (p.z + pc.zclip.w) / pc.surf.z;\n"
    "  p.xyz *= p.w;\n"
    "  gl_Position = p;\n"
    "  gl_PointSize = 1.0;\n"
    "  vD0 = clamp(O[3], 0.0, 1.0);\n"
    "  vD1 = clamp(O[4], 0.0, 1.0);\n"
    "  if (pc.fogp.w == 0.0) vFog = 1.0;\n"
    "  else {\n"
    "    float fd = O[5].x, ff;\n"
    "    int m = int(pc.fogp.z);\n"
    "    if (m == 0 || m == 3) ff = pc.fogp.x + fd * pc.fogp.y - 1.0;\n"
    "    else if (m == 1 || m == 4) ff = pc.fogp.x + exp2(fd * pc.fogp.y * 16.0) - 1.5;\n"
    "    else ff = pc.fogp.x + exp2(-fd * fd * pc.fogp.y * pc.fogp.y * 32.0) - 1.5;\n"
    "    if (m >= 3) ff = abs(ff);\n"
    "    float special = (m == 0 || m == 1 || m == 3) ? 1.0 : 0.0;   // for an infinite distance or a NaN factor\n"
    "    vFog = isinf(fd) || isnan(ff) ? special : clamp(ff, -3.40282347e38, 3.40282347e38);\n"
    "  }\n"
    "  for (int i = 0; i < 4; i++) vT[i] = O[9 + i];\n"
    "}\n";
static const char fs_head[] =
    "#version 450\n"
    PC_BLOCK
    VARYINGS("in")
    "layout(location = 0) out vec4 o;\n";

typedef struct Prog { uint64_t hash; VkShaderModule vs; struct Prog *next; } Prog;
static Prog *progs[1024];
static int n_progs;

static uint64_t prog_hash(const uint32_t (*prog)[4], int start) {
    uint64_t h = 1469598103934665603ull;
    for (int n = start; n < GPU_VSH_SLOTS; n++) {
        for (int i = 1; i < 4; i++) h = (h ^ prog[n][i]) * 1099511628211ull;
        if (prog[n][3] & 1) break;
    }
    return h;
}

static Prog *program(const uint32_t (*prog)[4], int start) {
    uint64_t h = prog_hash(prog, start);
    Prog **b = &progs[h & 1023];
    for (Prog *p = *b; p; p = p->next) if (p->hash == h) return p->vs ? p : NULL;
    Prog *p = calloc(1, sizeof *p);
    p->hash = h; p->next = *b; *b = p;
    static char body[96 * 1024];
    int n = gpu_vsh_translate(prog, start, body, sizeof body);
    if (!n) { fprintf(stderr, "[gpu] vertex program at %d: no final instruction\n", start); return NULL; }
    size_t len = sizeof vs_head + strlen(gpu_vsh_helpers) + sizeof vs_main + strlen(body) + sizeof vs_tail;
    char *src = malloc(len);
    snprintf(src, len, "%s%s%s%s%s", vs_head, gpu_vsh_helpers, vs_main, body, vs_tail);
    p->vs = compile(GLSLANG_STAGE_VERTEX, src);
    if (gpu_log > 1 || !p->vs) fprintf(stderr, "[gpu] vertex program %016llX: %d instructions%s\n",
                                       (unsigned long long)h, n, p->vs ? "" : ", failed to compile");
    free(src);
    n_progs++;
    return p->vs ? p : NULL;
}

/* Fragment programs, by the hash of their key (GpuPsh) */
typedef struct Frag { uint64_t hash; VkShaderModule fs; struct Frag *next; } Frag;
static Frag *frags[1024];
static int n_frags;

static VkShaderModule fragment(const GpuPsh *key) {
    uint64_t h = 1469598103934665603ull;
    const uint8_t *b = (const uint8_t *)key;
    for (size_t i = 0; i < sizeof *key; i++) h = (h ^ b[i]) * 1099511628211ull;
    Frag **bucket = &frags[h & 1023];
    for (Frag *f = *bucket; f; f = f->next) if (f->hash == h) return f->fs;
    Frag *f = calloc(1, sizeof *f);
    f->hash = h; f->next = *bucket; *bucket = f;
    static char body[64 * 1024];
    if (!gpu_psh_translate(key, body, sizeof body)) { fprintf(stderr, "[gpu] pixel program: too long\n"); return NULL; }
    char decl[512] = "";                                /* a shadow map's stage is a comparison sampler */
    for (int i = 0; i < 4; i++)
        snprintf(decl + strlen(decl), sizeof decl - strlen(decl), "layout(set = 1, binding = %d) uniform %s tex%d;\n",
                 i, key->kind[i] == GPU_TEX_DEPTH ? "sampler2DShadow" : key->kind[i] == GPU_TEX_CUBE ? "samplerCube" :
                 "sampler2D", i);
    size_t len = sizeof fs_head + strlen(decl) + strlen(body) + 32;
    char *src = malloc(len);
    snprintf(src, len, "%s%svoid main() {\n%s}\n", fs_head, decl, body);
    f->fs = compile(GLSLANG_STAGE_FRAGMENT, src);
    if (gpu_log > 1 || !f->fs) fprintf(stderr, "[gpu] pixel program %016llX: %d combiner stages, stage modes %05X%s\n",
                                       (unsigned long long)h, (int)(key->control & 0xFF), key->stageprog,
                                       f->fs ? "" : ", failed to compile");
    free(src);
    n_frags++;
    return f->fs;
}

/* NV2A blend factors and equations are OpenGL's enums */
static VkBlendFactor blend_factor(uint32_t f) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}
static VkBlendOp blend_op(uint32_t e) {
    switch (e) {
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    }
    return VK_BLEND_OP_ADD;
}

/* NV2A stencil operations are OpenGL's enums */
static VkStencilOp stencil_op(uint32_t op) {
    switch (op) {
    case 0x0000: return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    }
    return VK_STENCIL_OP_KEEP;
}

/* Everything a pipeline is made of. vf, zf: the colour and zeta attachments' formats (UNDEFINED if absent). Depth
 * and stencil: compare ops 0-7 (Vulkan's order, the NV2A's too); zclamp for w-buffered draws (their depth comes
 * from the fragment shader, z must not clip). cull: SET_CULL_FACE's value or 0; front: SET_FRONT_FACE's. */
typedef struct {
    VkShaderModule vs, fs; int topo; VkFormat vf, zf; uint32_t mask, blend_en, sf, df, eq;
    uint32_t ztest, zwrite, zfunc, zclamp, bias, stest, sfunc, sref, smask_r, smask_w, sop[3], cull, front;
} PipeKey;
typedef struct Pipe { PipeKey k; VkPipeline pl; struct Pipe *next; } Pipe;
static Pipe *pipes[1024];

static VkPipeline pipeline(const PipeKey *k) {
    uint64_t hh = 1469598103934665603ull;
    const uint8_t *kb = (const uint8_t *)k;
    for (size_t i = 0; i < sizeof *k; i++) hh = (hh ^ kb[i]) * 1099511628211ull;
    uint32_t h = (uint32_t)(hh & 1023);
    for (Pipe *p = pipes[h]; p; p = p->next)
        if (!memcmp(&p->k, k, sizeof *k)) return p->pl;
    VkShaderModule vs = k->vs; int topo = k->topo; VkFormat vf = k->vf; uint32_t mask = k->mask;
    int has_c = vf != VK_FORMAT_UNDEFINED;
    static const VkPrimitiveTopology topos[] = { VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineShaderStageCreateInfo st[2] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, k->fs, "main", NULL } };
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = topos[topo];
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    /* the NV2A's screen space and Vulkan's framebuffer both have y down (vs_tail keeps the orientation), so
     * clockwise means the same on both */
    rs.cullMode = k->cull == 0x404 ? VK_CULL_MODE_FRONT_BIT : k->cull == 0x405 ? VK_CULL_MODE_BACK_BIT :
                  k->cull == 0x408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_NONE;
    rs.frontFace = k->front == 0x901 ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rs.depthClampEnable = k->zclamp ? VK_TRUE : VK_FALSE;
    rs.depthBiasEnable = k->bias ? VK_TRUE : VK_FALSE;
    rs.lineWidth = 1;
    VkPipelineDepthStencilStateCreateInfo dss = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    dss.depthTestEnable = k->ztest ? VK_TRUE : VK_FALSE;
    dss.depthWriteEnable = k->zwrite ? VK_TRUE : VK_FALSE;
    dss.depthCompareOp = (VkCompareOp)k->zfunc;
    if (k->stest) {
        dss.stencilTestEnable = VK_TRUE;
        dss.front = (VkStencilOpState){ stencil_op(k->sop[0]), stencil_op(k->sop[2]), stencil_op(k->sop[1]),
                                        (VkCompareOp)k->sfunc, k->smask_r, k->smask_w, k->sref };
        dss.back = dss.front;
    }
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = { 0 };
    cba.colorWriteMask = mask;
    if (k->blend_en) {
        cba.blendEnable = VK_TRUE;
        cba.srcColorBlendFactor = cba.srcAlphaBlendFactor = blend_factor(k->sf);
        cba.dstColorBlendFactor = cba.dstAlphaBlendFactor = blend_factor(k->df);
        cba.colorBlendOp = cba.alphaBlendOp = blend_op(k->eq);
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = has_c ? 1 : 0; cb.pAttachments = &cba;
    VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                             VK_DYNAMIC_STATE_DEPTH_BIAS };
    VkPipelineDynamicStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 4, dyn };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    ri.colorAttachmentCount = has_c ? 1 : 0; ri.pColorAttachmentFormats = has_c ? &vf : NULL;
    ri.depthAttachmentFormat = k->zf;
    ri.stencilAttachmentFormat = k->zf == VK_FORMAT_D32_SFLOAT_S8_UINT ? k->zf : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &ri };
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pColorBlendState = &cb;
    gp.pDepthStencilState = k->zf != VK_FORMAT_UNDEFINED ? &dss : NULL;
    gp.pDynamicState = &ds; gp.layout = playout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp, NULL, &pl) != VK_SUCCESS) pl = VK_NULL_HANDLE;
    Pipe *p = calloc(1, sizeof *p);
    p->k = *k; p->pl = pl; p->next = pipes[h]; pipes[h] = p;
    if (!pl) fprintf(stderr, "[gpu] pipeline creation failed\n");
    return pl;
}

/* ---------------------------------------------------------------- textures */
typedef struct Tex {
    uint32_t addr, fmt, pitch, rect;    /* the key: guest physical address, format word, linear pitch and size */
    int w, h, levels, upload;
    uint32_t size;
    uint64_t hash;
    unsigned seq, epoch, used;          /* page sequence and write epoch when last checked; last sync that used it */
    int fresh;                          /* never uploaded */
    VkImage img; VkDeviceMemory mem; VkImageView view;
    struct Tex *next;
} Tex;
static Tex *texs[1024];
static int n_texs;
static uint64_t tex_uploads, tex_upload_bytes, tex_syncs;
static unsigned page_seq[PHYS_TRACK_PAGES], gseq;
#define TRACK_CLIENT 7                  /* xemu's clients are 0-4; only one backend runs */

static VkFormat tex_format(int upload) {
    switch (upload) {
    case GPU_UP_BC1: return VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case GPU_UP_BC2: return VK_FORMAT_BC2_UNORM_BLOCK;
    case GPU_UP_BC3: return VK_FORMAT_BC3_UNORM_BLOCK;
    }
    return VK_FORMAT_B8G8R8A8_UNORM;
}

static int create_image(VkFormat f, int w, int h, int levels, int cube, VkImage *img, VkDeviceMemory *mem,
                        VkImageView *view) {
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = f; ii.extent = (VkExtent3D){ (uint32_t)w, (uint32_t)h, 1 };
    ii.mipLevels = (uint32_t)levels; ii.arrayLayers = cube ? 6 : 1; ii.samples = VK_SAMPLE_COUNT_1_BIT;
    if (cube) ii.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vkCreateImage(dev, &ii, NULL, img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr; vkGetImageMemoryRequirements(dev, *img, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (vkAllocateMemory(dev, &ai, NULL, mem) != VK_SUCCESS) { vkDestroyImage(dev, *img, NULL); return 0; }
    vkBindImageMemory(dev, *img, *mem, 0);
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = *img; vi.viewType = cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
    vi.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)levels, 0, cube ? 6u : 1u };
    vkCreateImageView(dev, &vi, NULL, view);
    return 1;
}

static void to_general(VkCommandBuffer c, VkImage img, int levels, int layers) {
    VkImageMemoryBarrier ib = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = img; ib.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)levels, 0,
                                                                     (uint32_t)layers };
    vkCmdPipelineBarrier(c, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &ib);
}

static uint64_t hash_bytes(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = (h ^ v) * 1099511628211ull; h ^= h >> 29; }
    for (; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h | 1;
}

static uint32_t pa26(uint32_t a) { return a & 0x03FFFFFF; }

/* Decode every level (of every face) of t into the ring and record the copy into tx's image */
static int upload(Tex *tx, const GpuTex *t) {
    int faces = t->kind == GPU_TEX_CUBE ? 6 : 1, levels = t->levels < 16 ? t->levels : 16;
    size_t need = 0;
    for (int l = 0; l < levels; l++) {
        int w = t->w >> l, h = t->h >> l; if (w < 1) w = 1; if (h < 1) h = 1;
        need += (t->compressed ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * t->bpp : (size_t)w * h * 4) + 16;
    }
    need *= (size_t)faces;
    if (need > RING_SIZE / 2) return 0;
    if (((ring_off + 15) & ~(size_t)15) + need > RING_SIZE) gvk_sync();
    ensure_recording();
    end_pass();
    VkBufferImageCopy r[6 * 16];
    int n_r = 0;
    for (int f = 0; f < faces; f++) {
        GpuTex face = *t;
        face.addr = t->addr + (uint32_t)f * t->face_size;
        for (int l = 0; l < levels; l++) {
            size_t off = (ring_off + 15) & ~(size_t)15;
            int w, h;
            size_t n = gpu_tex_decode(&face, l, ring_ptr + off, &w, &h);
            ring_off = off + n;
            r[n_r++] = (VkBufferImageCopy){ off, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)l, (uint32_t)f, 1 },
                                            { 0, 0, 0 }, { (uint32_t)w, (uint32_t)h, 1 } };
            tex_upload_bytes += n;
        }
    }
    barrier(cmd);
    vkCmdCopyBufferToImage(cmd, ring, tx->img, VK_IMAGE_LAYOUT_GENERAL, (uint32_t)n_r, r);
    barrier(cmd);
    tex_uploads++;
    return 1;
}

/* The texture image for a stage's state, its content current */
static Tex *texture(const GpuTex *t) {
    if (t->compressed && !bc_ok) return NULL;
    uint32_t pr = t->linear ? (uint32_t)t->pitch : 0, rect = t->linear ? (uint32_t)(t->w << 16 | t->h) : 0;
    Tex **bucket = &texs[(pa26(t->addr) >> 6 ^ t->fmt * 2654435761u) & 1023];
    Tex *tx = NULL;
    for (Tex *x = *bucket; x; x = x->next)
        if (x->addr == t->addr && x->fmt == t->fmt && x->pitch == pr && x->rect == rect) { tx = x; break; }
    if (!tx) {
        tx = calloc(1, sizeof *tx);
        tx->addr = t->addr; tx->fmt = t->fmt; tx->pitch = pr; tx->rect = rect;
        tx->w = t->w; tx->h = t->h; tx->levels = t->levels; tx->upload = t->upload; tx->size = t->size;
        if (!create_image(tex_format(t->upload), t->w, t->h, t->levels, t->kind == GPU_TEX_CUBE, &tx->img, &tx->mem,
                          &tx->view)) {
            fprintf(stderr, "[gpu] texture %08X %dx%d format %02X: no image\n", t->addr, t->w, t->h, t->color);
            free(tx);
            return NULL;
        }
        ensure_recording();
        end_pass();
        to_general(cmd, tx->img, tx->levels, t->kind == GPU_TEX_CUBE ? 6 : 1);
        tx->fresh = 1;
        tx->next = *bucket; *bucket = tx;
        n_texs++;
        if (gpu_log > 1) fprintf(stderr, "[gpu] new texture %08X format %02X %dx%d, %d levels%s\n", t->addr, t->color,
                                 t->w, t->h, t->levels, t->linear ? ", linear" : "");
    }
    tx->used = sync_count;
    /* drawn into this frame: written back first, which marks its pages written */
    uint32_t lo = pa26(t->addr), hi = lo + t->size;
    for (Surf *s = surfaces; s; s = s->next) {
        if (s->zeta || !s->gpu_newer) continue;
        uint32_t slo = pa26(s->addr), shi = slo + (uint32_t)(s->swz ? s->w * s->h * s->bpp : s->pitch * s->h);
        if (slo < hi && lo < shi) { gvk_sync(); tex_syncs++; break; }
    }
    unsigned e = phys_track_epoch;
    if (!tx->fresh && tx->epoch == e) return tx;
    int stale = tx->fresh;
    phys_track_lock();
    for (uint32_t p = lo >> 12; p <= (hi - 1) >> 12 && p < PHYS_TRACK_PAGES; p++) {
        if (phys_track_test(p, TRACK_CLIENT)) page_seq[p] = ++gseq;
        if (page_seq[p] > tx->seq) stale = 1;
    }
    phys_track_unlock();
    tx->epoch = e; tx->seq = gseq;
    if (!stale) return tx;
    uint64_t h = hash_bytes(g_mem + guest_phys(t->addr), t->size);
    if (!tx->fresh && h == tx->hash) return tx;
    if (!upload(tx, t)) return NULL;
    tx->hash = h; tx->fresh = 0;
    return tx;
}

/* Samplers, by filter, address modes and border colour */
typedef struct { uint32_t filter, address, border; int levels, cmp; VkSampler s; } Samp;
static Samp samps[256];
static int n_samps;
static VkSampler dummy_sampler;
static VkImage dummy_img; static VkDeviceMemory dummy_mem; static VkImageView dummy_view;

static VkSamplerAddressMode wrap(uint32_t m) {
    switch (m) {
    case 1: return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2: return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    }
    return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
}

/* cmp: 0, or a shadow map's comparison (Vulkan's compare op + 1) */
static VkSampler sampler(const GpuTex *t, int cmp) {
    uint32_t filter = t->filter & 0x0F3F1FFF, address = t->address & 0x00070707;
    int levels = t->linear || cmp ? 1 : t->levels;
    for (int i = 0; i < n_samps; i++)
        if (samps[i].filter == filter && samps[i].address == address && samps[i].border == t->border &&
            samps[i].levels == levels && samps[i].cmp == cmp) return samps[i].s;
    if (n_samps == 256) return dummy_sampler;
    unsigned minf = filter >> 16 & 0x3F, magf = filter >> 24 & 0xF;
    int mip = levels > 1 && minf != 1 && minf != 2 && minf != 7;
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = magf == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    si.minFilter = (minf == 1 || minf == 3 || minf == 5) ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    si.mipmapMode = (minf == 3 || minf == 4) ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.addressModeU = wrap(address & 7); si.addressModeV = wrap(address >> 8 & 7); si.addressModeW = wrap(address >> 16 & 7);
    int bias = (int)(filter & 0x1FFF); if (bias & 0x1000) bias -= 0x2000;
    si.mipLodBias = bias / 256.f;
    if (si.mipLodBias > max_lod_bias) si.mipLodBias = max_lod_bias;
    if (si.mipLodBias < -max_lod_bias) si.mipLodBias = -max_lod_bias;
    si.minLod = 0; si.maxLod = mip ? (float)(levels - 1) : 0;
    if (cmp) { si.compareEnable = VK_TRUE; si.compareOp = (VkCompareOp)(cmp - 1); }
    /* Metal has three border colours only (no VK_EXT_custom_border_color on it): the nearest one, by alpha, then by
     * brightness. Said once per colour, and only when an address mode clamps to the border. */
    uint32_t b = t->border, a8 = b >> 24, lum = ((b >> 16 & 0xFF) * 3 + (b >> 8 & 0xFF) * 6 + (b & 0xFF)) / 10;
    si.borderColor = a8 < 0x80 ? VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK :
                     lum >= 0x80 ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
    int border_used = (address & 7) == 4 || (address >> 8 & 7) == 4 || (address >> 16 & 7) == 4;
    if (border_used && b && b != 0xFF000000u && b != 0xFFFFFFFFu) {
        static uint32_t said[16]; static int nsaid;
        int known = 0;
        for (int i = 0; i < nsaid; i++) known |= said[i] == b;
        if (!known && nsaid < 16) {
            said[nsaid++] = b;
            fprintf(stderr, "[gpu] border colour %08X: %s instead (Metal has three)\n", b,
                    a8 < 0x80 ? "transparent black" : lum >= 0x80 ? "opaque white" : "opaque black");
        }
    }
    VkSampler s;
    if (vkCreateSampler(dev, &si, NULL, &s) != VK_SUCCESS) return dummy_sampler;
    samps[n_samps++] = (Samp){ filter, address, t->border, levels, cmp, s };
    return s;
}

static VkImageView bound_view[4];
static VkSampler bound_samp[4];

/* ---------------------------------------------------------------- draws */
static long ring_put(const void *src, size_t n) {           /* 16-aligned offset, -1 if the ring is full */
    size_t off = (ring_off + 15) & ~(size_t)15;
    if (off + n > RING_SIZE) return -1;
    memcpy(ring_ptr + off, src, n);
    ring_off = off + n;
    return (long)off;
}

static void argb(uint32_t v, float *o) {
    o[0] = (v >> 16 & 0xFF) / 255.f; o[1] = (v >> 8 & 0xFF) / 255.f; o[2] = (v & 0xFF) / 255.f; o[3] = (v >> 24) / 255.f;
}

/* The zeta surface whose memory a depth texture names (a shadow map rendered this frame or before), or NULL */
static Surf *zeta_at(uint32_t addr) {
    for (Surf *s = surfaces; s; s = s->next)
        if (s->zeta && pa26(s->addr) == pa26(addr)) return s;
    return NULL;
}

/* xemu's psh.c compares texel OP reference; a Vulkan sampler reference OP texel: the operands swapped */
static const uint8_t shadow_cmp[8] = { VK_COMPARE_OP_NEVER, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_EQUAL,
                                       VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_NOT_EQUAL,
                                       VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_ALWAYS };

int gvk_draw(const GpuShape *sh, const GpuDraw *d) {
    if (!ok) return 0;
    /* textures first: an upload may submit the frame so far */
    VkImageView views[4]; VkSampler samplers[4]; float tscale[4][4];
    GpuPsh psh = d->psh;
    for (int i = 0; i < 4; i++) {
        views[i] = dummy_view; samplers[i] = dummy_sampler;
        tscale[i][0] = tscale[i][1] = 1; tscale[i][2] = tscale[i][3] = 0;
        const GpuTex *t = &d->tex[i];
        if (t->kind == GPU_TEX_DEPTH) {                 /* a shadow map: the zeta surface itself */
            Surf *z = zeta_at(t->addr);
            if (!z) { psh.kind[i] = GPU_TEX_DEPTH_NONE; continue; }
            views[i] = z->sview; samplers[i] = sampler(t, shadow_cmp[d->shadow_func] + 1);
            /* texel coordinates address the surface's memory: scaled by its size; the depth range of the format */
            tscale[i][0] = t->linear ? 1.f / z->w : 1; tscale[i][1] = t->linear ? 1.f / z->h : 1;
            tscale[i][2] = t->depth_bits == 16 ? 65535.f : 16777215.f;
            continue;
        }
        if (t->kind != GPU_TEX_2D && t->kind != GPU_TEX_RECT && t->kind != GPU_TEX_CUBE) continue;
        Tex *tx = texture(t);
        if (!tx) { psh.kind[i] = GPU_TEX_UNSUPPORTED; continue; }
        views[i] = tx->view; samplers[i] = sampler(t, 0);
        if (t->linear) { tscale[i][0] = 1.f / t->w; tscale[i][1] = 1.f / t->h; }
    }
    /* the attachments: colour unless nothing is written to it; zeta whenever the surface has one (tests off or on:
     * switching it in and out would end the rendering instance) */
    Surf *c = d->color_mask ? surface(sh->color_addr, 0, sh->color_fmt, sh->color_pitch, sh->w, sh->h, sh->swz) : NULL;
    Surf *z = sh->zeta_fmt ? surface(sh->zeta_addr, 1, sh->zeta_fmt, sh->zeta_pitch, sh->w, sh->h, sh->swz) : NULL;
    if (d->color_mask && !c) return 0;
    if (!c && !z) return 0;
    Prog *pr = program(d->prog, d->prog_start);
    if (!pr) return 0;
    if (!z) psh.zpersp = 0;
    if (psh.zpersp && !depth_clamp_ok) {
        static int warned;
        if (!warned++) fprintf(stderr, "[gpu] w-buffer: no depth clamp on this device, z clips\n");
    }
    VkShaderModule fs = fragment(&psh);
    if (!fs) return 0;
    PipeKey key;
    memset(&key, 0, sizeof key);                        /* hashed and compared whole: padding included */
    key.vs = pr->vs; key.fs = fs; key.topo = d->topo; key.vf = c ? c->vf : VK_FORMAT_UNDEFINED;
    key.zf = z ? z->vf : VK_FORMAT_UNDEFINED; key.mask = c ? d->color_mask : 0;
    if (c && d->blend_en) { key.blend_en = 1; key.sf = d->blend_sf; key.df = d->blend_df; key.eq = d->blend_eq; }
    if (z) {
        key.ztest = d->ztest; key.zwrite = d->ztest && d->zwrite; key.zfunc = d->ztest ? d->zfunc : 7;
        key.zclamp = psh.zpersp && depth_clamp_ok;
        key.bias = d->poly_offset && d->poly_factor != 0 && !psh.zpersp;
        if (d->stest && (z->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)) {
            key.stest = 1; key.sfunc = d->sfunc; key.sref = d->sref; key.smask_r = d->smask_r; key.smask_w = d->smask_w;
            key.sop[0] = d->sop_fail; key.sop[1] = d->sop_zfail; key.sop[2] = d->sop_zpass;
        }
    }
    if (d->topo == 2) { key.cull = d->cull; key.front = d->front; }
    VkPipeline pl = pipeline(&key);
    if (!pl) return 0;
    size_t vbytes = (size_t)d->nverts * d->stride * 16, ibytes = (size_t)d->nidx * 4, cbytes = 192 * 16;
    if (vbytes + ibytes + cbytes + 64 > RING_SIZE) return 0;
    if (((ring_off + 15) & ~(size_t)15) + vbytes + ibytes + cbytes + 48 > RING_SIZE) gvk_sync();   /* ring full */
    ensure_recording();
    if (d->consts_dirty || const_off < 0) const_off = ring_put(d->consts, cbytes);
    long voff = d->stride ? ring_put(d->verts, vbytes) : (long)ring_off;
    long ioff = ring_put(d->idx, ibytes);

    int w = c ? c->w : z->w, h = c ? c->h : z->h;
    if (c && z) { if (z->w < w) w = z->w; if (z->h < h) h = z->h; }
    if (!pass_open || pass_c != c || pass_z != z) {
        end_pass();
        barrier(cmd);
        VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO }, za = ca;
        VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
        ri.renderArea = (VkRect2D){ { 0, 0 }, { (uint32_t)w, (uint32_t)h } };
        ri.layerCount = 1;
        if (c) {
            ca.imageView = c->view; ca.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            ri.colorAttachmentCount = 1; ri.pColorAttachments = &ca;
        }
        if (z) {
            za.imageView = z->view; za.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            za.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; za.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            ri.pDepthAttachment = &za;
            if (z->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &za;
        }
        begin_rendering(cmd, &ri);
        VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 };
        vkCmdSetViewport(cmd, 0, 1, &vp);
        last_scissor = (VkRect2D){ { -1, -1 }, { 0, 0 } };
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 0, 1, &dset, 0, NULL);
        pass_open = 1; pass_c = c; pass_z = z;
    }
    /* the window clip (window 0, inclusive) as the scissor, in surface pixels */
    {
        int x0 = d->win_x0 * sh->aa_x, y0 = d->win_y0 * sh->aa_y;
        int x1 = (d->win_x1 + 1) * sh->aa_x, y1 = (d->win_y1 + 1) * sh->aa_y;
        if (x1 > w) x1 = w;
        if (y1 > h) y1 = h;
        if (x0 > x1) x0 = x1;
        if (y0 > y1) y0 = y1;
        VkRect2D sc = { { x0, y0 }, { (uint32_t)(x1 - x0), (uint32_t)(y1 - y0) } };
        if (memcmp(&sc, &last_scissor, sizeof sc)) { vkCmdSetScissor(cmd, 0, 1, &sc); last_scissor = sc; }
    }
    if (pl != last_pipeline) { vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl); last_pipeline = pl; }
    if (!bound_valid || memcmp(views, bound_view, sizeof views) || memcmp(samplers, bound_samp, sizeof samplers)) {
        VkDescriptorImageInfo ii[4];
        VkWriteDescriptorSet wd[4];
        for (int i = 0; i < 4; i++) {
            ii[i] = (VkDescriptorImageInfo){ samplers[i], views[i], VK_IMAGE_LAYOUT_GENERAL };
            wd[i] = (VkWriteDescriptorSet){ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, VK_NULL_HANDLE, (uint32_t)i, 0, 1,
                                            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii[i], NULL, NULL };
        }
        push_desc(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, playout, 1, 4, wd);
        memcpy(bound_view, views, sizeof views); memcpy(bound_samp, samplers, sizeof samplers);
        bound_valid = 1;
    }
    if (key.blend_en) { float bc[4]; argb(d->blend_color, bc); vkCmdSetBlendConstants(cmd, bc); }
    if (key.bias) vkCmdSetDepthBias(cmd, 0, 0, d->poly_factor);     /* the slope part; the constant one in vs_tail */
    PushC pc;
    memcpy(pc.cur, d->cur, sizeof pc.cur);
    memcpy(pc.slot, d->slot, sizeof pc.slot);
    pc.surf[0] = (float)sh->w / sh->aa_x; pc.surf[1] = (float)sh->h / sh->aa_y;
    pc.surf[2] = sh->zeta_fmt == 1 ? 65535.f : 16777215.f; pc.surf[3] = 0;
    pc.stride = d->stride; pc.vbase = (int32_t)(voff / 16); pc.cbase = (int32_t)(const_off / 16);
    pc.aref = (int32_t)d->alpha_ref;
    for (int i = 0; i < 18; i++) argb(d->cc[i], pc.cc[i]);
    memcpy(pc.tscale, tscale, sizeof tscale);
    memset(pc.bump, 0, sizeof pc.bump); memset(pc.bumpl, 0, sizeof pc.bumpl);
    for (int i = 1; i < 4; i++) {                       /* stored 00, 01, 11, 10 (as xemu's SET_TEXTURE_SET_BUMP_ENV_MAT) */
        memcpy(&pc.bump[i][0], &d->bump_mat[i][0], 4); memcpy(&pc.bump[i][1], &d->bump_mat[i][1], 4);
        memcpy(&pc.bump[i][2], &d->bump_mat[i][3], 4); memcpy(&pc.bump[i][3], &d->bump_mat[i][2], 4);
        memcpy(&pc.bumpl[i][0], &d->bump_scale[i], 4); memcpy(&pc.bumpl[i][1], &d->bump_offset[i], 4);
    }
    memcpy(pc.eye, d->eye, 12); pc.eye[3] = 0;
    pc.fog[0] = (d->fog_color & 0xFF) / 255.f; pc.fog[1] = (d->fog_color >> 8 & 0xFF) / 255.f;    /* R in the low byte */
    pc.fog[2] = (d->fog_color >> 16 & 0xFF) / 255.f; pc.fog[3] = (d->fog_color >> 24) / 255.f;
    float units = z && d->poly_offset ? d->poly_units : 0;
    pc.zclip[0] = d->zclip_min; pc.zclip[1] = d->zclip_max;
    pc.zclip[2] = psh.zpersp ? units : 0; pc.zclip[3] = psh.zpersp ? 0 : units;
    int fm;
    switch (d->fog_mode) {                              /* SET_FOG_MODE: OpenGL's enums, then the NV2A's _ABS modes */
    case 0x800: fm = 1; break;
    case 0x801: fm = 2; break;
    case 0x804: fm = 3; break;
    case 0x802: fm = 4; break;
    case 0x803: fm = 5; break;
    default: fm = 0; break;                             /* 0x2601 linear */
    }
    pc.fogp[0] = d->fog_param[0]; pc.fogp[1] = d->fog_param[1]; pc.fogp[2] = (float)fm; pc.fogp[3] = d->fog_en ? 1.f : 0.f;
    vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdBindIndexBuffer(cmd, ring, (VkDeviceSize)ioff, VK_INDEX_TYPE_UINT32);
    vkCmdDrawIndexed(cmd, (uint32_t)d->nidx, 1, 0, 0, 0);
    if (c) c->gpu_newer = 1;
    return 1;
}

/* Submit what was recorded, wait, and write the colour surfaces drawn into back to guest memory */
void gvk_sync(void) {
    if (!ok || !recording) return;
    end_pass();
    barrier(cmd);
    Surf *list[64]; int n = 0; size_t off = 0;
    for (Surf *s = surfaces; s && n < 64; s = s->next) {
        if (s->zeta || !s->gpu_newer) continue;
        size_t size = (size_t)s->w * s->h * s->bpp;
        if (off + size > STAGING_SIZE) { fprintf(stderr, "[gpu] write-back: staging full\n"); break; }
        VkBufferImageCopy r = { off, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 },
                                { (uint32_t)s->w, (uint32_t)s->h, 1 } };
        vkCmdCopyImageToBuffer(cmd, s->img, VK_IMAGE_LAYOUT_GENERAL, staging, 1, &r);
        list[n++] = s;
        off += (size + 255) & ~(size_t)255;
    }
    recording = 0;
    ring_off = 0; const_off = -1;
    if (!submit_wait(cmd)) { ok = 0; return; }
    sync_count++;
    if (n_texs > 1024) {                                /* textures unused for 10 s or so */
        for (int b = 0; b < 1024; b++)
            for (Tex **pp = &texs[b]; *pp; ) {
                Tex *t = *pp;
                if (sync_count - t->used > 300) {
                    *pp = t->next;
                    vkDestroyImageView(dev, t->view, NULL); vkDestroyImage(dev, t->img, NULL); vkFreeMemory(dev, t->mem, NULL);
                    free(t); n_texs--;
                } else pp = &t->next;
            }
    }
    off = 0;
    for (int i = 0; i < n; i++) {
        copy_surface(list[i], staging_ptr + off, 1);
        list[i]->gpu_newer = 0;
        off += ((size_t)list[i]->w * list[i]->h * list[i]->bpp + 255) & ~(size_t)255;
    }
    gpu_stats.syncs++;
}

void gvk_report(void) {
    int n_pipes = 0;
    for (int i = 0; i < 1024; i++) for (Pipe *p = pipes[i]; p; p = p->next) n_pipes++;
    fprintf(stderr, "[gpu] textures %d (%llu uploads, %.1f MiB; %llu syncs for a texture drawn into), samplers %d, "
            "vertex programs %d, pixel programs %d, pipelines %d\n", n_texs, (unsigned long long)tex_uploads,
            tex_upload_bytes / 1048576.0, (unsigned long long)tex_syncs, n_samps, n_progs, n_frags, n_pipes);
}

/* ---------------------------------------------------------------- start-up */
static int init(void) {
    uint32_t n = 0;
    vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
    VkExtensionProperties *ep = calloc(n, sizeof *ep);
    vkEnumerateInstanceExtensionProperties(NULL, &n, ep);
    const char *iext[4]; uint32_t ni = 0; VkInstanceCreateFlags iflags = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(ep[i].extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
            iext[ni++] = VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME;
            iflags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
        }
    free(ep);
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "FOTR", 1, "fotr-gpu", 1, VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ic = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, iflags, &app, 0, NULL, ni, iext };
    CHECK(vkCreateInstance(&ic, NULL, &inst));
    n = 1;
    VkResult er = vkEnumeratePhysicalDevices(inst, &n, &phys);
    if ((er != VK_SUCCESS && er != VK_INCOMPLETE) || !n) { fprintf(stderr, "[gpu] no Vulkan device\n"); return 0; }
    VkPhysicalDeviceProperties pp; vkGetPhysicalDeviceProperties(phys, &pp);
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);

    uint32_t nq = 0; vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, NULL);
    VkQueueFamilyProperties qp[16]; if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qp);
    qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) if (qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfam = i; break; }
    if (qfam == UINT32_MAX) { fprintf(stderr, "[gpu] no graphics queue\n"); return 0; }

    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL);
    ep = calloc(n, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(phys, NULL, &n, ep);
    const char *dext[4]; uint32_t nd = 0; int have_push = 0;
    int core13 = VK_API_VERSION_MINOR(pp.apiVersion) >= 3 || VK_API_VERSION_MAJOR(pp.apiVersion) > 1;
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(ep[i].extensionName, "VK_KHR_portability_subset")) dext[nd++] = "VK_KHR_portability_subset";
        if (!strcmp(ep[i].extensionName, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
            dext[nd++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME; have_push = 1;
        }
        if (!core13 && !strcmp(ep[i].extensionName, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME))
            dext[nd++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
    }
    free(ep);
    VkPhysicalDeviceDynamicRenderingFeatures dr = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES };
    dr.dynamicRendering = VK_TRUE;
    float prio = 1;
    VkDeviceQueueCreateInfo qc = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, qfam, 1, &prio };
    VkPhysicalDeviceFeatures want = { 0 };
    { VkPhysicalDeviceFeatures f; vkGetPhysicalDeviceFeatures(phys, &f); want.textureCompressionBC = f.textureCompressionBC;
      want.depthClamp = f.depthClamp; depth_clamp_ok = f.depthClamp; }
    VkDeviceCreateInfo dc = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &dr, 0, 1, &qc, 0, NULL, nd, dext, &want };
    CHECK(vkCreateDevice(phys, &dc, NULL, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    begin_rendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(dev, core13 ? "vkCmdBeginRendering" : "vkCmdBeginRenderingKHR");
    end_rendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(dev, core13 ? "vkCmdEndRendering" : "vkCmdEndRenderingKHR");
    if (!begin_rendering || !end_rendering) { fprintf(stderr, "[gpu] no dynamic rendering\n"); return 0; }
    push_desc = have_push ? (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR") : NULL;
    if (!push_desc) { fprintf(stderr, "[gpu] no VK_KHR_push_descriptor\n"); return 0; }
    VkPhysicalDeviceFeatures feat; vkGetPhysicalDeviceFeatures(phys, &feat);
    bc_ok = feat.textureCompressionBC;
    if (!bc_ok) fprintf(stderr, "[gpu] no BC texture compression: DXT textures are not drawn\n");
    max_lod_bias = pp.limits.maxSamplerLodBias;

    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam };
    CHECK(vkCreateCommandPool(dev, &pc, NULL, &pool));
    VkCommandBuffer cb[2];
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2 };
    CHECK(vkAllocateCommandBuffers(dev, &ca, cb));
    cmd = cb[0]; once_cmd = cb[1];
    VkFenceCreateInfo fc = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    CHECK(vkCreateFence(dev, &fc, NULL, &fence));

    VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, STAGING_SIZE,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    CHECK(vkCreateBuffer(dev, &bc, NULL, &staging));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(dev, staging, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
        mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    CHECK(vkAllocateMemory(dev, &ai, NULL, &staging_mem));
    CHECK(vkBindBufferMemory(dev, staging, staging_mem, 0));
    CHECK(vkMapMemory(dev, staging_mem, 0, STAGING_SIZE, 0, (void **)&staging_ptr));

    /* draws: the ring, its descriptor set, the pipeline layout, the fragment shader */
    VkBufferCreateInfo rc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, RING_SIZE,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                              VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    CHECK(vkCreateBuffer(dev, &rc, NULL, &ring));
    vkGetBufferMemoryRequirements(dev, ring, &mr);
    VkMemoryAllocateInfo rai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
        mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
    CHECK(vkAllocateMemory(dev, &rai, NULL, &ring_mem));
    CHECK(vkBindBufferMemory(dev, ring, ring_mem, 0));
    CHECK(vkMapMemory(dev, ring_mem, 0, RING_SIZE, 0, (void **)&ring_ptr));
    VkDescriptorSetLayoutBinding lb = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 1, &lb };
    CHECK(vkCreateDescriptorSetLayout(dev, &lc, NULL, &dsl));
    VkDescriptorSetLayoutBinding tb[4];
    for (uint32_t i = 0; i < 4; i++)
        tb[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL };
    VkDescriptorSetLayoutCreateInfo tlc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL,
                                            VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 4, tb };
    CHECK(vkCreateDescriptorSetLayout(dev, &tlc, NULL, &dsl_tex));
    VkDescriptorSetLayout sets[2] = { dsl, dsl_tex };
    VkPushConstantRange pr = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PushC) };
    VkPipelineLayoutCreateInfo plc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 2, sets, 1, &pr };
    CHECK(vkCreatePipelineLayout(dev, &plc, NULL, &playout));
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 };
    VkDescriptorPoolCreateInfo dpc = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &ps };
    CHECK(vkCreateDescriptorPool(dev, &dpc, NULL, &dpool));
    VkDescriptorSetAllocateInfo dai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dpool, 1, &dsl };
    CHECK(vkAllocateDescriptorSets(dev, &dai, &dset));
    VkDescriptorBufferInfo dbi = { ring, 0, RING_SIZE };
    VkWriteDescriptorSet wd = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dset, 0, 0, 1,
                                VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi, NULL };
    vkUpdateDescriptorSets(dev, 1, &wd, 0, NULL);
    glslang_initialize_process();

    /* the texture bound to unused stages: 1x1 opaque black, and its sampler */
    if (!create_image(VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, 0, &dummy_img, &dummy_mem, &dummy_view)) return 0;
    VkCommandBufferBeginInfo obi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    vkBeginCommandBuffer(once_cmd, &obi);
    to_general(once_cmd, dummy_img, 1, 1);
    VkClearColorValue black = { .float32 = { 0, 0, 0, 1 } };
    VkImageSubresourceRange one = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(once_cmd, dummy_img, VK_IMAGE_LAYOUT_GENERAL, &black, 1, &one);
    if (!submit_wait(once_cmd)) return 0;
    VkSamplerCreateInfo dsi = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    CHECK(vkCreateSampler(dev, &dsi, NULL, &dummy_sampler));

    extern char fotr_gpu_name[128], fotr_gpu_api[128];  /* the window's overlay (runtime/display.c) */
    uint32_t dv = pp.driverVersion;                     /* MoltenVK's own version: major * 10000 + minor * 100 + patch */
    snprintf(fotr_gpu_name, 128, "%s", pp.deviceName);
    snprintf(fotr_gpu_api, 128, "Vulkan %u.%u (MoltenVK %u.%u.%u) on Metal", VK_API_VERSION_MAJOR(pp.apiVersion),
             VK_API_VERSION_MINOR(pp.apiVersion), dv / 10000, dv / 100 % 100, dv % 100);
    fprintf(stderr, "[gpu] Vulkan %u.%u on %s%s\n", VK_API_VERSION_MAJOR(pp.apiVersion),
            VK_API_VERSION_MINOR(pp.apiVersion), pp.deviceName, core13 ? "" : " (VK_KHR_dynamic_rendering)");
    return 1;
}

int gvk_init(void) {
    const char *t = getenv("FOTR_NV2A_TINT");
    tint = t && *t && *t != '0';
    ok = init();
    if (!ok) fprintf(stderr, "[gpu] no renderer: the game runs, nothing is drawn\n");
    return ok;
}
