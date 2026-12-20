/*
 * Vulkan renderer behind the SDK's Nv2aBackend (RECOMP_GPU=vk).
 *
 * A port of nv2a_d3d11_backend.c, step by step, checked against it frame by
 * frame on Windows before it carries the Linux and Android builds. It compiles
 * the same HLSL (nv2a_hlsl.c) to SPIR-V with glslang's HLSL front end and
 * decodes textures with the same code (nv2a_tex.c). Written for Phorever,
 * with burnout3-sw's nv2a_vk (MIT) as the reference for Vulkan plumbing.
 *
 * Step 3 (this file so far): vertex programs and fixed-function T&L run on
 * the GPU (CAP_PROGRAM, CAP_FFP), with D3D11's shaders, where the device has
 * clip distances; otherwise batches arrive transformed. Simple batches
 * (texture stage 0 times diffuse) use the fixed shaders; the register
 * combiners use a pixel shader compiled for each combiner setup (the
 * uber-shader where that fails). D3D11's blend, depth, stencil, alpha test,
 * polygon offset, W-buffer and window clip. A texture that reads a surface
 * exactly samples its image (a swizzled target, its copy from when it was
 * bound), as D3D11 does. The window shows guest memory, as it does the CPU
 * rasteriser's frames.
 *
 * Commands are handed to the GPU at each sync without waiting, and waited
 * for when guest memory has to hold the GPU's drawing (the flip, a CPU read,
 * a texture made from a surface) or when the ring of per-draw data fills.
 * Write-back is lazy, as D3D11's: linear surfaces at the flip, swizzled
 * targets only when their memory is read.
 *
 * Everything runs on the NV2A poll thread, one call at a time, as with D3D11.
 */
#include <volk.h>
#include <glslang/Include/glslang_c_interface.h>
#include <glslang/Public/resource_limits_c.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <direct.h>
#define cache_mkdir() _mkdir("shader_cache")
#else
#include <sys/stat.h>
#define cache_mkdir() mkdir("shader_cache", 0755)
#endif

#include "nv2a_backend.h"
#include "nv2a_hlsl.h"
#include "nv2a_tex.h"
#include "d3d8_swizzle.h"
#include "guest_frame.h"

extern ptrdiff_t g_xbox_mem_offset;
#define GUEST(va) ((uint8_t *)g_xbox_mem_offset + (uint32_t)(va))

/* Descriptor bindings: the HLSL registers, textures shifted by 8 and samplers
 * by 16 (hlsl_to_spirv). b0 C, b1 F; t0-t3 Texture2D, t4-t7 TextureCube. */
#define BIND_TEX2D   8u
#define BIND_TEXCUBE 12u
#define BIND_SAMPLER 16u

#define RING_BYTES  (64u << 20)
#define POOL_SETS   8192u
#define SURFS       32
#define DSS         8
#define MAX_TEX     1024
#define TEX_HT      4096u
#define MAX_SAMP    64
#define MAX_PIPE    1024        /* power of two: a hash table */
#define MAX_GARBAGE 512

enum { P_TEX, P_COL, P_TEX_W, P_COL_W, P_FULL, P_FULL_W, P_FULL_WV, P_COUNT };
enum { VTX_SIMPLE, VTX_FULL, VTX_FFP, VTX_PROG = 0x100 };

typedef struct {
    VkImage image;
    VkDeviceMemory mem;
    VkImageView view;
    VkImageLayout layout;
    VkImageAspectFlags aspect;
    uint32_t levels, layers;
} Img;

typedef struct {
    uint32_t va, pitch, bpp, w, h, swz, swz_w, swz_h;
    Img im;
    Img snap;                   /* a swizzled target as it was when bound */
    VkBuffer stage;             /* host-visible copy for the write-back */
    VkDeviceMemory stage_mem;
    void *map;
    int dirty;                  /* the GPU holds drawing guest memory lacks */
    int stale;                  /* the CPU wrote guest memory: read it in again */
    int kept;                   /* dirty, held back from memory (lazy write-back) */
    int wb;                     /* chosen by the write-back in progress */
    uint8_t *was;               /* guest memory when kept, to see the CPU write it */
    uint32_t checked_frame;
    uint32_t frame;             /* the frame it was last read in or drawn */
    uint64_t last_use;
    /* High resolution, as D3D11's: a framebuffer-sized surface is drawn at
     * tw x th (fx, fy times its own size); lo, at its own size, takes the
     * drawing down to memory and memory up to it. */
    uint32_t tw, th;
    float fx, fy;
    int big;
    Img lo;
} Surf;

typedef struct {
    uint32_t va, w, h;
    Img im;
    int fresh;                  /* cleared to far when first drawn with */
    uint64_t last_use;
} Ds;

typedef struct {
    uint32_t off, w, h, pitch, color, palette, cube, levels;
    uint64_t hash, last_use;
    uint32_t checked_frame;
    Img im;
} Tex;

/* Everything a pipeline is made from, compared whole: memset before filling. */
typedef struct {
    uint64_t vs, fs;            /* VkShaderModule */
    const char *vs_entry, *fs_entry;
    uint32_t vtx;               /* VTX_*, or VTX_PROG + the program's input count */
    uint32_t color_fmt, depth_fmt;
    uint32_t blend, src, dst, op, srca, dsta, mask;
    uint32_t ztest, zwrite, zfunc;
    uint32_t sten, sfunc, srmask, swmask, sfail, szfail, szpass;
    uint32_t bias;
} PipeKey;

/* ---- State -------------------------------------------------------------- */

static VkInstance       s_inst;
static VkPhysicalDevice s_phys;
static VkDevice         s_dev;
static VkQueue          s_queue;
static uint32_t         s_qfam;
static VkCommandPool    s_pool;
#define CMDS 32
static VkCommandBuffer  s_cmds[CMDS];   /* submitted in turn between waits */
static VkCommandBuffer  s_cmd;          /* the one being recorded */
static uint32_t         s_ncmd;         /* submitted since the last wait */
static VkFence          s_fence;
static int              s_recording;
static int              s_state;        /* 0 not tried, 1 up, -1 failed */
static VkPhysicalDeviceMemoryProperties s_memprops;
static VkFormat         s_depth_fmt;
static VkBool32         s_depth_clamp, s_aniso_ok, s_clip_dist;

static VkBuffer       s_ring;
static VkDeviceMemory s_ring_mem;
static uint8_t       *s_ring_map;
static VkDeviceSize   s_ring_pos, s_ubo_align;

static VkDescriptorSetLayout s_dsl;
static VkPipelineLayout      s_layout;
static VkDescriptorPool      s_dpool;
static uint32_t              s_sets;

static VkShaderModule s_vs_simple, s_vs_full, s_ps[P_COUNT];
static Img            s_dummy2d, s_dummycube;
static VkSampler      s_dummy_smp;

static Surf s_surf[SURFS];
static Ds   s_ds[DSS];
static Tex  s_tex[MAX_TEX];
static uint16_t s_tex_ht[TEX_HT];       /* index + 1 into s_tex, 0 empty */
static struct { VkSamplerCreateInfo k; VkSampler s; } s_samp[MAX_SAMP];
static int s_nsamp;
static struct { PipeKey k; VkPipeline p; } s_pipe[MAX_PIPE];
static int s_npipe;
static Img s_garbage[MAX_GARBAGE];
static int s_ngarbage;

static int      s_rendering;
static Surf    *s_rcur;
static Surf    *s_bound;        /* the surface the last draw or clear went to */
static uint32_t s_xo[4096], s_yo[4096];
static Ds      *s_rds;
static uint32_t s_frame = 1;
static uint64_t s_use;
static uint32_t s_draws, s_clears, s_path[7], s_uploads;
static float    s_fx = 1.0f, s_fy = 1.0f;   /* this frame's high-resolution scale */
static VkBuffer       s_pres_buf;           /* the large frame, read back for the window */
static VkDeviceMemory s_pres_mem;
static void          *s_pres_map;
static VkDeviceSize   s_pres_bytes;

static void tex_invalidate(uint32_t va, uint32_t bytes);
static Nv2aBackend s_backend;

/* RECOMP_VK_PROFILE=1: where each frame's time goes, every 300 frames. */
enum { PF_DRAW, PF_TEX, PF_TEXUP, PF_SURFUP, PF_SNAP, PF_WAIT, PF_WB, PF_PRESENT, PF_GPU, PF_N };
static double s_pf[PF_N];
static uint32_t s_pf_binds, s_pf_barriers, s_pf_passes;
static VkPipeline s_last_pipe;      /* bound in s_cmd */
static VkQueryPool s_tsq;           /* the GPU's time on each command buffer */
static float s_ts_period;
static uint32_t s_ring_gen = 1;     /* counts the ring's emptyings */
static VkPipelineCache s_pcache;
static uint32_t s_pcache_saved;     /* s_pipes_built when last saved */
static uint32_t s_pf_submits, s_pf_on = 2;
static int pf_on(void)
{
    if (s_pf_on == 2)
        s_pf_on = getenv("RECOMP_VK_PROFILE") != NULL;
    return (int)s_pf_on;
}
static double now_ms(void)
{
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}
static uint64_t fnv64(const void *p, size_t n, uint64_t h)
{
    const uint8_t *b = (const uint8_t *)p;
    while (n--)
        h = (h ^ *b++) * 1099511628211ull;
    return h;
}

/* shader_cache/, as D3D11's (RECOMP_GPUBE_SHADER_CACHE=0 keeps nothing on
 * disk): each shader's SPIR-V, and the driver's pipeline cache. */
static int cache_on(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_SHADER_CACHE");
        on = !(e && e[0] == '0');
        if (on)
            cache_mkdir();
    }
    return on;
}

static void *file_read(const char *path, size_t *n)
{
    FILE *fp = fopen(path, "rb");
    void *d = NULL;
    long len;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    len = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (len > 0 && (d = malloc((size_t)len)) != NULL && fread(d, 1, (size_t)len, fp) != (size_t)len) {
        free(d);
        d = NULL;
    }
    fclose(fp);
    *n = d ? (size_t)len : 0;
    return d;
}

/* Written beside, then renamed over, so a file is never half there. */
static void file_write(const char *path, const void *d, size_t n)
{
    char tmp[300];
    FILE *fp;
    int ok;

    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(fp = fopen(tmp, "wb")))
        return;
    ok = fwrite(d, 1, n, fp) == n;
    ok = !fclose(fp) && ok;
    remove(path);
    if (!ok || rename(tmp, path))
        remove(tmp);
}

static uint32_t s_spv_built, s_spv_loaded, s_pipes_built;
static double s_spv_ms, s_pipe_ms;

#define PF_BEGIN double pf_t0 = pf_on() ? now_ms() : 0.0
#define PF_END(b) do { if (pf_t0 != 0.0) s_pf[b] += now_ms() - pf_t0; } while (0)

/* ---- Device ------------------------------------------------------------- */

static int vk_ok(VkResult r, const char *what)
{
    if (r == VK_SUCCESS)
        return 1;
    fprintf(stderr, "[VK] %s failed (%d)\n", what, (int)r);
    return 0;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want)
{
    uint32_t i;
    for (i = 0; i < s_memprops.memoryTypeCount; i++)
        if ((bits >> i & 1u) && (s_memprops.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

/* RECOMP_VK_VALIDATION=1: the layer's warnings and errors, each once. */
static VKAPI_ATTR VkBool32 VKAPI_CALL vk_debug(VkDebugUtilsMessageSeverityFlagBitsEXT sev,
                                               VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user)
{
    static int32_t seen[256];
    static int nseen;
    int i;

    (void)type; (void)user;
    for (i = 0; i < nseen; i++)
        if (seen[i] == d->messageIdNumber)
            return VK_FALSE;
    if (nseen < 256)
        seen[nseen++] = d->messageIdNumber;
    fprintf(stderr, "[VK] %s: %s\n", sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "error"
                                    : "warning", d->pMessage);
    return VK_FALSE;
}

static int instance_up(void)
{
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    const char *layer = "VK_LAYER_KHRONOS_validation";
    const char *ext = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    const char *val = getenv("RECOMP_VK_VALIDATION");

    if (!vk_ok(volkInitialize(), "loading the Vulkan loader (vulkan-1)"))
        return 0;
    app.pApplicationName = "Phorever";
    app.apiVersion = VK_API_VERSION_1_3;
    ci.pApplicationInfo = &app;
    if (val && val[0] == '1') {          /* needs the SDK's layer installed */
        ci.enabledLayerCount = 1;
        ci.ppEnabledLayerNames = &layer;
        ci.enabledExtensionCount = 1;
        ci.ppEnabledExtensionNames = &ext;
    }
    if (!vk_ok(vkCreateInstance(&ci, NULL, &s_inst), "vkCreateInstance"))
        return 0;
    volkLoadInstance(s_inst);
    if (ci.enabledLayerCount) {
        VkDebugUtilsMessengerCreateInfoEXT mi = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
        VkDebugUtilsMessengerEXT m;
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT
                           | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT
                       | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT
                       | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        mi.pfnUserCallback = vk_debug;
        vk_ok(vkCreateDebugUtilsMessengerEXT(s_inst, &mi, NULL, &m), "vkCreateDebugUtilsMessengerEXT");
    }
    return 1;
}

static int device_pick(void)
{
    VkPhysicalDevice devs[16];
    VkPhysicalDeviceProperties p;
    uint32_t n = 16, i, best = UINT32_MAX, best_score = 0;

    if (!vk_ok(vkEnumeratePhysicalDevices(s_inst, &n, devs), "vkEnumeratePhysicalDevices") || !n)
        return 0;
    for (i = 0; i < n; i++) {
        uint32_t score;
        vkGetPhysicalDeviceProperties(devs[i], &p);
        if (p.apiVersion < VK_API_VERSION_1_3)
            continue;
        score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
              : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best == UINT32_MAX) {
        fprintf(stderr, "[VK] no Vulkan 1.3 device\n");
        return 0;
    }
    s_phys = devs[best];
    {
        VkQueueFamilyProperties q[16];
        uint32_t nq = 16;
        vkGetPhysicalDeviceQueueFamilyProperties(s_phys, &nq, q);
        for (s_qfam = 0; s_qfam < nq; s_qfam++)
            if (q[s_qfam].queueFlags & VK_QUEUE_GRAPHICS_BIT)
                break;
        if (s_qfam == nq)
            return 0;
    }
    vkGetPhysicalDeviceProperties(s_phys, &p);
    s_ubo_align = p.limits.minUniformBufferOffsetAlignment;
    if (s_ubo_align < 16)
        s_ubo_align = 16;
    vkGetPhysicalDeviceMemoryProperties(s_phys, &s_memprops);
    {
        /* D24S8 as D3D11 has it; AMD offers only D32S8. */
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_phys, VK_FORMAT_D24_UNORM_S8_UINT, &fp);
        s_depth_fmt = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)
                    ? VK_FORMAT_D24_UNORM_S8_UINT : VK_FORMAT_D32_SFLOAT_S8_UINT;
    }
    fprintf(stderr, "[VK] device: %s (Vulkan %u.%u), depth %s\n", p.deviceName,
            VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion),
            s_depth_fmt == VK_FORMAT_D24_UNORM_S8_UINT ? "D24S8" : "D32S8");
    return 1;
}

static int device_create(void)
{
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceFeatures have, want;
    VkDeviceCreateInfo ci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };

    vkGetPhysicalDeviceFeatures(s_phys, &have);
    memset(&want, 0, sizeof want);
    /* D3D11's DepthClipEnable FALSE: depth clamped, never clipped. */
    want.depthClamp = s_depth_clamp = have.depthClamp;
    want.samplerAnisotropy = s_aniso_ok = have.samplerAnisotropy;
    /* The combiner shader indexes tx2[s] / sm[s] by its stage argument. */
    want.shaderSampledImageArrayDynamicIndexing = have.shaderSampledImageArrayDynamicIndexing;
    /* GPU-transformed batches clip at the near plane with SV_ClipDistance. */
    want.shaderClipDistance = s_clip_dist = have.shaderClipDistance;
    qi.queueFamilyIndex = s_qfam;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;
    f13.shaderDemoteToHelperInvocation = VK_TRUE;   /* glslang's HLSL discard; core in 1.3 */
    ci.pNext = &f13;
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &qi;
    ci.pEnabledFeatures = &want;
    if (!vk_ok(vkCreateDevice(s_phys, &ci, NULL, &s_dev), "vkCreateDevice"))
        return 0;
    volkLoadDevice(s_dev);
    vkGetDeviceQueue(s_dev, s_qfam, 0, &s_queue);
    if (pf_on()) {
        VkPhysicalDeviceProperties pr;
        VkQueryPoolCreateInfo qi = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        vkGetPhysicalDeviceProperties(s_phys, &pr);
        s_ts_period = pr.limits.timestampPeriod;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2 * CMDS;
        if (pr.limits.timestampComputeAndGraphics)
            vk_ok(vkCreateQueryPool(s_dev, &qi, NULL, &s_tsq), "vkCreateQueryPool");
    }
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = s_qfam;
    ai.commandBufferCount = CMDS;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    s_cmd = VK_NULL_HANDLE;
    return vk_ok(vkCreateCommandPool(s_dev, &pi, NULL, &s_pool), "vkCreateCommandPool")
        && (ai.commandPool = s_pool,
            vk_ok(vkAllocateCommandBuffers(s_dev, &ai, s_cmds), "vkAllocateCommandBuffers"))
        && (s_cmd = s_cmds[0], 1)
        && vk_ok(vkCreateFence(s_dev, &fi, NULL, &s_fence), "vkCreateFence");
}

/* ---- Shaders: the shared HLSL through glslang --------------------------- */

/* SPIR-V for one entry of an HLSL source, malloc'd; NULL on failure. The
 * defines are the ones compile_cached gives D3DCompile. */
static uint32_t *hlsl_to_spirv(const char *src, const char *entry, int frag, size_t *words)
{
    static int up;
    char pre[128], path[64] = "";
    char *full;
    double t0;
    size_t n;
    glslang_input_t in;
    glslang_shader_t *sh;
    glslang_program_t *prog;
    uint32_t *out = NULL;
    glslang_stage_t stage = frag ? GLSLANG_STAGE_FRAGMENT : GLSLANG_STAGE_VERTEX;

    if (!up)
        up = glslang_initialize_process();
    n = (size_t)snprintf(pre, sizeof pre, "#define ENTRY_%s 1\n#define CLIPDIST SV_ClipDistance0\n", entry);
    full = (char *)malloc(n + strlen(src) + 1);
    if (!full)
        return NULL;
    memcpy(full, pre, n);
    strcpy(full + n, src);
    if (cache_on()) {
        glslang_version_t ver;
        uint64_t h;
        size_t bytes;
        glslang_get_version(&ver);
        h = fnv64(full, strlen(full), 1469598103934665603ull);
        h = fnv64(entry, strlen(entry), h);
        h = fnv64(&frag, sizeof frag, h);
        h = fnv64(&ver, sizeof ver, h);
        snprintf(path, sizeof path, "shader_cache/spv_%016llx.spv", (unsigned long long)h);
        if ((out = (uint32_t *)file_read(path, &bytes)) != NULL) {
            if (bytes >= 20 && !(bytes & 3) && out[0] == 0x07230203u) {
                free(full);
                *words = bytes / 4;
                s_spv_loaded++;
                return out;
            }
            free(out);
            out = NULL;
        }
    }
    t0 = now_ms();

    memset(&in, 0, sizeof in);
    in.language = GLSLANG_SOURCE_HLSL;
    in.stage = stage;
    in.client = GLSLANG_CLIENT_VULKAN;
    in.client_version = GLSLANG_TARGET_VULKAN_1_3;
    in.target_language = GLSLANG_TARGET_SPV;
    in.target_language_version = GLSLANG_TARGET_SPV_1_6;
    in.code = full;
    in.default_version = 100;
    in.default_profile = GLSLANG_NO_PROFILE;
    in.messages = GLSLANG_MSG_SPV_RULES_BIT | GLSLANG_MSG_VULKAN_RULES_BIT;
    in.resource = glslang_default_resource();

    sh = glslang_shader_create(&in);
    glslang_shader_set_entry_point(sh, entry);
    glslang_shader_shift_binding(sh, GLSLANG_RESOURCE_TYPE_TEXTURE, BIND_TEX2D);
    glslang_shader_shift_binding(sh, GLSLANG_RESOURCE_TYPE_SAMPLER, BIND_SAMPLER);
    if (!glslang_shader_preprocess(sh, &in) || !glslang_shader_parse(sh, &in)) {
        fprintf(stderr, "[VK] shader %s: %s\n", entry, glslang_shader_get_info_log(sh));
        glslang_shader_delete(sh);
        free(full);
        return NULL;
    }
    prog = glslang_program_create();
    glslang_program_add_shader(prog, sh);
    /* map_io applies the binding shifts, as the standalone compiler does. */
    if (glslang_program_link(prog, in.messages) && glslang_program_map_io(prog)) {
        glslang_program_SPIRV_generate(prog, stage);
        *words = glslang_program_SPIRV_get_size(prog);
        out = (uint32_t *)malloc(*words * sizeof *out);
        if (out) {
            glslang_program_SPIRV_get(prog, out);
            s_spv_built++;
            s_spv_ms += now_ms() - t0;
            if (path[0])
                file_write(path, out, *words * sizeof *out);
        }
    } else {
        fprintf(stderr, "[VK] shader %s: %s\n", entry, glslang_program_get_info_log(prog));
    }
    glslang_program_delete(prog);
    glslang_shader_delete(sh);
    free(full);
    return out;
}

static VkShaderModule shader_module(const char *src, const char *entry, int frag)
{
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule m = VK_NULL_HANDLE;
    size_t words = 0;
    uint32_t *spv = hlsl_to_spirv(src, entry, frag, &words);

    if (!spv)
        return VK_NULL_HANDLE;
    ci.codeSize = words * sizeof *spv;
    ci.pCode = spv;
    vk_ok(vkCreateShaderModule(s_dev, &ci, NULL, &m), "vkCreateShaderModule");
    free(spv);
    return m;
}

/* The entry each P_* draws with, and its source. */
static const char *prog_entry(int p)
{
    static const char *e[P_COUNT] = { "ps_tex", "ps_col", "ps_tex_w", "ps_col_w", "ps", "ps_w", "ps_wv" };
    return e[p];
}

/* ---- Images ------------------------------------------------------------- */

static int img_create(Img *m, VkFormat fmt, uint32_t w, uint32_t h, uint32_t levels,
                      uint32_t layers, VkImageUsageFlags usage, VkImageAspectFlags aspect)
{
    VkImageCreateInfo ii = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements mr;

    memset(m, 0, sizeof *m);
    ii.flags = layers == 6 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = fmt;
    ii.extent.width = w;
    ii.extent.height = h;
    ii.extent.depth = 1;
    ii.mipLevels = levels;
    ii.arrayLayers = layers;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (!vk_ok(vkCreateImage(s_dev, &ii, NULL, &m->image), "vkCreateImage"))
        return 0;
    vkGetImageMemoryRequirements(s_dev, m->image, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (!vk_ok(vkAllocateMemory(s_dev, &ai, NULL, &m->mem), "vkAllocateMemory (image)")
            || !vk_ok(vkBindImageMemory(s_dev, m->image, m->mem, 0), "vkBindImageMemory"))
        return 0;
    vi.image = m->image;
    vi.viewType = layers == 6 ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = layers;
    if (!vk_ok(vkCreateImageView(s_dev, &vi, NULL, &m->view), "vkCreateImageView"))
        return 0;
    m->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    m->aspect = aspect;
    m->levels = levels;
    m->layers = layers;
    return 1;
}

/* Destroy now: nothing recorded may still use it. */
static void img_destroy(Img *m)
{
    if (m->view) vkDestroyImageView(s_dev, m->view, NULL);
    if (m->image) vkDestroyImage(s_dev, m->image, NULL);
    if (m->mem) vkFreeMemory(s_dev, m->mem, NULL);
    memset(m, 0, sizeof *m);
}

static void cmd_finish(void);

/* Destroy after the next submit has finished with it. */
static void img_retire(Img *m)
{
    if (!m->image)
        return;
    if (s_ngarbage == MAX_GARBAGE)
        cmd_finish();
    s_garbage[s_ngarbage++] = *m;
    memset(m, 0, sizeof *m);
}

/* ---- Commands ----------------------------------------------------------- */

static void cmd_begin(void)
{
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    if (s_recording)
        return;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_cmd, &bi);
    s_recording = 1;
    s_last_pipe = VK_NULL_HANDLE;
    if (s_tsq) {
        vkCmdResetQueryPool(s_cmd, s_tsq, 2u * (uint32_t)s_ncmd, 2);
        vkCmdWriteTimestamp(s_cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_tsq, 2u * (uint32_t)s_ncmd);
    }
}

static void end_rendering(void)
{
    if (!s_rendering)
        return;
    vkCmdEndRendering(s_cmd);
    s_rendering = 0;
}

/* Hand what is recorded to the GPU without waiting, so that it draws while
 * the next commands are recorded. The ring, descriptor sets and retired
 * images stay in use until cmd_finish. */
static void cmd_submit(VkFence fence)
{
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };

    if (s_recording) {
        end_rendering();
        if (s_tsq)
            vkCmdWriteTimestamp(s_cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_tsq, 2u * (uint32_t)s_ncmd + 1);
        vkEndCommandBuffer(s_cmd);
        s_recording = 0;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s_cmd;
        s_ncmd++;
    }
    if (si.commandBufferCount || fence)
        vk_ok(vkQueueSubmit(s_queue, si.commandBufferCount ? 1 : 0, &si, fence), "vkQueueSubmit");
    if (s_ncmd < CMDS)
        s_cmd = s_cmds[s_ncmd];
}

static void cmd_flush(void)
{
    if (!s_recording)
        return;
    if (s_ncmd + 1 >= CMDS)
        cmd_finish();
    else
        cmd_submit(VK_NULL_HANDLE);
}

/* Submit what is recorded and wait for everything submitted; the ring, the
 * descriptor sets and retired images are free again afterwards. */
static void cmd_finish(void)
{
    int i;

    if (s_recording || s_ncmd) {
        cmd_submit(s_fence);
        PF_BEGIN;
        vkWaitForFences(s_dev, 1, &s_fence, VK_TRUE, UINT64_MAX);
        PF_END(PF_WAIT);
        s_pf_submits++;
        if (s_tsq) {
            uint64_t ts[2 * CMDS];
            if (vkGetQueryPoolResults(s_dev, s_tsq, 0, 2u * (uint32_t)s_ncmd, sizeof ts, ts,
                                      sizeof ts[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                for (i = 0; i < s_ncmd; i++)
                    s_pf[PF_GPU] += (double)(ts[2 * i + 1] - ts[2 * i]) * s_ts_period * 1e-6;
        }
        vkResetFences(s_dev, 1, &s_fence);
        vkResetCommandPool(s_dev, s_pool, 0);
        s_ncmd = 0;
        s_cmd = s_cmds[0];
    }
    s_ring_pos = 0;
    s_ring_gen++;
    if (s_sets) {
        vkResetDescriptorPool(s_dev, s_dpool, 0);
        s_sets = 0;
    }
    for (i = 0; i < s_ngarbage; i++)
        img_destroy(&s_garbage[i]);
    s_ngarbage = 0;
}

static void to_layout(Img *m, VkImageLayout to)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    if (m->layout == to)
        return;
    s_pf_barriers++;
    /* ponytail: one full barrier per transition; narrow the stages once it
     * draws right and the profile says they matter. */
    b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = m->layout;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = m->image;
    b.subresourceRange.aspectMask = m->aspect;
    b.subresourceRange.levelCount = m->levels;
    b.subresourceRange.layerCount = m->layers;
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(s_cmd, &di);
    m->layout = to;
}

/* ---- Ring: vertices, constants and uploads until the next submit -------- */

/* Room for `bytes` (plus alignment) and `sets` descriptor sets, submitting
 * first if they do not fit. Reserve everything one draw needs at once, so the
 * submit never lands between two of its allocations. */
static int ring_reserve(VkDeviceSize bytes, uint32_t sets)
{
    bytes += 4 * s_ubo_align;
    if (bytes > RING_BYTES)
        return 0;
    if (s_ring_pos + bytes > RING_BYTES || s_sets + sets > POOL_SETS)
        cmd_finish();
    return 1;
}

static VkDeviceSize ring_put(const void *src, VkDeviceSize bytes, VkDeviceSize align)
{
    VkDeviceSize off = (s_ring_pos + align - 1) & ~(align - 1);
    if (src)
        memcpy(s_ring_map + off, src, (size_t)bytes);
    s_ring_pos = off + bytes;
    return off;
}

/* A constant block the same as the last one in its slot since the ring was
 * last emptied is not copied again: the draw reads the earlier copy. */
typedef struct { uint32_t gen; VkDeviceSize off, bytes; uint8_t data[4096]; } RingSame;
static RingSame s_same[3];

static VkDeviceSize ring_put_same(int slot, const void *src, VkDeviceSize bytes, VkDeviceSize align)
{
    RingSame *c = &s_same[slot];

    if (c->gen == s_ring_gen && c->bytes == bytes && !memcmp(c->data, src, (size_t)bytes))
        return c->off;
    c->off = ring_put(src, bytes, align);
    c->gen = s_ring_gen;
    c->bytes = bytes <= sizeof c->data ? bytes : 0;
    if (c->bytes)
        memcpy(c->data, src, (size_t)bytes);
    return c->off;
}

static int ring_up(void)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements mr;
    void *map;

    bi.size = RING_BYTES;
    bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
             | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (!vk_ok(vkCreateBuffer(s_dev, &bi, NULL, &s_ring), "vkCreateBuffer (ring)"))
        return 0;
    vkGetBufferMemoryRequirements(s_dev, s_ring, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                    | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!vk_ok(vkAllocateMemory(s_dev, &ai, NULL, &s_ring_mem), "vkAllocateMemory (ring)")
            || !vk_ok(vkBindBufferMemory(s_dev, s_ring, s_ring_mem, 0), "vkBindBufferMemory")
            || !vk_ok(vkMapMemory(s_dev, s_ring_mem, 0, VK_WHOLE_SIZE, 0, &map), "vkMapMemory"))
        return 0;
    s_ring_map = (uint8_t *)map;
    return 1;
}

static int layouts_up(void)
{
    VkDescriptorSetLayoutBinding b[6];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    VkDescriptorPoolSize ps[3];
    VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    int i;

    memset(b, 0, sizeof b);
    b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; b[0].descriptorCount = 1;
    b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; b[1].descriptorCount = 1;
    b[2].binding = BIND_TEX2D; b[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; b[2].descriptorCount = 4;
    b[3].binding = BIND_TEXCUBE; b[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; b[3].descriptorCount = 4;
    b[4].binding = BIND_SAMPLER; b[4].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; b[4].descriptorCount = 4;
    b[5].binding = 2; b[5].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; b[5].descriptorCount = 1;
    for (i = 0; i < 6; i++)
        b[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    li.bindingCount = 6;
    li.pBindings = b;
    if (!vk_ok(vkCreateDescriptorSetLayout(s_dev, &li, NULL, &s_dsl), "vkCreateDescriptorSetLayout"))
        return 0;
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &s_dsl;
    if (!vk_ok(vkCreatePipelineLayout(s_dev, &pi, NULL, &s_layout), "vkCreatePipelineLayout"))
        return 0;
    ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; ps[0].descriptorCount = 3 * POOL_SETS;
    ps[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;  ps[1].descriptorCount = 8 * POOL_SETS;
    ps[2].type = VK_DESCRIPTOR_TYPE_SAMPLER;        ps[2].descriptorCount = 4 * POOL_SETS;
    dpi.maxSets = POOL_SETS;
    dpi.poolSizeCount = 3;
    dpi.pPoolSizes = ps;
    return vk_ok(vkCreateDescriptorPool(s_dev, &dpi, NULL, &s_dpool), "vkCreateDescriptorPool");
}

/* Textures an empty stage binds: transparent black, as D3D11 samples a
 * stage with nothing bound. */
static int dummies_up(void)
{
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    VkClearColorValue zero;
    VkImageSubresourceRange r2 = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    VkImageSubresourceRange rc = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6 };
    VkImageUsageFlags u = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    if (!img_create(&s_dummy2d, VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, 1, u, VK_IMAGE_ASPECT_COLOR_BIT)
            || !img_create(&s_dummycube, VK_FORMAT_B8G8R8A8_UNORM, 1, 1, 1, 6, u,
                           VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    memset(&zero, 0, sizeof zero);
    cmd_begin();
    to_layout(&s_dummy2d, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    to_layout(&s_dummycube, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdClearColorImage(s_cmd, s_dummy2d.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &r2);
    vkCmdClearColorImage(s_cmd, s_dummycube.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &rc);
    to_layout(&s_dummy2d, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    to_layout(&s_dummycube, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    cmd_finish();
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    return vk_ok(vkCreateSampler(s_dev, &si, NULL, &s_dummy_smp), "vkCreateSampler");
}

/* ---- High resolution ---------------------------------------------------- */

/* The scale framebuffer-sized surfaces are drawn at, as D3D11's rt_scale_xy:
 * the window's request (guest_frame_set_target_size), else RECOMP_GPUBE_SIZE
 * ("w x h") or RECOMP_GPUBE_SCALE (n, widened to the display aspect). */
static void scale_xy(float *out_x, float *out_y)
{
    static float env_fx = -1.0f, env_fy = -1.0f;
    static uint32_t last_tw, last_th;
    uint32_t tw = 0, th = 0;

    if (guest_frame_get_target_size(&tw, &th)) {
        if ((tw != last_tw || th != last_th) && (tw != 640 || th != 480 || last_tw != 0))
            fprintf(stderr, "[VK] drawing at %ux%u\n", tw, th);
        last_tw = tw;
        last_th = th;
        *out_x = (float)tw / 640.0f;
        *out_y = (float)th / 480.0f;
        return;
    }
    if (env_fy < 0.0f) {
        const char *e = getenv("RECOMP_GPUBE_SCALE"), *sz = getenv("RECOMP_GPUBE_SIZE");
        unsigned sw = 0, sh = 0;
        if (sz && sscanf(sz, "%u x %u", &sw, &sh) == 2 && sw >= 320 && sh >= 240 && sw <= 7680 && sh <= 4320) {
            env_fx = (float)sw / 640.0f;
            env_fy = (float)sh / 480.0f;
        } else {
            float ws = guest_frame_get_aspect() / (4.0f / 3.0f);
            int sy = e ? atoi(e) : 1;
            if (ws < 1.0f) ws = 1.0f;
            if (sy < 1 || sy > 8) sy = 1;
            env_fy = (float)sy;
            env_fx = sy > 1 ? (float)lrintf(640.0f * (float)sy * ws) / 640.0f : 1.0f;
        }
        if (env_fx != 1.0f || env_fy != 1.0f)
            fprintf(stderr, "[VK] drawing at %.3fx the title's width and %.3fx its height\n", env_fx, env_fy);
    }
    *out_x = env_fx;
    *out_y = env_fy;
}

/* Whether a format's images can be scaled by blits (both ways, filtered). */
static int blit_ok(VkFormat fmt)
{
    VkFormatProperties fp;
    const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT
                                    | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    vkGetPhysicalDeviceFormatProperties(s_phys, fmt, &fp);
    return (fp.optimalTilingFeatures & need) == need;
}

static void blit(Img *src, uint32_t sw, uint32_t sh, Img *dst, uint32_t dw, uint32_t dh)
{
    VkImageBlit b;

    to_layout(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = (int32_t)sw; b.srcOffsets[1].y = (int32_t)sh; b.srcOffsets[1].z = 1;
    b.dstOffsets[1].x = (int32_t)dw; b.dstOffsets[1].y = (int32_t)dh; b.dstOffsets[1].z = 1;
    vkCmdBlitImage(s_cmd, src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
}

/* ---- Surfaces ----------------------------------------------------------- */

static uint32_t surf_bytes(const Surf *r)
{
    if (r->swz)
        return (r->swz_w ? r->swz_w : r->w) * (r->swz_h ? r->swz_h : r->h) * r->bpp;
    return r->pitch * r->h;
}

static int overlaps(uint32_t a, uint32_t an, uint32_t b, uint32_t bn)
{
    return a < (uint64_t)b + bn && b < (uint64_t)a + an;
}

/* RECOMP_GPUBE_LAZY_WB, as D3D11: write back at the flip, not at each sync,
 * and keep swizzled targets on the GPU until something reads their memory. */
static int lazy_wb(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_LAZY_WB");
        on = !(e && e[0] == '0');
    }
    return on;
}

/* Hold a swizzled target's drawing back from memory, remembering what memory
 * held, so that a CPU write there can be seen (D3D11's rt_keep). */
static int surf_keep(Surf *r)
{
    if (r->kept)
        return 1;
    if (!r->was)
        r->was = (uint8_t *)malloc(surf_bytes(r));
    if (!r->was)
        return 0;
    memcpy(r->was, GUEST(r->va), surf_bytes(r));
    r->kept = 1;
    return 1;
}

/* Whether the CPU wrote over a kept surface: then memory wins, as on the
 * console (D3D11's rt_check, sampled once a frame). */
static void surf_check(Surf *r)
{
    uint32_t n = surf_bytes(r), i;
    const uint8_t *now = GUEST(r->va);
    int same = 1;

    if (!r->kept || r->checked_frame == s_frame)
        return;
    r->checked_frame = s_frame;
    for (i = 0; same && i + 4 <= n; i += (n / 4096 + 1) * 4)
        same = !memcmp(now + i, r->was + i, 4);
    if (!same) {
        r->dirty = 0;
        r->kept = 0;
        r->frame = 0;
    }
}

static void surf_free(Surf *r)
{
    if (r->map) vkUnmapMemory(s_dev, r->stage_mem);
    if (r->stage) vkDestroyBuffer(s_dev, r->stage, NULL);
    if (r->stage_mem) vkFreeMemory(s_dev, r->stage_mem, NULL);
    img_destroy(&r->im);
    img_destroy(&r->snap);
    img_destroy(&r->lo);
    free(r->was);
    memset(r, 0, sizeof *r);
}

static int surf_alloc(Surf *r)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements mr;

    /* As D3D11's B8G8R8A8 / B5G6R5: the same bytes as guest memory. */
    const VkFormat fmt = r->bpp == 4 ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R5G6B5_UNORM_PACK16;
    if (!img_create(&r->im, fmt, r->tw, r->th, 1, 1,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT
                    | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    if (r->big && !img_create(&r->lo, fmt, r->w, r->h, 1, 1,
                              VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT))
        return 0;
    bi.size = (VkDeviceSize)r->w * r->h * r->bpp;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!vk_ok(vkCreateBuffer(s_dev, &bi, NULL, &r->stage), "vkCreateBuffer"))
        return 0;
    vkGetBufferMemoryRequirements(s_dev, r->stage, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                    | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                    | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX)
        ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                        | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return vk_ok(vkAllocateMemory(s_dev, &ai, NULL, &r->stage_mem), "vkAllocateMemory (staging)")
        && vk_ok(vkBindBufferMemory(s_dev, r->stage, r->stage_mem, 0), "vkBindBufferMemory")
        && vk_ok(vkMapMemory(s_dev, r->stage_mem, 0, VK_WHOLE_SIZE, 0, &r->map), "vkMapMemory");
}

/* s_xo[x] | s_yo[y]: the swizzled surface's pixel index of (x, y). */
static void swz_tables(const Surf *r)
{
    uint32_t mx, my, i;
    xbox_swizzle_masks(r->swz_w ? r->swz_w : r->w, r->swz_h ? r->swz_h : r->h, &mx, &my);
    for (i = 0; i < r->w; i++) s_xo[i] = swizzle_deposit(i, mx);
    for (i = 0; i < r->h; i++) s_yo[i] = swizzle_deposit(i, my);
}

/* Write the GPU's drawing over [va, va + bytes) back to guest memory. Unless
 * forced, a lazy write-back keeps swizzled targets on the GPU. */
static void write_back(uint32_t va, uint32_t bytes, int force)
{
    uint32_t i, x, y;
    int any = 0;

    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        VkBufferImageCopy c;
        r->wb = r->im.image && r->dirty && overlaps(r->va, surf_bytes(r), va, bytes)
             && (force || !lazy_wb() || !r->swz || !surf_keep(r));
        if (!r->wb)
            continue;
        end_rendering();
        cmd_begin();
        if (r->big)             /* down to the title's size first */
            blit(&r->im, r->tw, r->th, &r->lo, r->w, r->h);
        to_layout(r->big ? &r->lo : &r->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        memset(&c, 0, sizeof c);
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = r->w;
        c.imageExtent.height = r->h;
        c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(s_cmd, r->big ? r->lo.image : r->im.image,
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, r->stage, 1, &c);
        any = 1;
    }
    if (!any)
        return;
    cmd_finish();
    PF_BEGIN;
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        const uint8_t *src = (const uint8_t *)r->map;
        uint8_t *g = GUEST(r->va);
        uint32_t row;
        if (!r->wb)
            continue;
        r->wb = 0;
        r->dirty = 0;
        r->kept = 0;
        row = r->w * r->bpp;
        if (r->swz) {
            swz_tables(r);
            for (y = 0; y < r->h; y++) {
                const uint8_t *s = src + (size_t)y * row;
                if (r->bpp == 4)
                    for (x = 0; x < r->w; x++)
                        memcpy(g + (size_t)(s_xo[x] | s_yo[y]) * 4, s + (size_t)x * 4, 4);
                else
                    for (x = 0; x < r->w; x++)
                        memcpy(g + (size_t)(s_xo[x] | s_yo[y]) * 2, s + (size_t)x * 2, 2);
            }
        } else {
            for (y = 0; y < r->h; y++)
                memcpy(g + (size_t)y * r->pitch, src + (size_t)y * row, row);
        }
        /* A texture made from these bytes this frame was made before them. */
        tex_invalidate(r->va, surf_bytes(r));
    }
    PF_END(PF_WB);
}

/* Guest memory into the surface's image, as D3D11's rt_upload. */
static void surf_upload_body(Surf *r)
{
    uint32_t row = r->w * r->bpp, x, y;
    VkDeviceSize off;
    VkBufferImageCopy c;
    uint8_t *dst;
    const uint8_t *g = GUEST(r->va);

    if (!ring_reserve((VkDeviceSize)row * r->h, 0))
        return;
    end_rendering();
    cmd_begin();
    off = ring_put(NULL, (VkDeviceSize)row * r->h, 16);
    dst = s_ring_map + off;
    if (r->swz) {
        swz_tables(r);
        for (y = 0; y < r->h; y++) {
            uint8_t *d = dst + (size_t)y * row;
            if (r->bpp == 4)
                for (x = 0; x < r->w; x++)
                    memcpy(d + (size_t)x * 4, g + (size_t)(s_xo[x] | s_yo[y]) * 4, 4);
            else
                for (x = 0; x < r->w; x++)
                    memcpy(d + (size_t)x * 2, g + (size_t)(s_xo[x] | s_yo[y]) * 2, 2);
        }
    } else {
        for (y = 0; y < r->h; y++)
            memcpy(dst + (size_t)y * row, g + (size_t)y * r->pitch, row);
    }
    to_layout(r->big ? &r->lo : &r->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.bufferOffset = off;
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = r->w;
    c.imageExtent.height = r->h;
    c.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cmd, s_ring, r->big ? r->lo.image : r->im.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    if (r->big)                 /* and up to the drawing size */
        blit(&r->lo, r->w, r->h, &r->im, r->tw, r->th);
    s_uploads++;
}

static void surf_upload(Surf *r)
{
    PF_BEGIN;
    surf_upload_body(r);
    PF_END(PF_SURFUP);
}

static Surf *surf_get(const Nv2aSurface *s)
{
    static int blit_fmt[2] = { -1, -1 };
    uint32_t i, tw, th;
    float fx = 1.0f, fy = 1.0f;
    Surf *r, *victim = NULL;

    if (!s->width || !s->height || s->width > 4096 || s->height > 4096
            || (s->bytes_per_pixel != 2 && s->bytes_per_pixel != 4))
        return NULL;
    /* Only framebuffer-sized linear surfaces scale, as in D3D11: render-to-
     * texture targets (PSO's 1024x1024 Pioneer 2 one) stay at title size. */
    if (!s->swizzled && s->width == 640 && s->height == 480 && (s_fx != 1.0f || s_fy != 1.0f)) {
        int k = s->bytes_per_pixel == 4;
        if (blit_fmt[k] < 0)
            blit_fmt[k] = blit_ok(k ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R5G6B5_UNORM_PACK16);
        if (blit_fmt[k]) {
            fx = s_fx;
            fy = s_fy;
        }
    }
    tw = (uint32_t)lrintf((float)s->width * fx);
    th = (uint32_t)lrintf((float)s->height * fy);
    if (tw < s->width || th < s->height || tw > 16384 || th > 16384) {
        tw = s->width;
        th = s->height;
    }
    for (i = 0; i < SURFS; i++) {
        r = &s_surf[i];
        if (r->im.image && r->va == s->color_va && r->w == s->width && r->h == s->height
                && r->bpp == s->bytes_per_pixel && r->pitch == s->pitch && r->swz == s->swizzled
                && (!r->swz || (r->swz_w == s->swz_w && r->swz_h == s->swz_h))) {
            if (r->tw == tw && r->th == th)
                return r;
            victim = r;         /* the scale changed: remade at the new size */
            break;
        }
        if (!victim || !r->im.image || (victim->im.image && r->last_use < victim->last_use))
            victim = r;
    }
    r = victim;
    if (r->im.image) {
        /* Recorded work may use it, and its drawing belongs in memory. */
        write_back(r->va, surf_bytes(r), 1);
        cmd_finish();
        if (s_rcur == r)
            s_rcur = NULL;
        if (s_bound == r)
            s_bound = NULL;
    }
    surf_free(r);
    r->va = s->color_va;
    r->w = s->width;
    r->h = s->height;
    r->bpp = s->bytes_per_pixel;
    r->pitch = s->pitch;
    r->swz = s->swizzled;
    r->swz_w = s->swz_w;
    r->swz_h = s->swz_h;
    r->tw = tw;
    r->th = th;
    r->big = tw != r->w || th != r->h;
    r->fx = (float)tw / (float)r->w;
    r->fy = (float)th / (float)r->h;
    if (!surf_alloc(r)) {
        surf_free(r);
        return NULL;
    }
    return r;
}

/* A swizzled target is copied as it becomes the target, so that sampling it
 * while drawing into it reads it as it was then (D3D11's rt_snap). */
static void surf_snap_body(Surf *r)
{
    VkImageCopy c;

    if (!r->swz || r->bpp != 4)
        return;
    if (!r->snap.image && !img_create(&r->snap, VK_FORMAT_B8G8R8A8_UNORM, r->w, r->h, 1, 1,
                                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT)) {
        img_destroy(&r->snap);
        return;
    }
    end_rendering();
    cmd_begin();
    to_layout(&r->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(&r->snap, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.extent.width = r->w;
    c.extent.height = r->h;
    c.extent.depth = 1;
    vkCmdCopyImage(s_cmd, r->im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   r->snap.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    to_layout(&r->snap, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static void surf_snap(Surf *r)
{
    PF_BEGIN;
    surf_snap_body(r);
    PF_END(PF_SNAP);
}

/* The surface to draw into, holding what guest memory does. Read in on its
 * first use in a frame: between frames the CPU may write it (D3D11's bind). */
static Surf *surf_prepare(const Nv2aSurface *s)
{
    Surf *r = surf_get(s);
    uint32_t i;

    if (!r)
        return NULL;
    r->last_use = ++s_use;
    if (r->frame != s_frame)
        surf_check(r);
    if (r->stale) {
        r->dirty = 0;           /* the CPU's write wins */
        r->kept = 0;
    }
    if (r->stale || (r->frame != s_frame && !r->dirty)) {
        /* Another surface over the same bytes may hold drawing of its own. */
        for (i = 0; i < SURFS; i++) {
            Surf *o = &s_surf[i];
            if (o != r && o->dirty && overlaps(o->va, surf_bytes(o), r->va, surf_bytes(r))) {
                write_back(r->va, surf_bytes(r), 1);
                break;
            }
        }
        surf_upload(r);
        r->stale = 0;
        r->dirty = 0;
    }
    r->frame = s_frame;
    if (r != s_bound) {
        s_bound = r;
        surf_snap(r);
    }
    return r;
}

static Ds *ds_get(uint32_t va, uint32_t w, uint32_t h)
{
    Ds *d, *victim = NULL;
    uint32_t i;

    for (i = 0; i < DSS; i++) {
        d = &s_ds[i];
        if (d->im.image && d->va == va && d->w == w && d->h == h) {
            d->last_use = ++s_use;
            return d;
        }
        if (!victim || !d->im.image || (victim->im.image && d->last_use < victim->last_use))
            victim = d;
    }
    d = victim;
    if (d->im.image) {
        cmd_finish();
        if (s_rds == d)
            s_rds = NULL;
        img_destroy(&d->im);
    }
    memset(d, 0, sizeof *d);
    if (!img_create(&d->im, s_depth_fmt, w, h, 1, 1, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                    VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        img_destroy(&d->im);
        return NULL;
    }
    d->va = va;
    d->w = w;
    d->h = h;
    d->fresh = 1;               /* reads as far, like a cleared one */
    d->last_use = ++s_use;
    return d;
}

static void begin_rendering(Surf *r, Ds *d)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };

    if (s_rendering && s_rcur == r && s_rds == d)
        return;
    s_pf_passes++;
    end_rendering();
    cmd_begin();
    to_layout(&r->im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    ca.imageView = r->im.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = r->tw;
    ri.renderArea.extent.height = r->th;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (d) {
        to_layout(&d->im, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        da.imageView = d->im.view;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = d->fresh ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        da.clearValue.depthStencil.depth = 1.0f;
        d->fresh = 0;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &da;
    }
    vkCmdBeginRendering(s_cmd, &ri);
    s_rendering = 1;
    s_rcur = r;
    s_rds = d;
}

/* ---- Textures ----------------------------------------------------------- */

static uint32_t tex_ht_slot(uint32_t off, uint32_t w, uint32_t h, uint32_t color)
{
    uint32_t x = off * 2654435761u ^ (w << 16 | h) * 40503u ^ color * 2246822519u;
    return (x ^ x >> 15) & (TEX_HT - 1);
}

static void tex_ht_rebuild(void)
{
    uint32_t i, s;
    memset(s_tex_ht, 0, sizeof s_tex_ht);
    for (i = 0; i < MAX_TEX; i++) {
        if (!s_tex[i].im.image)
            continue;
        s = tex_ht_slot(s_tex[i].off, s_tex[i].w, s_tex[i].h, s_tex[i].color);
        while (s_tex_ht[s])
            s = (s + 1) & (TEX_HT - 1);
        s_tex_ht[s] = (uint16_t)(i + 1);
    }
}

static void tex_invalidate(uint32_t va, uint32_t bytes)
{
    uint32_t i;
    for (i = 0; i < MAX_TEX; i++)
        if (s_tex[i].im.image && s_tex[i].off >= va && s_tex[i].off < va + bytes)
            s_tex[i].hash = 0, s_tex[i].checked_frame = 0;
}

/* Each face, each level, decoded into the ring and copied into the image. */
static int tex_upload_body(Tex *e, const Nv2aTexture *t, uint32_t stride)
{
    VkBufferImageCopy c[6 * 13];
    VkDeviceSize total = 0;
    uint32_t f, l, n = 0, faces = e->cube ? 6u : 1u;

    for (l = 0; l < e->levels; l++)
        total += (VkDeviceSize)nv2a_tex_mip_dim(t->width, l) * nv2a_tex_mip_dim(t->height, l) * 4 + 16;
    if (!ring_reserve(total * faces, 0))
        return 0;
    end_rendering();
    cmd_begin();
    for (f = 0; f < faces; f++) {
        Nv2aTexture lv = *t;
        lv.offset = t->offset + f * stride;
        lv.cube = 0;
        for (l = 0; l < e->levels && n < 6 * 13; l++) {
            const uint32_t *px;
            lv.width = nv2a_tex_mip_dim(t->width, l);
            lv.height = nv2a_tex_mip_dim(t->height, l);
            px = nv2a_tex_decode(&lv);
            if (!px)
                return 0;
            memset(&c[n], 0, sizeof c[n]);
            c[n].bufferOffset = ring_put(px, (VkDeviceSize)lv.width * lv.height * 4, 16);
            c[n].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c[n].imageSubresource.mipLevel = l;
            c[n].imageSubresource.baseArrayLayer = f;
            c[n].imageSubresource.layerCount = 1;
            c[n].imageExtent.width = lv.width;
            c[n].imageExtent.height = lv.height;
            c[n].imageExtent.depth = 1;
            n++;
            lv.offset += nv2a_tex_level_bytes(t->color, lv.width, lv.height);
        }
    }
    to_layout(&e->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(s_cmd, s_ring, e->im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, n, c);
    to_layout(&e->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return 1;
}

static int tex_upload(Tex *e, const Nv2aTexture *t, uint32_t stride)
{
    int v;
    PF_BEGIN;
    v = tex_upload_body(e, t, stride);
    PF_END(PF_TEXUP);
    return v;
}

/* Whether texture t reads surface r exactly as it is: the same bytes, size
 * and layout, in A8R8G8B8 (D3D11's rt_reads_as). */
static int surf_reads_as(const Surf *r, const Nv2aTexture *t)
{
    if (t->cube || t->offset != r->va || t->width != r->w || t->height != r->h || r->bpp != 4)
        return 0;
    return (t->color == 0x06 && r->swz) || (t->color == 0x12 && !r->swz && t->pitch == r->pitch);
}

/* The texture as an image view, decoded from guest memory when its bytes
 * change (hashed once a frame), as D3D11's tex_get. *cube_out: a cube view. */
static VkImageView tex_get_body(const Nv2aTexture *t, int *cube_out)
{
    Tex *e = NULL, *victim = NULL;
    uint32_t i, stride = 0, cube = t->cube ? 1 : 0, levels, pitch, slot, faces;
    uint64_t h;

    *cube_out = 0;
    if (!t->width || !t->height || t->width > 4096 || t->height > 4096)
        return VK_NULL_HANDLE;
    if (!nv2a_tex_range_ok(t))
        return VK_NULL_HANDLE;
    if (cube && t->width != t->height)
        cube = 0;
    faces = cube ? 6u : 1u;
    if (cube)
        stride = nv2a_backend_cube_face_stride(t);
    /* Made from a surface: its image when it reads the same, else its
     * drawing goes to memory first (D3D11's tex_from_surface). */
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        if (!r->im.image || !overlaps(r->va, surf_bytes(r), t->offset,
                                      stride * (faces - 1) + nv2a_tex_bytes_all(t)))
            continue;
        if (surf_reads_as(r, t)) {
            if (r == s_bound && r->snap.image)
                return r->snap.view;
            if (r != s_bound && r->frame == s_frame) {
                if (r->im.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    end_rendering();
                    cmd_begin();
                    to_layout(&r->im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                return r->im.view;
            }
        }
        /* The target itself, read otherwise, reads memory as it is: D3D11
         * cannot sample what it draws into either. */
        if (r->dirty && r != s_bound) {
            write_back(r->va, surf_bytes(r), 1);
            break;
        }
    }
    pitch = nv2a_tex_pitch(t);
    levels = nv2a_tex_levels(t);
    slot = tex_ht_slot(t->offset, t->width, t->height, t->color);
    while (s_tex_ht[slot]) {
        Tex *c = &s_tex[s_tex_ht[slot] - 1u];
        if (c->im.image && c->off == t->offset && c->w == t->width && c->h == t->height
                && c->pitch == pitch && c->color == t->color && c->palette == t->palette
                && c->cube == cube && c->levels == levels) {
            e = c;
            break;
        }
        slot = (slot + 1) & (TEX_HT - 1);
    }
    if (e && e->checked_frame == s_frame) {
        e->last_use = ++s_use;
        *cube_out = (int)cube;
        return e->im.view;
    }
    {
        Nv2aTexture k = *t;
        k.cube = cube;
        h = nv2a_tex_hash(&k, stride);
    }
    if (e && e->hash == h) {
        e->checked_frame = s_frame;
        e->last_use = ++s_use;
        *cube_out = (int)cube;
        return e->im.view;
    }
    if (!e) {
        int evicted;
        for (i = 0; i < MAX_TEX; i++) {
            Tex *c = &s_tex[i];
            if (!c->im.image) {
                victim = c;
                break;
            }
            if (!victim || c->last_use < victim->last_use)
                victim = c;
        }
        e = victim;
        evicted = e->im.image != NULL;
        img_retire(&e->im);
        memset(e, 0, sizeof *e);
        if (!img_create(&e->im, VK_FORMAT_B8G8R8A8_UNORM, t->width, t->height, levels, faces,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
            img_destroy(&e->im);
            if (evicted)
                tex_ht_rebuild();
            return VK_NULL_HANDLE;
        }
        e->off = t->offset; e->w = t->width; e->h = t->height;
        e->pitch = pitch; e->color = t->color;
        e->palette = t->palette; e->cube = cube; e->levels = levels;
        if (evicted) {
            tex_ht_rebuild();
        } else {
            slot = tex_ht_slot(e->off, e->w, e->h, e->color);
            while (s_tex_ht[slot])
                slot = (slot + 1) & (TEX_HT - 1);
            s_tex_ht[slot] = (uint16_t)(e - s_tex + 1);
        }
    }
    if (!tex_upload(e, t, stride)) {
        e->hash = 0;
        return VK_NULL_HANDLE;
    }
    e->hash = h;
    e->checked_frame = s_frame;
    e->last_use = ++s_use;
    *cube_out = (int)cube;
    return e->im.view;
}

static VkImageView tex_get(const Nv2aTexture *t, int *cube_out)
{
    VkImageView v;
    PF_BEGIN;
    v = tex_get_body(t, cube_out);
    PF_END(PF_TEX);
    return v;
}

static VkSamplerAddressMode addr_mode(uint32_t nv)
{
    switch (nv) {
    case 1:  return VK_SAMPLER_ADDRESS_MODE_REPEAT;
    case 2:  return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
    case 4:  return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
    default: return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    }
}

static uint32_t aniso(void)
{
    static int n = -1;
    if (n < 0) {
        const char *e = getenv("RECOMP_GPUBE_ANISO");
        n = e ? atoi(e) : 1;
        if (n < 2 || !s_aniso_ok)
            n = 1;
        if (n > 16)
            n = 16;
    }
    return (uint32_t)n;
}

/* As D3D11's sampler(). */
static VkSampler sampler_get(const Nv2aTexture *t)
{
    VkSamplerCreateInfo d = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int i;

    if (nv2a_tex_mips_on()) {
        int min_lin = min == 2 || min == 4 || min == 6 || min == 7;
        int mag_lin = mag == 2 || mag == 4;
        int mip_lin = min == 5 || min == 6;
        d.minFilter = min_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        d.magFilter = mag_lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        d.mipmapMode = mip_lin ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        d.mipLodBias = (float)((int32_t)(t->filter << 19) >> 19) / 256.0f;
        d.maxLod = (min >= 3 && min <= 6) ? VK_LOD_CLAMP_NONE : 0.0f;
        if (aniso() > 1 && (min == 4 || min == 6) && mag_lin) {
            d.minFilter = d.magFilter = VK_FILTER_LINEAR;
            d.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
            d.anisotropyEnable = VK_TRUE;
            d.maxAnisotropy = (float)aniso();
        }
    } else {
        int lin = mag == 2 || min == 2 || min == 4 || min == 6;
        d.minFilter = d.magFilter = lin ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        d.mipmapMode = lin ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        d.maxLod = VK_LOD_CLAMP_NONE;
    }
    d.addressModeU = addr_mode(t->addr_u);
    d.addressModeV = addr_mode(t->addr_v);
    d.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    d.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
    for (i = 0; i < s_nsamp; i++)
        if (!memcmp(&s_samp[i].k, &d, sizeof d))
            return s_samp[i].s;
    if (s_nsamp == MAX_SAMP)
        return s_samp[0].s;
    s_samp[s_nsamp].k = d;
    if (!vk_ok(vkCreateSampler(s_dev, &d, NULL, &s_samp[s_nsamp].s), "vkCreateSampler"))
        return s_dummy_smp;
    return s_samp[s_nsamp++].s;
}

/* ---- Pipelines ---------------------------------------------------------- */

static VkBlendFactor blend_factor(uint32_t gl)
{
    switch (gl) {
    case 0:      return VK_BLEND_FACTOR_ZERO;
    case 1:      return VK_BLEND_FACTOR_ONE;
    case 0x300:  return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x301:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x302:  return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x303:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x304:  return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x305:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x306:  return VK_BLEND_FACTOR_DST_COLOR;
    case 0x307:  return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x308:  return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    /* D3D11 has no constant alpha and takes the constant colour for both. */
    case 0x8001: case 0x8003: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    default:     return VK_BLEND_FACTOR_ONE;
    }
}

static VkBlendFactor alpha_factor(VkBlendFactor b)
{
    switch (b) {
    case VK_BLEND_FACTOR_SRC_COLOR:           return VK_BLEND_FACTOR_SRC_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case VK_BLEND_FACTOR_DST_COLOR:           return VK_BLEND_FACTOR_DST_ALPHA;
    case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    default:                                  return b;
    }
}

static VkBlendOp blend_op(uint32_t gl)
{
    switch (gl) {
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    default:     return VK_BLEND_OP_ADD;
    }
}

static VkCompareOp cmp_op(uint32_t gl)
{
    return (gl >= 0x200 && gl <= 0x207) ? (VkCompareOp)(gl - 0x200) : VK_COMPARE_OP_ALWAYS;
}

static VkStencilOp stencil_op(uint32_t gl)
{
    switch (gl) {
    case 0:      return VK_STENCIL_OP_ZERO;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default:     return VK_STENCIL_OP_KEEP;
    }
}

static uint32_t write_mask(uint32_t m)
{
    return ((m & 0x00010000u) ? VK_COLOR_COMPONENT_R_BIT : 0)
         | ((m & 0x00000100u) ? VK_COLOR_COMPONENT_G_BIT : 0)
         | ((m & 0x00000001u) ? VK_COLOR_COMPONENT_B_BIT : 0)
         | ((m & 0x01000000u) ? VK_COLOR_COMPONENT_A_BIT : 0);
}

static float zscale(const Nv2aRenderState *rs)
{
    /* SET_CLIP_MAX holds the depth buffer's full scale: 0xFFFFFF for Z24,
     * 0xFFFF for Z16. */
    return (rs && rs->depth_max > 1.0f) ? rs->depth_max : 16777215.0f;
}

/* D3D11's raster_state: SET_POLYGON_OFFSET as a depth bias. */
static int poly_offset(const Nv2aRenderState *rs, float *bias, float *slope)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_POLY_OFFSET");
        on = !(e && e[0] == '0');
    }
    *bias = *slope = 0.0f;
    if (!on || !rs || !rs->poly_offset_fill)
        return 0;
    *bias = (float)lrintf(rs->poly_offset_units * (zscale(rs) > 70000.0f ? 1.0f : 256.0f));
    *slope = rs->poly_offset_factor;
    return *bias != 0.0f || *slope != 0.0f;
}

static void pipe_key(PipeKey *k, VkShaderModule vs, const char *vs_entry, VkShaderModule fs,
                     const char *fs_entry, uint32_t vtx, const Surf *r, const Ds *d,
                     const Nv2aRenderState *rs, int bias)
{
    memset(k, 0, sizeof *k);
    k->vs = (uint64_t)vs;
    k->fs = (uint64_t)fs;
    k->vs_entry = vs_entry;
    k->fs_entry = fs_entry;
    k->vtx = vtx;
    k->color_fmt = r->bpp == 4 ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R5G6B5_UNORM_PACK16;
    k->depth_fmt = d ? (uint32_t)s_depth_fmt : VK_FORMAT_UNDEFINED;
    k->mask = write_mask(rs->color_mask);
    if (rs->blend_enable) {
        k->blend = 1;
        k->src = blend_factor(rs->blend_src);
        k->dst = blend_factor(rs->blend_dst);
        k->op = blend_op(rs->blend_eq);
        k->srca = alpha_factor((VkBlendFactor)k->src);
        k->dsta = alpha_factor((VkBlendFactor)k->dst);
    }
    if (d) {
        k->ztest = rs->depth_test_enable ? 1 : 0;
        k->zwrite = rs->depth_write ? 1 : 0;
        k->zfunc = k->ztest ? cmp_op(rs->depth_func) : VK_COMPARE_OP_ALWAYS;
        if (rs->stencil_enable) {
            k->sten = 1;
            k->sfunc = cmp_op(rs->stencil_func);
            k->srmask = rs->stencil_func_mask & 0xFF;
            k->swmask = rs->stencil_write_mask & 0xFF;
            k->sfail = stencil_op(rs->stencil_fail);
            k->szfail = stencil_op(rs->stencil_zfail);
            k->szpass = stencil_op(rs->stencil_zpass);
        }
        k->bias = (uint32_t)bias;
    }
}

static VkPipeline pipe_create(const PipeKey *k)
{
    static const VkVertexInputAttributeDescription simple[] = {
        { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32_SFLOAT, 12 },
        { 2, 0, VK_FORMAT_B8G8R8A8_UNORM, 16 },
        { 3, 0, VK_FORMAT_R32G32_SFLOAT, 20 },
    };
    static const VkVertexInputAttributeDescription full[] = {
        { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },
        { 1, 0, VK_FORMAT_R32_SFLOAT, 12 },
        { 2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16 },
        { 3, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 32 },
        { 4, 0, VK_FORMAT_R32_SFLOAT, 48 },
        { 5, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 64 },
        { 6, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 80 },
        { 7, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 96 },
        { 8, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 112 },
    };
    static const VkDynamicState dyn[] = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
    };
    VkVertexInputAttributeDescription prog[NV2A_VSH_INPUTS];
    VkPipelineShaderStageCreateInfo st[2];
    VkVertexInputBindingDescription vb;
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo gi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkFormat cf = (VkFormat)k->color_fmt;
    VkPipeline p = VK_NULL_HANDLE;
    double t0;

    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = (VkShaderModule)k->vs;
    st[0].pName = k->vs_entry;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = (VkShaderModule)k->fs;
    st[1].pName = k->fs_entry;
    vb.binding = 0;
    vb.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    if (k->vtx == VTX_SIMPLE) {
        vb.stride = sizeof(Nv2aVertex);
        vi.vertexAttributeDescriptionCount = 4;
        vi.pVertexAttributeDescriptions = simple;
    } else if (k->vtx == VTX_FULL) {
        vb.stride = sizeof(Nv2aVertexFull);
        vi.vertexAttributeDescriptionCount = 9;
        vi.pVertexAttributeDescriptions = full;
    } else {
        /* ATTR0-7 of Nv2aFfpVertex, or the program's inputs, packed: float4s. */
        uint32_t i, n = k->vtx == VTX_FFP ? 8u : k->vtx - VTX_PROG;
        for (i = 0; i < n; i++) {
            prog[i].location = i;
            prog[i].binding = 0;
            prog[i].format = VK_FORMAT_R32G32B32A32_SFLOAT;
            prog[i].offset = 16u * i;
        }
        vb.stride = k->vtx == VTX_FFP ? (uint32_t)sizeof(Nv2aFfpVertex) : 16u * n;
        vi.vertexAttributeDescriptionCount = n;
        vi.pVertexAttributeDescriptions = prog;
        if (!n)
            vi.vertexBindingDescriptionCount = 0;
    }
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    vp.viewportCount = vp.scissorCount = 1;
    rs.depthClampEnable = s_depth_clamp;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;        /* the executor culls */
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.depthBiasEnable = k->bias ? VK_TRUE : VK_FALSE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ds.depthTestEnable = k->ztest;
    ds.depthWriteEnable = k->zwrite;
    ds.depthCompareOp = (VkCompareOp)k->zfunc;
    ds.stencilTestEnable = k->sten;
    ds.front.failOp = (VkStencilOp)k->sfail;
    ds.front.passOp = (VkStencilOp)k->szpass;
    ds.front.depthFailOp = (VkStencilOp)k->szfail;
    ds.front.compareOp = (VkCompareOp)k->sfunc;
    ds.front.compareMask = k->srmask;
    ds.front.writeMask = k->swmask;
    ds.back = ds.front;
    memset(&ba, 0, sizeof ba);
    ba.blendEnable = k->blend;
    ba.srcColorBlendFactor = k->blend ? (VkBlendFactor)k->src : VK_BLEND_FACTOR_ONE;
    ba.dstColorBlendFactor = k->blend ? (VkBlendFactor)k->dst : VK_BLEND_FACTOR_ZERO;
    ba.colorBlendOp = (VkBlendOp)k->op;
    ba.srcAlphaBlendFactor = k->blend ? (VkBlendFactor)k->srca : VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = k->blend ? (VkBlendFactor)k->dsta : VK_BLEND_FACTOR_ZERO;
    ba.alphaBlendOp = (VkBlendOp)k->op;
    ba.colorWriteMask = k->mask;
    cb.attachmentCount = 1;
    cb.pAttachments = &ba;
    dy.dynamicStateCount = sizeof dyn / sizeof dyn[0];
    dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachmentFormats = &cf;
    ri.depthAttachmentFormat = (VkFormat)k->depth_fmt;
    ri.stencilAttachmentFormat = (VkFormat)k->depth_fmt;
    gi.pNext = &ri;
    gi.stageCount = 2;
    gi.pStages = st;
    gi.pVertexInputState = &vi;
    gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp;
    gi.pRasterizationState = &rs;
    gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds;
    gi.pColorBlendState = &cb;
    gi.pDynamicState = &dy;
    gi.layout = s_layout;
    t0 = now_ms();
    vk_ok(vkCreateGraphicsPipelines(s_dev, s_pcache, 1, &gi, NULL, &p), "vkCreateGraphicsPipelines");
    s_pipes_built++;
    s_pipe_ms += now_ms() - t0;
    return p;
}

static VkPipeline pipe_get(const PipeKey *k)
{
    static int last = -1;
    uint64_t h;
    int i, slot;

    if (last >= 0 && !memcmp(&s_pipe[last].k, k, sizeof *k))
        return s_pipe[last].p;
    h = fnv64(k, sizeof *k, 1469598103934665603ull);
    slot = (int)((h ^ (h >> 32)) & (MAX_PIPE - 1));
    for (i = 0; i < MAX_PIPE; i++, slot = (slot + 1) & (MAX_PIPE - 1)) {
        if (!s_pipe[slot].p)
            break;
        if (!memcmp(&s_pipe[slot].k, k, sizeof *k))
            return s_pipe[last = slot].p;
    }
    if (s_npipe >= MAX_PIPE / 2 || !k->vs || !k->fs)
        return VK_NULL_HANDLE;
    s_pipe[slot].k = *k;
    s_pipe[slot].p = pipe_create(k);
    if (!s_pipe[slot].p)
        return VK_NULL_HANDLE;
    s_npipe++;
    return s_pipe[last = slot].p;
}

/* ---- The back end ------------------------------------------------------- */

#define PCACHE_PATH "shader_cache/vk_pipelines.bin"

/* The driver's pipeline cache from the last run, if it was this GPU's and
 * driver's (header version one: size, version, vendor, device, UUID). */
static void pcache_up(void)
{
    VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO };
    VkPhysicalDeviceProperties pr;
    uint32_t *d = NULL;
    size_t n = 0;

    if (cache_on() && (d = (uint32_t *)file_read(PCACHE_PATH, &n)) != NULL) {
        vkGetPhysicalDeviceProperties(s_phys, &pr);
        if (n >= 32 && d[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && d[2] == pr.vendorID
                && d[3] == pr.deviceID && !memcmp(d + 4, pr.pipelineCacheUUID, VK_UUID_SIZE)) {
            ci.initialDataSize = n;
            ci.pInitialData = d;
        }
    }
    if (vkCreatePipelineCache(s_dev, &ci, NULL, &s_pcache) != VK_SUCCESS && ci.initialDataSize) {
        ci.initialDataSize = 0;             /* not usable after all: start empty */
        ci.pInitialData = NULL;
        vkCreatePipelineCache(s_dev, &ci, NULL, &s_pcache);
    }
    fprintf(stderr, "[VK] pipeline cache: %s\n", ci.initialDataSize ? "from shader_cache" : "empty");
    free(d);
}

/* Kept on disk when pipelines were built since it last was. */
static void pcache_save(void)
{
    size_t n = 0;
    void *d;

    if (!s_pcache || !cache_on() || s_pipes_built == s_pcache_saved)
        return;
    s_pcache_saved = s_pipes_built;
    if (vkGetPipelineCacheData(s_dev, s_pcache, &n, NULL) != VK_SUCCESS || !n || !(d = malloc(n)))
        return;
    if (vkGetPipelineCacheData(s_dev, s_pcache, &n, d) == VK_SUCCESS)
        file_write(PCACHE_PATH, d, n);
    free(d);
}

static int up(void)
{
    int i;

    if (s_state)
        return s_state > 0;
    s_state = -1;
    if (!instance_up() || !device_pick() || !device_create() || !ring_up() || !layouts_up()
            || !dummies_up())
        return 0;
    pcache_up();
    s_vs_simple = shader_module(nv2a_hlsl_fixed, "vs", 0);
    s_vs_full = shader_module(nv2a_hlsl_full(), "vs", 0);
    for (i = 0; i < P_COUNT; i++)
        s_ps[i] = shader_module(i < P_FULL ? nv2a_hlsl_fixed : nv2a_hlsl_full(), prog_entry(i), 1);
    if (!s_clip_dist) {
        s_backend.caps = 0;     /* the CPU transforms, as before */
        fprintf(stderr, "[VK] no clip distances: vertex programs and fixed-function stay on the CPU\n");
    }
    if (!s_vs_simple || !s_vs_full || !s_ps[P_TEX] || !s_ps[P_COL] || !s_ps[P_FULL]) {
        fprintf(stderr, "[VK] the fixed shaders did not compile\n");
        return 0;
    }
    fprintf(stderr, "[VK] shaders compiled; W-buffer shaders %s\n",
            s_ps[P_TEX_W] && s_ps[P_COL_W] && s_ps[P_FULL_W] ? "too" : "MISSING");
    s_state = 1;
    return 1;
}

static int wbuf_on(const Nv2aRenderState *rs)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WBUFFER");
        on = !(e && e[0] == '0');
    }
    return on && rs && rs->z_perspective && rs->depth_max > 0.0f
        && s_ps[P_TEX_W] && s_ps[P_COL_W] && s_ps[P_FULL_W];
}

static void fill_consts(Consts *k, const Nv2aRenderState *rs, const Surf *r)
{
    memset(k, 0, sizeof *k);
    k->vp[0] = 2.0f / (float)r->w;
    k->vp[1] = -2.0f / (float)r->h;
    k->vp[2] = 1.0f / zscale(rs);
    k->tx[2] = (float)(rs->alpha_ref & 0xFF);
    k->tx[3] = rs->alpha_test_enable && rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
             ? (float)(rs->alpha_func - 0x200) : 7.0f;
    if (wbuf_on(rs)) {
        float lo_clip = rs->depth_max > rs->depth_min ? rs->depth_min : 0.0f;
        k->wd[0] = lo_clip;
        k->wd[1] = 1.0f / (rs->depth_max - lo_clip);
    }
}

/* D3D11's full_consts: combiner state for cbuffer F and each stage's view. */
static void full_consts(const Nv2aBatch *b, FullConsts *pf, VkImageView v2[4],
                        VkImageView vc[4], VkSampler smp[4])
{
    const Nv2aCombiner *rc = b->combiner;
    FullConsts f;
    uint32_t st, i, n;

    memset(&f, 0, sizeof f);
    n = rc->control & 0xFFu;
    if (n > 8u) n = 8u;
    for (i = 0; i < n; i++) {
        f.cw[i][0] = rc->color_icw[i];
        f.cw[i][1] = rc->alpha_icw[i];
        f.cw[i][2] = rc->color_ocw[i];
        f.cw[i][3] = rc->alpha_ocw[i];
        nv2a_rc_unpack(rc->factor0[i], f.fac0[i]);
        nv2a_rc_unpack(rc->factor1[i], f.fac1[i]);
    }
    f.fin[0] = rc->final0;
    f.fin[1] = rc->final1;
    f.fin[2] = rc->control;
    f.fin[3] = rc->stage_program;
    if (rc->final0 || rc->final1) {
        nv2a_rc_unpack(rc->final_c0, f.fc0);
        nv2a_rc_unpack(rc->final_c1, f.fc1);
    }
    memcpy(f.fogc, b->fog_color, sizeof f.fogc);
    f.stg[0] = b->clip_plane_mode;
    f.stg[3] = b->alpha_kill;
    for (st = 0; st < 4; st++) {
        const Nv2aTexture *t = &b->stage[st];
        VkImageView v;
        int cube;
        if (!((b->stage_valid >> st) & 1))
            continue;
        v = tex_get(t, &cube);
        if (!v) {
            s_path[4]++;
            continue;
        }
        f.stg[1] |= 1u << st;
        if (cube) {
            f.stg[2] |= 1u << st;
            vc[st] = v;
        } else {
            v2[st] = v;
        }
        f.tsc[st][0] = nv2a_tex_normalized(t) ? 1.0f : 1.0f / (float)t->width;
        f.tsc[st][1] = nv2a_tex_normalized(t) ? 1.0f : 1.0f / (float)t->height;
        smp[st] = sampler_get(t);
    }
    *pf = f;
}

/* SET_WINDOW_CLIP as the scissor (D3D11's raster_clip_rect); 0 if empty. */
static int clip_rect(const Nv2aRenderState *rs, const Surf *r, VkRect2D *sc)
{
    static int on = -1;
    long x0 = 0, y0 = 0, x1 = (long)r->tw, y1 = (long)r->th;

    if (on < 0) {
        const char *e = getenv("RECOMP_GPUBE_WINDOW_CLIP");
        on = !(e && e[0] == '0');
    }
    if (on && rs && rs->window_clip) {    /* in title pixels: scaled to the drawing's */
        long wx1 = lrintf((float)rs->window_x1 * r->fx), wy1 = lrintf((float)rs->window_y1 * r->fy);
        x0 = lrintf((float)rs->window_x0 * r->fx);
        y0 = lrintf((float)rs->window_y0 * r->fy);
        if (wx1 < x1) x1 = wx1;
        if (wy1 < y1) y1 = wy1;
    }
    if (x1 <= x0 || y1 <= y0)
        return 0;
    sc->offset.x = (int32_t)x0;
    sc->offset.y = (int32_t)y0;
    sc->extent.width = (uint32_t)(x1 - x0);
    sc->extent.height = (uint32_t)(y1 - y0);
    return 1;
}

/* ---- Combiner pixel shaders and GPU vertex work -------------------------- */

typedef struct {
    uint64_t hash;
    PshKey key;
    VkShaderModule m;
    int failed;
} PshE;

#define PSH_CACHE 512
static PshE s_psh[PSH_CACHE];
static uint32_t s_npsh;

static VkShaderModule psh_fallback(uint32_t wbuf_mode, const char **entry)
{
    int p;
    wbuf_mode &= 3u;
    p = !wbuf_mode ? P_FULL : wbuf_mode == 2u && s_ps[P_FULL_WV] ? P_FULL_WV : P_FULL_W;
    *entry = prog_entry(p);
    return s_ps[p];
}

/* The combiner stages compiled as their own pixel shader (D3D11's psh_get);
 * the uber-shader when that fails. wbuf_mode: 0 none, 1 from rw, 2 from wv. */
static VkShaderModule psh_get(const Nv2aRenderState *rs, const FullConsts *f, uint32_t wbuf_mode,
                              const char **entry)
{
    static int spec_on = -1;
    static PshKey last_key;
    static VkShaderModule last;
    static char src[65536];
    PshKey key;
    uint64_t h;
    uint32_t i, slot, s, n;

    if (spec_on < 0) {
        const char *e = getenv("RECOMP_GPUBE_SPEC_PS");
        spec_on = !(e && e[0] == '0');
    }
    if (!spec_on)
        return psh_fallback(wbuf_mode, entry);
    memset(&key, 0, sizeof key);
    n = f->fin[2] & 0xFFu;
    if (n > 8u) n = 8u;
    key.n_stages = n;
    key.flags = f->fin[2] >> 8;
    for (i = 0; i < n; i++)
        memcpy(key.cw[i], f->cw[i], sizeof key.cw[i]);
    key.final0 = f->fin[0];
    key.final1 = f->fin[1];
    key.stage_program = f->fin[3];
    key.stage_valid = f->stg[1];
    key.cube_mask = f->stg[2];
    key.alpha_kill = f->stg[3];
    for (s = 0; s < 4; s++)
        if (((key.stage_program >> (s * 5)) & 0x1Fu) == 5u)
            key.clip_plane_mode |= f->stg[0] & (0xFu << (s * 4));
    key.alpha_func = rs->alpha_test_enable && rs->alpha_func >= 0x200 && rs->alpha_func <= 0x207
                   ? (rs->alpha_func - 0x200) : 7u;
    key.wbuf_mode = wbuf_mode;
    *entry = "ps";
    if (last && !memcmp(&key, &last_key, sizeof key))
        return last;
    h = fnv64(&key, sizeof key, 1469598103934665603ull) | 1ull;
    slot = (uint32_t)(h ^ (h >> 32)) & (PSH_CACHE - 1);
    for (i = 0; i < PSH_CACHE; i++) {
        PshE *e = &s_psh[(slot + i) & (PSH_CACHE - 1)];
        if (!e->hash) {
            e->hash = h;
            e->key = key;
            e->m = nv2a_hlsl_psh(&key, src, sizeof src) ? shader_module(src, "ps", 1) : VK_NULL_HANDLE;
            e->failed = !e->m;
            s_npsh++;
        }
        if (e->hash == h && !memcmp(&e->key, &key, sizeof key)) {
            if (e->failed)
                return psh_fallback(wbuf_mode, entry);
            last_key = key;
            last = e->m;
            return e->m;
        }
    }
    return psh_fallback(wbuf_mode, entry);
}

typedef struct {
    uint64_t key;
    VkShaderModule vs;
    uint32_t inputs;            /* float4s per vertex */
    int failed;
} Prog;

#define PROG_CACHE 1024
static Prog s_prog[PROG_CACHE];

/* The vertex program as a vertex shader (D3D11's prog_get); NULL if it cannot
 * be built (logged once per program). */
static Prog *prog_get(const Nv2aProgramBatch *pb)
{
    static char src[262144];
    static unsigned shown;
    static Prog *last;
    static uint32_t last_words[NV2A_VSH_SLOTS][4], last_len, last_mask;
    uint64_t key;
    uint32_t i, slot;
    Prog *p = NULL;

    if (last && pb->length == last_len && pb->input_mask == last_mask
            && !memcmp(last_words, pb->program, pb->length * 16))
        return last;
    key = fnv64(pb->program, pb->length * 16, 1469598103934665603ull);
    key = fnv64(&pb->input_mask, sizeof pb->input_mask, key) | 1;
    slot = (uint32_t)(key ^ (key >> 32)) & (PROG_CACHE - 1);
    for (i = 0; i < PROG_CACHE; i++) {
        p = &s_prog[(slot + i) & (PROG_CACHE - 1)];
        if (!p->key || p->key == key)
            break;
    }
    if (i == PROG_CACHE)
        return NULL;
    if (!p->key) {
        p->key = key;
        for (i = 0; i < NV2A_VSH_INPUTS; i++)
            p->inputs += (pb->input_mask >> i) & 1u;
        p->vs = nv2a_hlsl_prog(pb, src, sizeof src) ? shader_module(src, "main", 0) : VK_NULL_HANDLE;
        p->failed = !p->vs;
        if (shown++ < 64 && p->failed)
            fprintf(stderr, "[VK] vertex program %016llX: %u instructions, inputs %04X, FAILED\n",
                    (unsigned long long)key, pb->length, pb->input_mask);
    }
    if (p->failed)
        return NULL;
    memcpy(last_words, pb->program, pb->length * 16);
    last_len = pb->length;
    last_mask = pb->input_mask;
    last = p;
    return p;
}

static VkShaderModule ffp_module(void)
{
    static VkShaderModule m;
    static int tried;
    static char src[262144];

    if (!tried) {
        tried = 1;
        m = nv2a_hlsl_ffp(src, sizeof src) ? shader_module(src, "main", 0) : VK_NULL_HANDLE;
        if (!m)
            fprintf(stderr, "[VK] fixed-function vertex shader FAILED\n");
    }
    return m;
}

/* cbuffer FFP from the batch, as D3D11's draw_ffp fills it. */
static void ffp_consts(const Nv2aFfpBatch *fb, FfpConsts *fc)
{
    uint32_t i, st, tg_any = 0, tm_mask = 0;

    memset(fc, 0, sizeof *fc);
    memcpy(fc->composite, fb->composite, sizeof fc->composite);
    memcpy(fc->mv, fb->model_view, sizeof fc->mv);
    memcpy(fc->inv_mv, fb->inv_mv, sizeof fc->inv_mv);
    for (st = 0; st < 4; st++) {
        if (fb->texmat_enable[st]) {
            tm_mask |= 1u << st;
            memcpy(fc->tex_mat[st * 4u], fb->texmat[st], 64);
        }
        for (i = 0; i < 3; i++) {
            uint32_t md = fb->texgen_mode[st][i];
            fc->tg_mode[st][i] = md;
            if (md == 0x2400u)
                memcpy(fc->tg_plane[st * 3u + i], fb->texgen_plane[st][i], 16);
            if (md == 0x2400u || md == 0x8511u || md == 0x8512u || (md == 0x2402u && i < 2u))
                tg_any |= 1u << (st * 3u + i);
        }
    }
    fc->tg_mode[0][3] = fb->fog_gen_mode;
    memcpy(fc->vp_off, fb->vp_off, sizeof fc->vp_off);
    fc->pa[0] = fb->aa_sx;
    fc->pa[1] = fb->aa_sy;
    fc->pa[2] = fb->near_z;
    fc->pa[3] = fb->clip_near_z ? 1.0f : 0.0f;
    fc->pf[0] = fb->fog_enable ? 1.0f : 0.0f;
    fc->pf[1] = (float)fb->fog_mode;
    fc->pf[2] = fb->fog_param[0];
    fc->pf[3] = fb->fog_param[1];
    memcpy(fc->fog_plane, fb->fog_plane, sizeof fc->fog_plane);
    memcpy(fc->scene_amb, fb->scene_ambient, sizeof fc->scene_amb);
    memcpy(fc->mat_emiss, fb->mat_emission, sizeof fc->mat_emiss);
    fc->flags[0] = (fb->lighting_enable ? 1u : 0u)
                 | ((fb->attr_flags & NV2A_FFP_ATTR_NORMAL) ? 2u : 0u)
                 | ((fb->attr_flags & NV2A_FFP_ATTR_COLOR) ? 4u : 0u)
                 | ((fb->attr_flags & NV2A_FFP_ATTR_SPECULAR) ? 8u : 0u)
                 | (fb->normalize_enable ? 16u : 0u)
                 | (fb->flip_normals ? 32u : 0u)
                 | (tm_mask << 8);
    fc->flags[1] = fb->light_mask;
    fc->flags[2] = fb->colmat;
    fc->flags[3] = tg_any;
    for (i = 0; i < 8; i++) {
        if (!fb->lights[i].kind)
            continue;
        memcpy(fc->light_amb[i], fb->lights[i].ambient, 16);
        memcpy(fc->light_dif[i], fb->lights[i].diffuse, 16);
        memcpy(fc->light_pos[i], fb->lights[i].dir_or_pos, 16);
        memcpy(fc->light_att[i], fb->lights[i].atten, 16);
    }
}

static void prog_consts(const Nv2aProgramBatch *pb, ProgConsts *pc)
{
    memcpy(pc->c, pb->constants, sizeof pc->c);
    pc->pa[0] = pb->aa_sx;
    pc->pa[1] = pb->aa_sy;
    pc->pa[2] = pb->near_z;
    pc->pa[3] = pb->clip_near_z ? 1.0f : 0.0f;
    pc->pf[0] = pb->fog_enable ? 1.0f : 0.0f;
    pc->pf[1] = (float)pb->fog_mode;
    pc->pf[2] = pb->fog_param[0];
    pc->pf[3] = pb->fog_param[1];
    memcpy(pc->cf, pb->carry_fog, sizeof pc->cf);
}

/* One draw's data: vertices (count of them, or indices into them), the
 * vertex stage's cbuffer b2, if any. */
typedef struct {
    const void *verts;
    VkDeviceSize vbytes;
    const uint32_t *indices;
    uint32_t count;
    const void *vsc;
    VkDeviceSize vsc_bytes;
} DrawData;

static void vk_draw_body(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    VkImageView v2[4], vc[4];
    VkSampler smp[4];
    VkDescriptorBufferInfo bi[3];
    VkDescriptorImageInfo i2[4], ic[4], is[4];
    VkWriteDescriptorSet w[6];
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorSet set;
    VkViewport vp;
    VkRect2D sc;
    Consts k;
    FullConsts f;
    union { ProgConsts p; FfpConsts f; } vc_u;
    DrawData dd;
    PipeKey pk;
    VkPipeline pipe;
    VkShaderModule vs, fs;
    const char *vs_entry = "main", *fs_entry = "ps";
    uint32_t vtx;
    Surf *r;
    Ds *d = NULL;
    VkDeviceSize voff = 0, ioff = 0, coff, foff = 0, poff = 0;
    float bias, slope, bc[4];
    int wb, has_bias, nw = 0, st, combiner;

    s_draws++;
    if (!rs || !up())
        return;
    memset(&dd, 0, sizeof dd);
    if (b->program) {
        if (!b->program->index_count)
            return;
    } else if (b->ffp) {
        if (!b->ffp->index_count)
            return;
    } else if (!b->count) {
        return;
    }
    if (!(r = surf_prepare(s)))
        return;
    if (rs->zeta_va)
        d = ds_get(rs->zeta_va, r->tw, r->th);
    for (st = 0; st < 4; st++) {
        v2[st] = s_dummy2d.view;
        vc[st] = s_dummycube.view;
        smp[st] = s_dummy_smp;
    }
    wb = wbuf_on(rs);
    fill_consts(&k, rs, r);
    combiner = b->program || b->ffp || b->full;
    if (b->program) {
        const Nv2aProgramBatch *pb = b->program;
        Prog *p = prog_get(pb);
        if (!p)
            return;
        vs = p->vs;
        vtx = VTX_PROG + p->inputs;
        dd.verts = pb->inputs;
        dd.vbytes = (VkDeviceSize)pb->vertex_count * 16u * p->inputs;
        dd.indices = pb->indices;
        dd.count = pb->index_count;
        prog_consts(pb, &vc_u.p);
        dd.vsc = &vc_u.p;
        dd.vsc_bytes = sizeof vc_u.p;
        s_path[5]++;
    } else if (b->ffp) {
        const Nv2aFfpBatch *fb = b->ffp;
        if (!(vs = ffp_module()))
            return;
        vtx = VTX_FFP;
        dd.verts = fb->vertices;
        dd.vbytes = (VkDeviceSize)fb->vertex_count * sizeof(Nv2aFfpVertex);
        dd.indices = fb->indices;
        dd.count = fb->index_count;
        ffp_consts(fb, &vc_u.f);
        dd.vsc = &vc_u.f;
        dd.vsc_bytes = sizeof vc_u.f;
        s_path[6]++;
    } else if (b->full) {
        vs = s_vs_full;
        vs_entry = "vs";
        vtx = VTX_FULL;
        dd.verts = b->full;
        dd.vbytes = (VkDeviceSize)b->count * sizeof(Nv2aVertexFull);
        dd.count = b->count;
        s_path[2]++;
    } else {
        VkImageView tv = VK_NULL_HANDLE;
        int cube = 0, p;
        if (b->texture && (tv = tex_get(b->texture, &cube)) != VK_NULL_HANDLE && !cube) {
            v2[0] = tv;
            smp[0] = sampler_get(b->texture);
            k.tx[0] = 1.0f / (float)b->texture->width;
            k.tx[1] = 1.0f / (float)b->texture->height;
            p = wb ? P_TEX_W : P_TEX;
            s_path[0]++;
        } else {
            if (b->texture)
                s_path[3]++;
            p = wb ? P_COL_W : P_COL;
            s_path[1]++;
        }
        vs = s_vs_simple;
        vs_entry = "vs";
        fs = s_ps[p];
        fs_entry = prog_entry(p);
        vtx = VTX_SIMPLE;
        dd.verts = b->vertices;
        dd.vbytes = (VkDeviceSize)b->count * sizeof(Nv2aVertex);
        dd.count = b->count;
    }
    if (combiner) {
        full_consts(b, &f, v2, vc, smp);
        /* GPU-transformed batches take w from their own output (wv). */
        fs = psh_get(rs, &f, wb ? (b->full ? 1u : 2u) : 0u, &fs_entry);
    }
    if (!clip_rect(rs, r, &sc))
        return;
    has_bias = d && poly_offset(rs, &bias, &slope);
    /* A large surface's pixel spans less depth change: the larger factor, as D3D11. */
    slope *= r->fx > r->fy ? r->fx : r->fy;
    pipe_key(&pk, vs, vs_entry, fs, fs_entry, vtx, r, d, rs, has_bias);
    if (!(pipe = pipe_get(&pk)))
        return;
    if (!ring_reserve(dd.vbytes + (dd.indices ? dd.count * 4u : 0u) + sizeof k + sizeof f
                      + dd.vsc_bytes + 16, 1))
        return;
    begin_rendering(r, d);

    if (dd.vbytes)
        voff = ring_put(dd.verts, dd.vbytes, 16);
    if (dd.indices)
        ioff = ring_put(dd.indices, (VkDeviceSize)dd.count * 4u, 16);
    coff = ring_put_same(0, &k, sizeof k, s_ubo_align);
    if (combiner)
        foff = ring_put_same(1, &f, sizeof f, s_ubo_align);
    if (dd.vsc)
        poff = ring_put_same(2, dd.vsc, dd.vsc_bytes, s_ubo_align);
    ai.descriptorPool = s_dpool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_dsl;
    if (!vk_ok(vkAllocateDescriptorSets(s_dev, &ai, &set), "vkAllocateDescriptorSets"))
        return;
    s_sets++;
    memset(w, 0, sizeof w);
    for (st = 0; st < 6; st++) {
        w[st].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[st].dstSet = set;
    }
    bi[0].buffer = s_ring; bi[0].offset = coff; bi[0].range = sizeof k;
    w[nw].dstBinding = 0; w[nw].descriptorCount = 1;
    w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w[nw].pBufferInfo = &bi[0]; nw++;
    if (combiner) {
        bi[1].buffer = s_ring; bi[1].offset = foff; bi[1].range = sizeof f;
        w[nw].dstBinding = 1; w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w[nw].pBufferInfo = &bi[1]; nw++;
    }
    if (dd.vsc) {
        bi[2].buffer = s_ring; bi[2].offset = poff; bi[2].range = dd.vsc_bytes;
        w[nw].dstBinding = 2; w[nw].descriptorCount = 1;
        w[nw].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; w[nw].pBufferInfo = &bi[2]; nw++;
    }
    for (st = 0; st < 4; st++) {
        i2[st].sampler = ic[st].sampler = VK_NULL_HANDLE;
        i2[st].imageView = v2[st];
        ic[st].imageView = vc[st];
        i2[st].imageLayout = ic[st].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        is[st].sampler = smp[st];
        is[st].imageView = VK_NULL_HANDLE;
        is[st].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    w[nw].dstBinding = BIND_TEX2D; w[nw].descriptorCount = 4;
    w[nw].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w[nw].pImageInfo = i2; nw++;
    w[nw].dstBinding = BIND_TEXCUBE; w[nw].descriptorCount = 4;
    w[nw].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w[nw].pImageInfo = ic; nw++;
    w[nw].dstBinding = BIND_SAMPLER; w[nw].descriptorCount = 4;
    w[nw].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; w[nw].pImageInfo = is; nw++;
    vkUpdateDescriptorSets(s_dev, (uint32_t)nw, w, 0, NULL);

    if (pipe != s_last_pipe) {
        vkCmdBindPipeline(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        s_last_pipe = pipe;
        s_pf_binds++;
    }
    vkCmdBindDescriptorSets(s_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_layout, 0, 1, &set, 0, NULL);
    if (dd.vbytes)
        vkCmdBindVertexBuffers(s_cmd, 0, 1, &s_ring, &voff);
    if (dd.indices)
        vkCmdBindIndexBuffer(s_cmd, s_ring, ioff, VK_INDEX_TYPE_UINT32);
    /* D3D's y-down clip space: a viewport of negative height. */
    vp.x = 0.0f;
    vp.y = (float)r->th;
    vp.width = (float)r->tw;
    vp.height = -(float)r->th;
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(s_cmd, 0, 1, &vp);
    vkCmdSetScissor(s_cmd, 0, 1, &sc);
    bc[0] = ((rs->blend_color >> 16) & 0xFF) / 255.0f;
    bc[1] = ((rs->blend_color >> 8) & 0xFF) / 255.0f;
    bc[2] = (rs->blend_color & 0xFF) / 255.0f;
    bc[3] = ((rs->blend_color >> 24) & 0xFF) / 255.0f;
    vkCmdSetBlendConstants(s_cmd, bc);
    vkCmdSetStencilReference(s_cmd, VK_STENCIL_FACE_FRONT_AND_BACK, rs->stencil_ref & 0xFF);
    vkCmdSetDepthBias(s_cmd, has_bias ? bias : 0.0f, 0.0f, has_bias ? slope : 0.0f);
    if (dd.indices)
        vkCmdDrawIndexed(s_cmd, dd.count, 1, 0, 0, 0);
    else
        vkCmdDraw(s_cmd, dd.count, 1, 0, 0);
    r->dirty = 1;
}

static void vk_draw(const Nv2aSurface *s, const Nv2aBatch *b)
{
    PF_BEGIN;
    vk_draw_body(s, b);
    PF_END(PF_DRAW);
}

static void vk_clear(const Nv2aSurface *s, const Nv2aRenderState *rs,
                     uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    VkClearAttachment ca[2];
    VkClearRect cr;
    uint32_t n = 0;
    Surf *r;
    Ds *d = NULL;

    s_clears++;
    if (!up() || !(r = surf_prepare(s)))
        return;
    if (rs && rs->zeta_va)
        d = ds_get(rs->zeta_va, r->tw, r->th);
    if (!(flags & 0xF0u) && !((flags & 3u) && d))
        return;
    begin_rendering(r, d);
    memset(ca, 0, sizeof ca);
    if (flags & 0xF0u) {
        /* As D3D11's ClearRenderTargetView: the whole surface, all channels. */
        ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca[n].clearValue.color.float32[0] = ((argb >> 16) & 0xFF) / 255.0f;
        ca[n].clearValue.color.float32[1] = ((argb >> 8) & 0xFF) / 255.0f;
        ca[n].clearValue.color.float32[2] = (argb & 0xFF) / 255.0f;
        ca[n].clearValue.color.float32[3] = ((argb >> 24) & 0xFF) / 255.0f;
        n++;
        r->dirty = 1;
    }
    if ((flags & 3u) && d) {
        ca[n].aspectMask = ((flags & 1u) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                         | ((flags & 2u) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (zscale(rs) > 70000.0f) {
            ca[n].clearValue.depthStencil.depth = (float)(zstencil >> 8) / 16777215.0f;
            ca[n].clearValue.depthStencil.stencil = zstencil & 0xFF;
        } else {
            ca[n].clearValue.depthStencil.depth = (float)(zstencil & 0xFFFF) / 65535.0f;
        }
        n++;
    }
    memset(&cr, 0, sizeof cr);
    cr.rect.extent.width = r->tw;
    cr.rect.extent.height = r->th;
    cr.layerCount = 1;
    vkCmdClearAttachments(s_cmd, n, ca, 1, &cr);
}

/* present_sync: the frame has to be in guest memory before the window copies it. */
static void vk_present_sync(void)
{
    static uint32_t frames;
    PF_BEGIN;
    if (s_state <= 0)
        return;
    write_back(0, 0xFFFFFFFFu, 0);
    cmd_finish();
    s_frame++;
    s_bound = NULL;
    scale_xy(&s_fx, &s_fy);     /* the next frame's surfaces take a new scale */
    PF_END(PF_PRESENT);
    if (pf_on() && frames % 300 == 299) {
        fprintf(stderr, "[VK-PROF] %u combiner shaders, %u pipelines\n", s_npsh, s_npipe);
        static double last;
        double now = now_ms(), n = 300.0;
        fprintf(stderr, "[VK-PROF] per frame (ms): frame %.2f | draw %.2f (tex %.2f, uploads %.2f) | surface reads %.2f,"
                        " snapshots %.2f | flip %.2f (GPU wait %.2f, write-back copy %.2f) | %.1f submits"
                        " | GPU busy %.2f | %.0f pipeline binds, %.0f barriers, %.0f passes\n",
                last ? (now - last) / n : 0.0, s_pf[PF_DRAW] / n, s_pf[PF_TEX] / n, s_pf[PF_TEXUP] / n,
                s_pf[PF_SURFUP] / n, s_pf[PF_SNAP] / n, s_pf[PF_PRESENT] / n, s_pf[PF_WAIT] / n, s_pf[PF_WB] / n,
                s_pf_submits / n, s_pf[PF_GPU] / n, s_pf_binds / n, s_pf_barriers / n, s_pf_passes / n);
        last = now;
        memset(s_pf, 0, sizeof s_pf);
        s_pf_submits = 0;
        s_pf_binds = s_pf_barriers = s_pf_passes = 0;
    }
    if (++frames % 300 == 0) {
        static uint32_t shown_spv, shown_pipes;
        pcache_save();
        if (s_spv_built + s_spv_loaded != shown_spv || s_pipes_built != shown_pipes) {
            shown_spv = s_spv_built + s_spv_loaded;
            shown_pipes = s_pipes_built;
            fprintf(stderr, "[VK] shaders: %u compiled (%.0f ms), %u from shader_cache; %u pipelines built (%.0f ms)\n",
                    s_spv_built, s_spv_ms, s_spv_loaded, s_pipes_built, s_pipe_ms);
        }
        fprintf(stderr, "[VK] %u frames; last 300: %u clears, %u draws (textured %u, untextured %u,"
                        " combiner %u, vertex program %u, fixed-function %u; texture failed %u, stage failed %u), %u surface reads,"
                        " %d pipelines\n",
                frames, s_clears, s_draws, s_path[0], s_path[1], s_path[2], s_path[5], s_path[6], s_path[3], s_path[4],
                s_uploads, s_npipe);
        s_clears = s_draws = s_uploads = 0;
        memset(s_path, 0, sizeof s_path);
    }
}

static void vk_flip(void)
{
}

/* Before a semaphore release. As D3D11 with lazy write-back, nothing goes to
 * memory here: PSO reads none of it before the flip (or a cpu_access). */
static void vk_sync(void)
{
    if (s_state <= 0)
        return;
    if (!lazy_wb())
        write_back(0, 0xFFFFFFFFu, 1);
    else
        cmd_flush();        /* a natural point to let the GPU start */
}

static void vk_cpu_access(uint32_t va, uint32_t bytes, int written)
{
    uint32_t i;

    if (s_state <= 0)
        return;
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        if (!r->im.image || !overlaps(r->va, surf_bytes(r), va, bytes))
            continue;
        if (!written && r->dirty) {
            write_back(va, bytes, 1);
            break;
        }
        if (written) {
            /* ponytail: drawing not yet written back is lost under the CPU's
             * write; D3D11 does the same. */
            r->stale = 1;
            r->kept = 0;
            if (s_rcur == r)
                end_rendering();
            if (s_bound == r)
                s_bound = NULL;
        }
    }
    if (written)
        tex_invalidate(va, bytes);
}

/* The window's frame at the drawing size, as D3D11's be_present_frame: the
 * flip's surface read back whole (called after present_sync, on the same
 * thread), or 0 to have guest_frame.c take guest memory's. */
static int vk_present_frame(uint32_t fb_va, uint32_t pitch, uint32_t **buf, uint32_t *cap,
                            uint32_t *out_w, uint32_t *out_h)
{
    Surf *r = NULL;
    VkBufferImageCopy c;
    VkDeviceSize bytes;
    uint32_t i, need, n;

    if (s_state <= 0)
        return 0;
    for (i = 0; i < SURFS; i++) {
        Surf *o = &s_surf[i];
        if (o->im.image && o->big && !o->swz && o->va == fb_va && o->pitch == pitch
                && o->frame + 1 == s_frame && !o->stale) {
            r = o;
            break;
        }
    }
    if (!r)
        return 0;
    bytes = (VkDeviceSize)r->tw * r->th * r->bpp;
    if (bytes > s_pres_bytes) {
        VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        VkMemoryRequirements mr;
        cmd_finish();
        if (s_pres_map) vkUnmapMemory(s_dev, s_pres_mem);
        if (s_pres_buf) vkDestroyBuffer(s_dev, s_pres_buf, NULL);
        if (s_pres_mem) vkFreeMemory(s_dev, s_pres_mem, NULL);
        s_pres_buf = VK_NULL_HANDLE; s_pres_mem = VK_NULL_HANDLE; s_pres_map = NULL; s_pres_bytes = 0;
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if (!vk_ok(vkCreateBuffer(s_dev, &bi, NULL, &s_pres_buf), "vkCreateBuffer (frame)"))
            return 0;
        vkGetBufferMemoryRequirements(s_dev, s_pres_buf, &mr);
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                        | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                                        | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        if (ai.memoryTypeIndex == UINT32_MAX)
            ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                            | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (!vk_ok(vkAllocateMemory(s_dev, &ai, NULL, &s_pres_mem), "vkAllocateMemory (frame)")
                || !vk_ok(vkBindBufferMemory(s_dev, s_pres_buf, s_pres_mem, 0), "vkBindBufferMemory")
                || !vk_ok(vkMapMemory(s_dev, s_pres_mem, 0, VK_WHOLE_SIZE, 0, &s_pres_map), "vkMapMemory"))
            return 0;
        s_pres_bytes = bytes;
    }
    need = r->tw * r->th;
    if (!*buf || *cap < need) {
        uint32_t *p = (uint32_t *)realloc(*buf, (size_t)need * sizeof(uint32_t));
        if (!p)
            return 0;
        *buf = p;
        *cap = need;
    }
    end_rendering();
    cmd_begin();
    to_layout(&r->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = r->tw;
    c.imageExtent.height = r->th;
    c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(s_cmd, r->im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_pres_buf, 1, &c);
    cmd_finish();
    if (r->bpp == 4) {
        memcpy(*buf, s_pres_map, (size_t)need * 4);     /* B8G8R8A8: 0xAARRGGBB */
    } else {
        const uint16_t *p = (const uint16_t *)s_pres_map;
        for (n = 0; n < need; n++) {
            uint16_t v = p[n];
            (*buf)[n] = (((uint32_t)((v >> 11) & 0x1F) * 255u / 31u) << 16)
                      | (((uint32_t)((v >> 5) & 0x3F) * 255u / 63u) << 8)
                      | ((uint32_t)(v & 0x1F) * 255u / 31u);
        }
    }
    *out_w = r->tw;
    *out_h = r->th;
    return 1;
}

static Nv2aBackend s_backend = {
    vk_clear, vk_draw, vk_flip, vk_sync, NV2A_BACKEND_CAP_PROGRAM | NV2A_BACKEND_CAP_FFP,
    vk_cpu_access
};

void pso_vk_backend_register(void)
{
    nv2a_backend_register_with_present_sync(&s_backend, vk_present_sync);
    guest_frame_set_provider(vk_present_frame);
    scale_xy(&s_fx, &s_fy);
    fprintf(stderr, "[VK] Vulkan back end registered (step 3: vertex work on the GPU)\n");
}
