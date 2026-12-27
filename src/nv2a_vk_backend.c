/*
 * Vulkan renderer behind the SDK's Nv2aBackend (RECOMP_GPU=vk).
 *
 * A port of nv2a_d3d11_backend.c, step by step, checked against it frame by
 * frame on Windows before it carries the Linux and Android builds. It compiles
 * the same HLSL (nv2a_hlsl.c) to SPIR-V with glslang's HLSL front end and
 * decodes textures with the same code (nv2a_tex.c). Written for PhoreverX,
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

/* Every entry point holds it: the game's thread draws, the window's draws
 * in-between frames (vk_render_interp) on the same queue and buffers. */
#ifdef _WIN32
#include <windows.h>
static SRWLOCK s_vk_lock = SRWLOCK_INIT;
static void vk_lock(void)   { AcquireSRWLockExclusive(&s_vk_lock); }
static void vk_unlock(void) { ReleaseSRWLockExclusive(&s_vk_lock); }
#else
#include <pthread.h>
static pthread_mutex_t s_vk_lock = PTHREAD_MUTEX_INITIALIZER;
static void vk_lock(void)   { pthread_mutex_lock(&s_vk_lock); }
static void vk_unlock(void) { pthread_mutex_unlock(&s_vk_lock); }
#endif
static double now_ms(void);
static double s_diag_wait_ms, s_diag_wait_max;  /* the game's waits for the window's replay */
static int    s_diag_waits_on = -1;

/* The game thread's entry points: as vk_lock, counting the waits for the
 * diagnostic line (RECOMP_INTERP_DIAG). */
static void vk_lock_game(void)
{
    double t0, w;
    if (s_diag_waits_on < 0) {
        const char *e = getenv("RECOMP_INTERP_DIAG");
        s_diag_waits_on = e && e[0] != '0';
    }
    if (!s_diag_waits_on) {
        vk_lock();
        return;
    }
    t0 = now_ms();
    vk_lock();
    w = now_ms() - t0;
    if (w > 0.05) {
        s_diag_wait_ms += w;
        if (w > s_diag_wait_max) s_diag_wait_max = w;
    }
}

#include "nv2a_backend.h"
#include "nv2a_hlsl.h"
#include "nv2a_tex.h"
#include "hud_font.h"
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
    int need_load;              /* the image lacks guest memory: read in at first real use */
    int clear_only;             /* dirty with nothing but a colour clear since read in */
    uint32_t clear_argb;        /* that clear's colour */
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
    uint32_t gen;               /* counts changes to what it holds (rec_stable_view) */
    int copy;                   /* an image blit's destination (vk_copy) */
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
    uint32_t font;              /* hud_font_scale: drawn anew at this many times its size, or 0 */
    Img im;
} Tex;

/* What a draw is issued with besides its vertices, indices and vertex-stage
 * constants (issue): what vk_draw_body worked out, and what a recorded draw
 * keeps to be drawn again between frames (interpolation). */
typedef struct {
    VkPipeline pipe;
    int combiner, has_bias;
    Consts k;
    FullConsts f;
    VkImageView v2[4], vc[4];
    VkSampler smp[4];
    VkRect2D sc;
    float bias, slope, bc[4];
    uint32_t sref;
    VkDeviceSize vsc_bytes;     /* the vertex stage's cbuffer b2, 0: none */
} VkDrawState;

/* What issue_draw left set in a command buffer, so it sends only what changed,
 * and the descriptor sets its pool has made: a draw with the same textures and
 * samplers reuses one, the constants' places being dynamic offsets. pipe NULL:
 * nothing is set yet. All zero when the pool is reset. */
#define BIND_SETS 64u
typedef struct {
    VkImageView v2[4], vc[4];
    VkSampler smp[4];
    VkDeviceSize vsc_bytes;
} SetKey;
typedef struct {
    VkPipeline pipe;
    VkDescriptorSet set;
    uint32_t off[3], tw, th, sref;
    VkRect2D sc;
    float bc[4], bias, slope;
    int indexed;
    struct { SetKey k; VkDescriptorSet set; } sets[BIND_SETS];
} DrawBind;
static DrawBind s_bind;             /* s_cmd's */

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
static VkQueue          s_iqueue;       /* the window's in-between frames (vk_render_interp) */
static uint32_t         s_nqueues = 1;
static VkFence          s_ifence;       /* an in-between frame is done */
static int              s_ifence_busy;  /* ... submitted and not yet waited for (under s_vk_lock) */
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

/* A host-visible buffer (host_buf). */
typedef struct { VkBuffer buf; VkDeviceMemory mem; void *map; VkDeviceSize bytes; } HostBuf;

static void tex_invalidate(uint32_t va, uint32_t bytes);
static Nv2aBackend s_backend;
static void late_retire(Img *m);

/* RECOMP_VK_PROFILE=1: where each frame's time goes, every 300 frames. */
enum { PF_DRAW, PF_TEX, PF_TEXUP, PF_SURFUP, PF_SNAP, PF_WAIT, PF_WB, PF_PRESENT, PF_GPU, PF_N };
static double s_pf[PF_N];
static uint32_t s_pf_binds, s_pf_barriers, s_pf_passes;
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

/* Memory the CPU reads GPU results from: cached, or each read goes to RAM. Phone
 * GPUs (Mali) have it only without COHERENT, so host_read_begin comes before the reads. */
static uint32_t mem_type_read(uint32_t bits)
{
    const VkMemoryPropertyFlags vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    uint32_t t = mem_type(bits, vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (t == UINT32_MAX)
        t = mem_type(bits, vis | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (t == UINT32_MAX)
        t = mem_type(bits, vis | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    return t;
}

/* After the GPU's copies into read-back buffers, on cmd: make them visible to the CPU. */
static void host_read_barrier(VkCommandBuffer cmd)
{
    VkMemoryBarrier b = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

/* Before the CPU reads mapped memory the GPU has finished with. */
static void host_read_begin(VkDeviceMemory mem)
{
    VkMappedMemoryRange r = { VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
    r.memory = mem;
    r.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(s_dev, 1, &r);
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
    app.pApplicationName = "PhoreverX";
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
        s_nqueues = q[s_qfam].queueCount >= 2 ? 2 : 1;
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
    float prio[2] = { 1.0f, 1.0f };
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
    /* GPU-transformed batches clip at the near plane with SV_ClipDistance, or in
     * their pixel shaders (PSH_CLIP) where the GPU lacks it, as Mali does.
     * RECOMP_GPUBE_NO_CLIPDIST=1 tests that on any GPU. */
    s_clip_dist = have.shaderClipDistance && !getenv("RECOMP_GPUBE_NO_CLIPDIST");
    want.shaderClipDistance = s_clip_dist;
    qi.queueFamilyIndex = s_qfam;
    qi.queueCount = s_nqueues;
    qi.pQueuePriorities = prio;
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
    /* The window's in-between frames go to a queue of their own where there
     * is one, so the game's waits don't wait for them too. */
    s_iqueue = s_queue;
    if (s_nqueues == 2)
        vkGetDeviceQueue(s_dev, s_qfam, 1, &s_iqueue);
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
    n = (size_t)snprintf(pre, sizeof pre, "#define ENTRY_%s 1\n#define CLIPDIST %s\n", entry,
                         s_clip_dist ? "SV_ClipDistance0" : "TEXCOORD8");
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
    s_bind.pipe = VK_NULL_HANDLE;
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
        memset(&s_bind, 0, sizeof s_bind);
        s_sets = 0;
    }
    /* An in-between frame on the other queue may still read them. */
    if (s_ngarbage && s_ifence_busy && s_iqueue != s_queue)
        vkWaitForFences(s_dev, 1, &s_ifence, VK_TRUE, UINT64_MAX);
    for (i = 0; i < s_ngarbage; i++)
        img_destroy(&s_garbage[i]);
    s_ngarbage = 0;
}

static void to_layout_on(VkCommandBuffer cmd, Img *m, VkImageLayout to)
{
    VkImageMemoryBarrier2 b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
    VkDependencyInfo di = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO };

    if (m->layout == to)
        return;
    if (cmd == s_cmd)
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
    vkCmdPipelineBarrier2(cmd, &di);
    m->layout = to;
}

static void to_layout(Img *m, VkImageLayout to)
{
    to_layout_on(s_cmd, m, to);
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
    b[0].binding = 0; b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; b[0].descriptorCount = 1;
    b[1].binding = 1; b[1].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; b[1].descriptorCount = 1;
    b[2].binding = BIND_TEX2D; b[2].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; b[2].descriptorCount = 4;
    b[3].binding = BIND_TEXCUBE; b[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; b[3].descriptorCount = 4;
    b[4].binding = BIND_SAMPLER; b[4].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; b[4].descriptorCount = 4;
    b[5].binding = 2; b[5].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; b[5].descriptorCount = 1;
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
    ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; ps[0].descriptorCount = 3 * POOL_SETS;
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
/* RECOMP_VK_SURF_TRACE=1: each surface read in from, or written back to,
 * guest memory during one frame in 300. */
static const char *s_trace_op = "";     /* what is about to use the surface */

static int surf_trace(void)
{
    static int on = -1;
    if (on < 0)
        on = getenv("RECOMP_VK_SURF_TRACE") != NULL;
    return on && s_frame % 300 == 0;
}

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
    ai.memoryTypeIndex = mem_type_read(mr.memoryTypeBits);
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

/* A blit's copy may go to memory only while memory is as it was: the title may
 * have put something else there since. */
static int copy_gone(Surf *r)
{
    if (r->copy && r->kept) {
        r->checked_frame = s_frame - 1;
        surf_check(r);
    }
    return !r->dirty;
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
             && (force || !lazy_wb() || !(r->swz || (r->copy && r->frame == s_frame)) || !surf_keep(r))
             && !copy_gone(r);
        if (!r->wb)
            continue;
        if (surf_trace())
            fprintf(stderr, "[SURF] frame %u write-back %08X %ux%u bpp %u swz %d force %d (asked %08X+%X)\n",
                    s_frame, r->va, r->w, r->h, r->bpp, r->swz, force, va, bytes);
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
    host_read_barrier(s_cmd);
    cmd_finish();
    PF_BEGIN;
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        const uint8_t *src = (const uint8_t *)r->map;
        uint8_t *g = GUEST(r->va);
        uint32_t row;
        if (!r->wb)
            continue;
        host_read_begin(r->stage_mem);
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
    if (surf_trace())
        fprintf(stderr, "[SURF] frame %u upload %08X %ux%u bpp %u swz %d stale %d\n",
                s_frame, r->va, r->w, r->h, r->bpp, r->swz, r->stale);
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
    r->gen++;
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

/* o over exactly r's bytes, laid out alike or not: a whole copy of one is a
 * whole copy of the other. */
static int surf_same_bytes(const Surf *o, const Surf *r)
{
    return o->va == r->va && surf_bytes(o) == surf_bytes(r) && o->bpp == r->bpp;
}

/* Clear the whole image to argb, on the GPU. */
static void surf_fill(Surf *r, uint32_t argb)
{
    VkClearColorValue c;
    VkImageSubresourceRange sr;

    end_rendering();
    cmd_begin();
    to_layout(&r->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    c.float32[0] = ((argb >> 16) & 0xFF) / 255.0f;
    c.float32[1] = ((argb >> 8) & 0xFF) / 255.0f;
    c.float32[2] = (argb & 0xFF) / 255.0f;
    c.float32[3] = ((argb >> 24) & 0xFF) / 255.0f;
    memset(&sr, 0, sizeof sr);
    sr.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    sr.levelCount = 1;
    sr.layerCount = 1;
    vkCmdClearColorImage(s_cmd, r->im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &sr);
    r->gen++;
}

/* Guest memory into r, with any other surface's drawing over the same bytes
 * first. A surface over exactly r's bytes that holds only a colour clear hands
 * r that clear on the GPU instead: every byte is the same colour, in either
 * layout. */
static void surf_load(Surf *r)
{
    Surf *alias = NULL;
    uint32_t i;
    int others = 0;

    r->need_load = 0;
    for (i = 0; i < SURFS; i++) {
        Surf *o = &s_surf[i];
        if (o == r || !o->dirty || !overlaps(o->va, surf_bytes(o), r->va, surf_bytes(r)))
            continue;
        if (!alias && o->clear_only && surf_same_bytes(o, r))
            alias = o;
        else
            others = 1;
    }
    if (alias && !others) {
        if (surf_trace())
            fprintf(stderr, "[SURF] frame %u clear handed %08X swz %d -> swz %d\n",
                    s_frame, r->va, alias->swz, r->swz);
        surf_fill(r, alias->clear_argb);
        r->dirty = 1;
        r->kept = 0;
        r->clear_only = 1;
        r->clear_argb = alias->clear_argb;
        alias->dirty = 0;       /* r holds those bytes now */
        alias->kept = 0;
        alias->clear_only = 0;
        alias->frame = 0;
        return;
    }
    if (alias || others)
        write_back(r->va, surf_bytes(r), 1);
    surf_upload(r);
}

/* Before anything that reads r's image. */
static void surf_need(Surf *r)
{
    if (r->need_load)
        surf_load(r);
}

/* The surface to draw into, holding what guest memory does. Read in on its
 * first use in a frame: between frames the CPU may write it (D3D11's bind).
 * A target that isn't snapshotted when bound is read in only when first
 * used: a colour clear over all of it needs none of memory. */
static Surf *surf_prepare(const Nv2aSurface *s)
{
    Surf *r = surf_get(s);

    if (!r)
        return NULL;
    r->last_use = ++s_use;
    r->copy = 0;
    if (r->frame != s_frame)
        surf_check(r);
    if (r->stale) {
        r->dirty = 0;           /* the CPU's write wins */
        r->kept = 0;
    }
    if (r->stale || (r->frame != s_frame && !r->dirty)) {
        r->stale = 0;
        r->dirty = 0;
        r->clear_only = 0;
        if (r->swz && r->bpp == 4)
            surf_load(r);       /* surf_snap below copies it */
        else
            r->need_load = 1;
    }
    r->frame = s_frame;
    if (r != s_bound) {
        if (surf_trace())
            fprintf(stderr, "[SURF] frame %u bind %08X %ux%u swz %d by %s\n",
                    s_frame, r->va, r->w, r->h, r->swz, s_trace_op);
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
    uint32_t f, l, n = 0, faces = e->cube ? 6u : 1u, big = e->font ? e->font : 1;

    for (l = 0; l < e->levels; l++)
        total += (VkDeviceSize)nv2a_tex_mip_dim(t->width, l) * nv2a_tex_mip_dim(t->height, l) * big * big * 4 + 16;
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
            px = e->font ? hud_font_draw(&lv, big) : nv2a_tex_decode(&lv);
            if (!px)
                return 0;
            memset(&c[n], 0, sizeof c[n]);
            c[n].bufferOffset = ring_put(px, (VkDeviceSize)lv.width * big * lv.height * big * 4, 16);
            c[n].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            c[n].imageSubresource.mipLevel = l;
            c[n].imageSubresource.baseArrayLayer = f;
            c[n].imageSubresource.layerCount = 1;
            c[n].imageExtent.width = lv.width * big;
            c[n].imageExtent.height = lv.height * big;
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
    uint32_t i, stride = 0, cube = t->cube ? 1 : 0, levels, pitch, slot, faces, bytes, font, big;
    uint64_t h;
    float fx, fy;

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
    bytes = stride * (faces - 1) + nv2a_tex_bytes_all(t);
    /* Made from a surface: its image when it reads the same, else its
     * drawing goes to memory first (D3D11's tex_from_surface). */
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        if (!r->im.image || !overlaps(r->va, surf_bytes(r), t->offset, bytes))
            continue;
        if (surf_reads_as(r, t)) {
            if (r == s_bound && r->snap.image)
                return r->snap.view;
            if (r != s_bound && r->frame == s_frame) {
                surf_need(r);
                if (r->copy && surf_trace())
                    fprintf(stderr, "[SURF] frame %u %08X, a blit's copy, read as a texture\n", s_frame, r->va);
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
            if (surf_trace())
                fprintf(stderr, "[SURF] frame %u %08X read as %08X %ux%u format %02X pitch %u\n", s_frame, r->va,
                        t->offset, t->width, t->height, t->color, t->pitch);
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
    scale_xy(&fx, &fy);
    font = hud_font_scale(t, fy);
    big = font ? font : 1;
    if (e && e->hash == h && e->font == font) {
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
        late_retire(&e->im);
        memset(e, 0, sizeof *e);
        if (!img_create(&e->im, VK_FORMAT_B8G8R8A8_UNORM, t->width * big, t->height * big, levels, faces,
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
    else if (guest_frame_get_interp() || e->font != font) {
        /* Changed in guest memory. Recorded frames may still draw with the old
         * one: leave it to them and upload into a new one (as D3D11). */
        late_retire(&e->im);
        if (!img_create(&e->im, VK_FORMAT_B8G8R8A8_UNORM, e->w * big, e->h * big, levels, faces,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
            img_destroy(&e->im);
            e->hash = 0;
            return VK_NULL_HANDLE;
        }
    }
    e->font = font;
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
    /* The last sampler for each of these, before building its description. */
    static struct { uint32_t filter, u, v; VkSampler s; } memo[32], *m;
    uint32_t mag = (t->filter >> 24) & 0xF, min = (t->filter >> 16) & 0xFF;
    int i;

    m = &memo[((t->filter ^ (t->filter >> 16)) + t->addr_u * 7u + t->addr_v * 13u) & 31u];
    if (m->s && m->filter == t->filter && m->u == t->addr_u && m->v == t->addr_v)
        return m->s;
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
        if (!memcmp(&s_samp[i].k, &d, sizeof d)) {
            m->filter = t->filter;
            m->u = t->addr_u;
            m->v = t->addr_v;
            return m->s = s_samp[i].s;
        }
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
    if (!s_clip_dist)
        fprintf(stderr, "[VK] no clip distances: clipping in pixel shaders\n");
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
 * the uber-shader when that fails. wbuf_mode: 0 none, 1 from rw, 2 from wv;
 * plus PSH_CLIP (ponytail: the uber-shader has no clipping variant). */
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

static int rec_should_record(const Surf *r);
static void rec_record_draw(const Surf *r, const Nv2aBatch *b, const VkDrawState *st, int has_zeta,
                            const DrawData *dd);
static void rec_record_clear(const Surf *r, int has_zeta, uint32_t flags, const float color[4],
                             float depth, uint8_t stencil);

typedef struct { Surf *r; Ds *d; } LiveBegin;

static int issue_draw(VkCommandBuffer cmd, DrawBind *db, VkDescriptorPool pool, VkBuffer buf,
                      const VkDrawState *st, int has_vb, VkDeviceSize voff, int indexed, VkDeviceSize ioff,
                      VkDeviceSize coff, VkDeviceSize foff, VkDeviceSize poff,
                      uint32_t count, uint32_t tw, uint32_t th);

static void live_begin(void *ctx)
{
    const LiveBegin *lb = (const LiveBegin *)ctx;
    begin_rendering(lb->r, lb->d);
}

/* One draw into the pass begin(ctx) opens, tw x th: the vertices, indices
 * and vertex-stage constants go into the ring, the rest is st. The ring is
 * reserved first, as a submit there would end the pass. */
static void issue(const VkDrawState *st, const void *verts, VkDeviceSize vbytes,
                  const uint32_t *indices, uint32_t count, const void *vsc,
                  uint32_t tw, uint32_t th, void (*begin)(void *), void *ctx)
{
    VkDeviceSize voff = 0, ioff = 0, coff, foff = 0, poff = 0;

    if (!ring_reserve(vbytes + (indices ? count * 4u : 0u) + sizeof st->k + sizeof st->f
                      + st->vsc_bytes + 16, 1))
        return;
    begin(ctx);
    if (vbytes)
        voff = ring_put(verts, vbytes, 16);
    if (indices)
        ioff = ring_put(indices, (VkDeviceSize)count * 4u, 16);
    coff = ring_put_same(0, &st->k, sizeof st->k, s_ubo_align);
    if (st->combiner)
        foff = ring_put_same(1, &st->f, sizeof st->f, s_ubo_align);
    if (st->vsc_bytes)
        poff = ring_put_same(2, vsc, st->vsc_bytes, s_ubo_align);
    if (issue_draw(s_cmd, &s_bind, s_dpool, s_ring, st, vbytes != 0, voff, indices != NULL, ioff,
                   coff, foff, poff, count, tw, th))
        s_sets++;
}

/* The set for st's textures and samplers, made on first use. */
static VkDescriptorSet draw_set(DrawBind *db, VkDescriptorPool pool, VkBuffer buf, const VkDrawState *st)
{
    VkDescriptorBufferInfo bi[3];
    VkDescriptorImageInfo i2[4], ic[4], is[4];
    VkWriteDescriptorSet w[6];
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    VkDescriptorSet set;
    SetKey k;
    uint64_t h;
    uint32_t slot;
    int i;

    memset(&k, 0, sizeof k);
    memcpy(k.v2, st->v2, sizeof k.v2);
    memcpy(k.vc, st->vc, sizeof k.vc);
    memcpy(k.smp, st->smp, sizeof k.smp);
    k.vsc_bytes = st->vsc_bytes;
    h = fnv64(&k, sizeof k, 1469598103934665603ull);
    slot = (uint32_t)(h ^ (h >> 32)) & (BIND_SETS - 1);
    if (db->sets[slot].set && !memcmp(&db->sets[slot].k, &k, sizeof k))
        return db->sets[slot].set;

    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &s_dsl;
    if (!vk_ok(vkAllocateDescriptorSets(s_dev, &ai, &set), "vkAllocateDescriptorSets"))
        return VK_NULL_HANDLE;
    memset(w, 0, sizeof w);
    for (i = 0; i < 6; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set;
    }
    /* All three, used or not: each dynamic offset needs its buffer. */
    for (i = 0; i < 3; i++) {
        bi[i].buffer = buf;
        bi[i].offset = 0;
        w[i].dstBinding = (uint32_t)i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[i].pBufferInfo = &bi[i];
    }
    bi[0].range = sizeof st->k;
    bi[1].range = sizeof st->f;
    bi[2].range = st->vsc_bytes ? st->vsc_bytes : 16;
    for (i = 0; i < 4; i++) {
        i2[i].sampler = ic[i].sampler = VK_NULL_HANDLE;
        i2[i].imageView = st->v2[i];
        ic[i].imageView = st->vc[i];
        i2[i].imageLayout = ic[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        is[i].sampler = st->smp[i];
        is[i].imageView = VK_NULL_HANDLE;
        is[i].imageLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
    w[3].dstBinding = BIND_TEX2D; w[3].descriptorCount = 4;
    w[3].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w[3].pImageInfo = i2;
    w[4].dstBinding = BIND_TEXCUBE; w[4].descriptorCount = 4;
    w[4].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; w[4].pImageInfo = ic;
    w[5].dstBinding = BIND_SAMPLER; w[5].descriptorCount = 4;
    w[5].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; w[5].pImageInfo = is;
    vkUpdateDescriptorSets(s_dev, 6, w, 0, NULL);
    db->sets[slot].k = k;
    db->sets[slot].set = set;
    return set;
}

/* The draw itself on cmd: its descriptor set from pool, its vertices,
 * indices and constants at those offsets in buf. 0 if no set was left. */
static int issue_draw(VkCommandBuffer cmd, DrawBind *db, VkDescriptorPool pool, VkBuffer buf,
                      const VkDrawState *st, int has_vb, VkDeviceSize voff, int indexed, VkDeviceSize ioff,
                      VkDeviceSize coff, VkDeviceSize foff, VkDeviceSize poff,
                      uint32_t count, uint32_t tw, uint32_t th)
{
    const uint32_t off[3] = { (uint32_t)coff, (uint32_t)foff, (uint32_t)poff };     /* in binding order */
    const float bias = st->has_bias ? st->bias : 0.0f, slope = st->has_bias ? st->slope : 0.0f;
    const int all = !db->pipe;
    VkDescriptorSet set = draw_set(db, pool, buf, st);

    if (!set)
        return 0;
    if (st->pipe != db->pipe) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, st->pipe);
        db->pipe = st->pipe;
        if (cmd == s_cmd)
            s_pf_binds++;
    }
    if (all || set != db->set || memcmp(off, db->off, sizeof off)) {
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_layout, 0, 1, &set, 3, off);
        db->set = set;
        memcpy(db->off, off, sizeof off);
    }
    if (has_vb)
        vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &voff);
    if (all)
        db->indexed = 0;
    if (indexed && !db->indexed) {
        vkCmdBindIndexBuffer(cmd, buf, 0, VK_INDEX_TYPE_UINT32);
        db->indexed = 1;
    }
    if (all || tw != db->tw || th != db->th) {
        /* D3D's y-down clip space: a viewport of negative height. */
        VkViewport vp;
        vp.x = 0.0f;
        vp.y = (float)th;
        vp.width = (float)tw;
        vp.height = -(float)th;
        vp.minDepth = 0.0f;
        vp.maxDepth = 1.0f;
        vkCmdSetViewport(cmd, 0, 1, &vp);
        db->tw = tw;
        db->th = th;
    }
    if (all || memcmp(&st->sc, &db->sc, sizeof db->sc)) {
        vkCmdSetScissor(cmd, 0, 1, &st->sc);
        db->sc = st->sc;
    }
    if (all || memcmp(st->bc, db->bc, sizeof db->bc)) {
        vkCmdSetBlendConstants(cmd, st->bc);
        memcpy(db->bc, st->bc, sizeof db->bc);
    }
    if (all || st->sref != db->sref) {
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, st->sref);
        db->sref = st->sref;
    }
    if (all || bias != db->bias || slope != db->slope) {
        vkCmdSetDepthBias(cmd, bias, 0.0f, slope);
        db->bias = bias;
        db->slope = slope;
    }
    if (indexed)
        vkCmdDrawIndexed(cmd, count, 1, (uint32_t)(ioff / 4), 0, 0);
    else
        vkCmdDraw(cmd, count, 1, 0, 0);
    return 1;
}

static void vk_draw_body(const Nv2aSurface *s, const Nv2aBatch *b)
{
    const Nv2aRenderState *rs = b->state;
    VkImageView v2[4], vc[4];
    VkSampler smp[4];
    Consts k;
    FullConsts f;
    union { ProgConsts p; FfpConsts f; } vc_u;
    DrawData dd;
    VkDrawState ds;
    LiveBegin lb;
    PipeKey pk;
    VkShaderModule vs, fs;
    const char *vs_entry = "main", *fs_entry = "ps";
    uint32_t vtx;
    Surf *r;
    Ds *d = NULL;
    int wb, st, combiner;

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
    s_trace_op = "draw";
    if (!(r = surf_prepare(s)))
        return;
    surf_need(r);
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
        fs = psh_get(rs, &f, (wb ? (b->full ? 1u : 2u) : 0u) | (b->full || s_clip_dist ? 0u : PSH_CLIP), &fs_entry);
    }
    memset(&ds, 0, sizeof ds);
    if (!clip_rect(rs, r, &ds.sc))
        return;
    ds.has_bias = d && poly_offset(rs, &ds.bias, &ds.slope);
    /* A large surface's pixel spans less depth change: the larger factor, as D3D11. */
    ds.slope *= r->fx > r->fy ? r->fx : r->fy;
    pipe_key(&pk, vs, vs_entry, fs, fs_entry, vtx, r, d, rs, ds.has_bias);
    if (!(ds.pipe = pipe_get(&pk)))
        return;
    ds.combiner = combiner;
    ds.k = k;
    if (combiner)
        ds.f = f;
    memcpy(ds.v2, v2, sizeof v2);
    memcpy(ds.vc, vc, sizeof vc);
    memcpy(ds.smp, smp, sizeof smp);
    ds.bc[0] = ((rs->blend_color >> 16) & 0xFF) / 255.0f;
    ds.bc[1] = ((rs->blend_color >> 8) & 0xFF) / 255.0f;
    ds.bc[2] = (rs->blend_color & 0xFF) / 255.0f;
    ds.bc[3] = ((rs->blend_color >> 24) & 0xFF) / 255.0f;
    ds.sref = rs->stencil_ref & 0xFF;
    ds.vsc_bytes = dd.vsc ? dd.vsc_bytes : 0;
    if (rec_should_record(r))
        rec_record_draw(r, b, &ds, d != NULL, &dd);
    lb.r = r;
    lb.d = d;
    issue(&ds, dd.verts, dd.vbytes, dd.indices, dd.count, dd.vsc, r->tw, r->th, live_begin, &lb);
    r->dirty = 1;
    r->clear_only = 0;
    r->gen++;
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
    s_trace_op = (flags & 0xF0u) ? "colour clear" : "depth clear";
    if (!up() || !(r = surf_prepare(s)))
        return;
    if (rs && rs->zeta_va)
        d = ds_get(rs->zeta_va, r->tw, r->th);
    if (!(flags & 0xF0u) && !((flags & 3u) && d))
        return;
    if (flags & 0xF0u) {
        /* Over the whole surface: what memory or another surface held there
         * is gone, except another surface's drawing beyond these bytes. */
        uint32_t i;
        if (r->need_load) {
            r->need_load = 0;
            for (i = 0; i < SURFS; i++) {
                Surf *o = &s_surf[i];
                if (o == r || !o->dirty || !overlaps(o->va, surf_bytes(o), r->va, surf_bytes(r)))
                    continue;
                if (o->va >= r->va && o->va + surf_bytes(o) <= r->va + surf_bytes(r)) {
                    o->dirty = 0;
                    o->kept = 0;
                    o->clear_only = 0;
                    o->frame = 0;
                } else {
                    write_back(o->va, surf_bytes(o), 1);
                }
            }
        }
        r->clear_only = 1;      /* all of it is this colour now */
        r->clear_argb = argb;
    } else {
        surf_need(r);           /* depth only: the colour stays */
    }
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
    if (rec_should_record(r)) {
        const int z24 = zscale(rs) > 70000.0f;
        const float col[4] = { ((argb >> 16) & 0xFF) / 255.0f, ((argb >> 8) & 0xFF) / 255.0f,
                               (argb & 0xFF) / 255.0f, ((argb >> 24) & 0xFF) / 255.0f };
        rec_record_clear(r, d != NULL, flags, col,
                         z24 ? (float)(zstencil >> 8) / 16777215.0f : (float)(zstencil & 0xFFFF) / 65535.0f,
                         z24 ? (uint8_t)(zstencil & 0xFF) : 0);
    }
    memset(&cr, 0, sizeof cr);
    cr.rect.extent.width = r->tw;
    cr.rect.extent.height = r->th;
    cr.layerCount = 1;
    vkCmdClearAttachments(s_cmd, n, ca, 1, &cr);
    r->gen++;
}

static int  host_buf(HostBuf *hb, VkDeviceSize bytes);
static void copy_to_host(Img *im, uint32_t w, uint32_t h, const HostBuf *hb);
static HostBuf *present_buf(int committed);

static uint32_t s_shown_va[4];      /* where the last flips showed from */
static const Surf *s_early;         /* the surface read back ahead, and into what */
static const HostBuf *s_early_buf;

/* The large frame about to be shown, read back whole with the same submit as
 * the write-back, so that vk_present_frame needn't wait for one of its own. */
static void read_back_early(void)
{
    uint32_t i, k;

    s_early = NULL;
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        HostBuf *hb;
        if (!r->im.image || !r->big || r->swz || r->bpp != 4 || r->stale || r->frame != s_frame)
            continue;
        for (k = 0; k < 4 && s_shown_va[k] != r->va; k++)
            ;
        if (k == 4)
            continue;
        hb = present_buf(0);
        if ((VkDeviceSize)r->tw * r->th * 4 > hb->bytes) {
            cmd_finish();       /* the old one may be in use */
            if (!host_buf(hb, (VkDeviceSize)r->tw * r->th * 4))
                return;
        }
        copy_to_host(&r->im, r->tw, r->th, hb);
        s_early = r;
        s_early_buf = hb;
        return;
    }
}

/* present_sync: the frame has to be in guest memory before the window copies it. */
static void vk_present_sync(void)
{
    static uint32_t frames;
    PF_BEGIN;
    if (s_state <= 0)
        return;
    read_back_early();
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

static void rec_after_flip(void);

static void vk_flip(void)
{
    if (s_state > 0)
        rec_after_flip();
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

/* An image blit of a whole surface, on the GPU: PSO copies the back buffer to a
 * texture each frame, for water that bends what is behind it. The destination
 * becomes a surface, which tex_get reads and which goes to memory only if
 * something reads it otherwise, or if it isn't copied to again by the next flip. */
static int vk_copy(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t dst_pitch,
                   uint32_t w, uint32_t h, uint32_t bpp)
{
    Nv2aSurface ds;
    Surf *from = NULL, *to;
    VkImageCopy c;
    uint32_t i;

    if (s_state <= 0 || !lazy_wb() || bpp != 4 || dst_pitch != w * bpp
            || overlaps(src, src_pitch * h, dst, dst_pitch * h))
        return 0;
    for (i = 0; i < SURFS; i++) {
        Surf *r = &s_surf[i];
        if (!r->im.image)
            continue;
        if (r->va == src && r->pitch == src_pitch && r->w == w && r->h == h && r->bpp == bpp && !r->swz
                && r->frame == s_frame && !r->stale && !r->need_load)
            from = r;
    }
    if (!from)
        return 0;
    for (i = 0; i < SURFS; i++) {       /* others there lose what the copy covers */
        Surf *r = &s_surf[i];
        if (!r->im.image || !overlaps(r->va, surf_bytes(r), dst, dst_pitch * h)
                || (r->copy && r->va == dst && r->w == w && r->h == h && r->pitch == dst_pitch))
            continue;
        if (r == s_bound)
            return 0;
        surf_check(r);
        if (r->dirty)
            write_back(r->va, surf_bytes(r), 1);
        r->stale = 1;
    }
    memset(&ds, 0, sizeof ds);
    ds.color_va = dst;
    ds.width = w;
    ds.height = h;
    ds.pitch = dst_pitch;
    ds.bytes_per_pixel = bpp;
    from->last_use = ++s_use;
    if (!(to = surf_get(&ds)) || to == from || to->tw != from->tw || to->th != from->th)
        return 0;
    if (!to->copy)
        to->kept = 0;
    to->copy = 1;
    copy_gone(to);
    if (!surf_keep(to))
        return 0;
    end_rendering();
    cmd_begin();
    to_layout(&from->im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    to_layout(&to->im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
    c.extent.width = to->tw;
    c.extent.height = to->th;
    c.extent.depth = 1;
    vkCmdCopyImage(s_cmd, from->im.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   to->im.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    to->dirty = 1;
    to->stale = to->need_load = to->clear_only = 0;
    to->frame = s_frame;
    to->last_use = ++s_use;
    to->gen++;
    return 1;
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

/* ---- Frame recording & 3D interpolation (>30 FPS presentation) ---------- */
/*
 * A port of nv2a_d3d11_backend.c's. Each draw into a surface that can be the
 * shown frame is recorded: its vertices, indices, vertex-stage constants and
 * VkDrawState. At the window's present the frame is committed with its time
 * (rec_commit); the window thread then asks for in-between frames
 * (vk_render_interp), drawn from the two newest at t with matched draws'
 * transforms blended. The matching and blending (rec_match_frames, the
 * interp_* constants and vertices, particles) are D3D11's code unchanged.
 *
 * Unlike D3D11 (a deferred context and shared textures), the replay is
 * recorded on the game's own command buffers under s_lock, which every entry
 * point takes, and read back for the window as pixels
 * (guest_frame_render_interp_pixels). A recorded draw keeps its texture
 * views, so while interpolation is on a texture that is rewritten or evicted
 * retires late (late_retire), and a surface read as a texture is copied as it
 * was (rec_stable_view).
 */

static uint64_t fnv1a_u32(uint64_t h, uint32_t v);

enum {
    REC_CLEAR  = 1,
    REC_FFP    = 2,
    REC_PROG   = 3,
    REC_FULL   = 4,
    REC_SIMPLE = 5
};

typedef struct {
    int kind;
    uint32_t color_va, pitch;
    int has_zeta;

    /* REC_CLEAR */
    uint32_t clear_flags;
    float clear_color[4];
    float clear_depth;
    uint8_t clear_stencil;

    /* Draw buffers inside parent RecFrame */
    size_t vb_off, vb_bytes;
    uint32_t vtx_count, vtx_stride;
    size_t ib_off;
    uint32_t ib_count;
    size_t ffp_idx;
    size_t prog_idx;

    VkDrawState ds;               /* views made stable (rec_stable_view) */

    /* Matching & decomposed 3D transform metadata (REC_FFP) */
    uint64_t exact_key;
    uint64_t topo_key;
    int      is_3d;
    int      mv_ok;
    int      proj_ok;
    int      mv_from_composite;
    int      mv_is_identity;
    int      lighting_on;
    float    mv_eff[4][4];
    float    mv_T[3], mv_q[4], mv_S[3];
    float    proj_vp[4][4];
    float    centroid_local[3];
    float    centroid_eye[3];
    int      inv_mv_transposed;
    int      match_idx;
    int      match_vlerp;
    uint8_t  blend, zwrite, ztest;
    uint64_t mat_key;           /* hash of textures and state, part of topo_key */
    int      particle, grouped; /* rec_analyze_particle */
    float    size;              /* ... half its diagonal */
    int      has_vel;
    float    vel[3];            /* its own motion since the last frame, in eye space */
    int      match_eye;         /* rec_match_shapes: corners moved in eye space */
    int      view[4];           /* the part of the picture it draws in: left, top, right, bottom */
    int      loop_from;         /* rec_match_loops: the draw it was matched with before, or -1 */
    int      own_view;          /* a picture within the picture (minimap), not the world's camera */
} RecCmd;

#define REC_KEEPS 32

typedef struct {
    RecCmd     *cmds;
    size_t      cmd_count, cmd_cap;
    uint8_t    *vb_data;
    size_t      vb_used, vb_cap;
    uint32_t   *ib_data;
    size_t      ib_used, ib_cap;
    FfpConsts  *ffp_data;
    size_t      ffp_used, ffp_cap;
    ProgConsts *prog_data;
    size_t      prog_used, prog_cap;

    int         pins;           /* unused here: the replay holds s_lock throughout */
    int         analyzed, matched;
    int64_t     show_qpc, show_ticks;   /* when to move to this frame, and for how long (ns) */
    uint32_t    seq;            /* counts recorded frames */
    uint32_t    fb_va, pitch, tw, th, w, h;
    float       fx, fy;
    int         has_clear;
    uint32_t    ffp_3d_count;
    int         scene_cut;
    int         has_proj_vp;
    float       proj_vp[4][4];
    float       proj_vp_inv[4][4];
    int         cam_ok;
    float       cam_dv[4][4];
    float       cam_dv_inv[4][4];
    float       cam_T[3], cam_q[4];
    uint32_t    cam_inliers;
    uint32_t    stat_exact, stat_vlerp, stat_unmatched, stat_2d, stat_cuts, stat_stale_mv;
    uint32_t    stat_part, stat_part_new;

    /* Surfaces read as textures, copied as they were (rec_stable_view). */
    Img         keep[REC_KEEPS];
    VkImageView keep_of[REC_KEEPS];
    uint32_t    keep_gen[REC_KEEPS];
    int         nkeep;
    int         broken;         /* a draw holds a view that may go: not replayed */
    HostBuf     pix;            /* the frame itself, read back for the window (tw x th) */
    int         has_pix;
} RecFrame;

/* Recorded frames: the one being recorded and the last three shown or to be
 * shown (newest first). */
#define REC_POOL 6
static RecFrame         s_rec[REC_POOL];
static int              s_rec_build = 0;        /* -1: none free */
static int              s_rec_hist[3] = { -1, -1, -1 };
static uint32_t         s_rec_seq;
static int              s_rec_committed = 0;

static Img              s_interp_rt, s_interp_ds;
static uint32_t         s_interp_w, s_interp_h;
static int              s_ipass;                /* the replay's pass: 1 colour only, 2 with depth */
static int              s_ipass_fresh;          /* its depth not yet cleared this replay */

static int      *s_match_head, *s_match_next;
static uint8_t  *s_match_used;
static size_t    s_match_ht_cap, s_match_item_cap;

static int64_t   s_interp_qpc_freq = 1000000000;    /* the clock counts ns (qpc_now) */
static int64_t   s_interp_flip_qpc;
static int64_t   s_interp_dt_ticks;
static int       s_last_proj_ok;
static uint32_t  s_last_proj_w, s_last_proj_h;
static float     s_last_proj_vp[4][4];
static int       s_interp_diag = -1;

static int64_t qpc_now(void)
{
    return (int64_t)(now_ms() * 1e6);
}

/* Images a recorded draw may still use: destroyed some frames on. */
#define MAX_LATE 1024
static struct { Img m; uint32_t frame; } s_late[MAX_LATE];
static int s_nlate;

static void late_age(int all)
{
    int i, j = 0;
    for (i = 0; i < s_nlate; i++) {
        if (all || s_frame - s_late[i].frame >= 6)
            img_retire(&s_late[i].m);
        else
            s_late[j++] = s_late[i];
    }
    s_nlate = j;
}

static void rec_clear_history(void);

static void late_retire(Img *m)
{
    if (!m->image)
        return;
    if (!guest_frame_get_interp()) {
        img_retire(m);
        return;
    }
    if (s_nlate == MAX_LATE) {      /* no recorded frame may use them after this */
        rec_clear_history();
        late_age(1);
    }
    s_late[s_nlate].m = *m;
    s_late[s_nlate].frame = s_frame;
    s_nlate++;
    memset(m, 0, sizeof *m);
}

static void rec_reset(RecFrame *rf)
{
    int i;
    for (i = 0; i < rf->nkeep; i++) {
        img_retire(&rf->keep[i]);
        rf->keep_of[i] = VK_NULL_HANDLE;
    }
    rf->nkeep = 0;
    rf->broken = 0;
    rf->has_pix = 0;
    rf->cmd_count = 0;
    rf->vb_used = 0;
    rf->ib_used = 0;
    rf->ffp_used = 0;
    rf->prog_used = 0;
    rf->fb_va = 0;
    rf->pitch = 0;
    rf->has_clear = 0;
    rf->ffp_3d_count = 0;
    rf->analyzed = rf->matched = 0;
    rf->scene_cut = 0;
    rf->has_proj_vp = 0;
    rf->cam_ok = 0;
    rf->cam_inliers = 0;
    rf->stat_exact = rf->stat_vlerp = rf->stat_unmatched = rf->stat_2d = rf->stat_cuts = rf->stat_stale_mv = 0;
}

/* Next frame to record into. */
static void rec_pick_build(void)
{
    int i;
    s_rec_build = -1;
    for (i = 0; i < REC_POOL; i++)
        if (!s_rec[i].pins && i != s_rec_hist[0] && i != s_rec_hist[1] && i != s_rec_hist[2]) {
            rec_reset(&s_rec[i]);
            s_rec_build = i;
            return;
        }
}

static int s_interp_busy, s_interp_drop;   /* the window is replaying into them (under s_vk_lock) */

static void rec_free_interp_surfaces(void)
{
    if (s_interp_busy) {
        s_interp_drop = 1;
        return;
    }
    img_retire(&s_interp_rt);
    img_retire(&s_interp_ds);
    s_interp_w = s_interp_h = 0;
}

static void rec_clear_history(void)
{
    int i;
    s_rec_hist[0] = s_rec_hist[1] = s_rec_hist[2] = -1;
    for (i = 0; i < REC_POOL; i++)
        if (!s_rec[i].pins)
            rec_reset(&s_rec[i]);
    rec_pick_build();
    s_rec_committed = 0;
    s_interp_flip_qpc = 0;
}

/* Only what can be the shown frame: not render-to-texture. */
static int rec_should_record(const Surf *r)
{
    return s_rec_build >= 0 && guest_frame_get_interp() && r && !r->swz && r->bpp == 4
        && r->w == 640 && r->h == 480;
}

static int rec_push_vb(RecFrame *rf, const void *src, size_t bytes, size_t *out_off)
{
    size_t aligned;
    if (!bytes) {
        *out_off = rf->vb_used;
        return 1;
    }
    aligned = (rf->vb_used + 15u) & ~((size_t)15u);
    if (aligned + bytes > rf->vb_cap) {
        size_t ncap = rf->vb_cap ? rf->vb_cap * 2 : (4u << 20);
        uint8_t *p;
        while (ncap < aligned + bytes)
            ncap *= 2;
        p = (uint8_t *)realloc(rf->vb_data, ncap);
        if (!p) return 0;
        rf->vb_data = p;
        rf->vb_cap = ncap;
    }
    memcpy(rf->vb_data + aligned, src, bytes);
    *out_off = aligned;
    rf->vb_used = aligned + bytes;
    return 1;
}

static int rec_push_ib(RecFrame *rf, const uint32_t *src, size_t count, size_t *out_off)
{
    if (!count) {
        *out_off = rf->ib_used;
        return 1;
    }
    if (rf->ib_used + count > rf->ib_cap) {
        size_t ncap = rf->ib_cap ? rf->ib_cap * 2 : (256u << 10);
        uint32_t *p;
        while (ncap < rf->ib_used + count)
            ncap *= 2;
        p = (uint32_t *)realloc(rf->ib_data, ncap * sizeof *p);
        if (!p) return 0;
        rf->ib_data = p;
        rf->ib_cap = ncap;
    }
    memcpy(rf->ib_data + rf->ib_used, src, count * sizeof *src);
    *out_off = rf->ib_used;
    rf->ib_used += count;
    return 1;
}

static int rec_push_ffp(RecFrame *rf, const FfpConsts *fc, size_t *out_idx)
{
    if (rf->ffp_used + 1 > rf->ffp_cap) {
        size_t ncap = rf->ffp_cap ? rf->ffp_cap * 2 : 1024u;
        FfpConsts *p = (FfpConsts *)realloc(rf->ffp_data, ncap * sizeof *p);
        if (!p) return 0;
        rf->ffp_data = p;
        rf->ffp_cap = ncap;
    }
    *out_idx = rf->ffp_used;
    rf->ffp_data[rf->ffp_used++] = *fc;
    return 1;
}

static int rec_push_prog(RecFrame *rf, const ProgConsts *pc, size_t *out_idx)
{
    if (rf->prog_used + 1 > rf->prog_cap) {
        size_t ncap = rf->prog_cap ? rf->prog_cap * 2 : 256u;
        ProgConsts *p = (ProgConsts *)realloc(rf->prog_data, ncap * sizeof *p);
        if (!p) return 0;
        rf->prog_data = p;
        rf->prog_cap = ncap;
    }
    *out_idx = rf->prog_used;
    rf->prog_data[rf->prog_used++] = *pc;
    return 1;
}

/* The next command's place, cleared; it counts once cmd_count goes up. */
static RecCmd *rec_new_cmd(RecFrame *rf)
{
    if (rf->cmd_count + 1 > rf->cmd_cap) {
        size_t ncap = rf->cmd_cap ? rf->cmd_cap * 2 : 2048u;
        RecCmd *p = (RecCmd *)realloc(rf->cmds, ncap * sizeof *p);
        if (!p) return NULL;
        rf->cmds = p;
        rf->cmd_cap = ncap;
    }
    memset(&rf->cmds[rf->cmd_count], 0, sizeof *rf->cmds);
    return &rf->cmds[rf->cmd_count];
}

/* A texture as it is now, for a draw replayed after the game has gone on: a
 * surface the game draws into is copied, once for each state it was read in
 * (Surf.gen). Textures are never rewritten while recorded draws may use them
 * (tex_get_body, late_retire). */
static VkImageView rec_stable_view(RecFrame *rf, VkImageView v)
{
    uint32_t i;
    int k;

    for (i = 0; v && i < SURFS; i++) {
        Surf *r = &s_surf[i];
        Img *from, *q;
        VkImageLayout back;
        VkImageCopy c;
        uint32_t w, h;

        if (!r->im.image || (v != r->im.view && v != r->snap.view))
            continue;
        for (k = 0; k < rf->nkeep; k++)
            if (rf->keep_of[k] == v && rf->keep_gen[k] == r->gen)
                return rf->keep[k].view;
        if (rf->nkeep == REC_KEEPS) {
            rf->broken = 1;
            return v;
        }
        from = v == r->im.view ? &r->im : &r->snap;
        w = from == &r->im ? r->tw : r->w;
        h = from == &r->im ? r->th : r->h;
        q = &rf->keep[rf->nkeep];
        if (!img_create(q, VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT)) {
            img_destroy(q);
            rf->broken = 1;
            return v;
        }
        end_rendering();
        cmd_begin();
        back = from->layout;
        to_layout(from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        to_layout(q, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        memset(&c, 0, sizeof c);
        c.srcSubresource.aspectMask = c.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.srcSubresource.layerCount = c.dstSubresource.layerCount = 1;
        c.extent.width = w;
        c.extent.height = h;
        c.extent.depth = 1;
        vkCmdCopyImage(s_cmd, from->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       q->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        to_layout(q, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        to_layout(from, back == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : back);
        rf->keep_of[rf->nkeep] = v;
        rf->keep_gen[rf->nkeep] = r->gen;
        rf->nkeep++;
        return q->view;
    }
    return v;
}

static void rec_record_clear(const Surf *r, int has_zeta, uint32_t flags, const float color[4],
                             float depth, uint8_t stencil)
{
    RecFrame *rf = &s_rec[s_rec_build];
    RecCmd *cmd = rec_new_cmd(rf);

    if (!cmd)
        return;
    cmd->kind = REC_CLEAR;
    cmd->color_va = r->va;
    cmd->pitch = r->pitch;
    cmd->has_zeta = has_zeta;
    cmd->clear_flags = flags;
    memcpy(cmd->clear_color, color, 16);
    cmd->clear_depth = depth;
    cmd->clear_stencil = stencil;
    rf->cmd_count++;
    if (flags & 0xF0)
        rf->has_clear = 1;
}

static void rec_record_draw(const Surf *r, const Nv2aBatch *b, const VkDrawState *st, int has_zeta,
                            const DrawData *dd)
{
    RecFrame *rf = &s_rec[s_rec_build];
    const Nv2aRenderState *rs = b->state;
    RecCmd *cmd = rec_new_cmd(rf);
    int i;

    if (!cmd)
        return;
    cmd->color_va = r->va;
    cmd->pitch = r->pitch;
    cmd->has_zeta = has_zeta;
    cmd->match_idx = -1;
    cmd->vb_bytes = (size_t)dd->vbytes;
    cmd->blend = rs->blend_enable != 0;
    cmd->zwrite = rs->depth_write != 0;
    cmd->ztest = rs->depth_test_enable != 0;
    if (b->program) {
        cmd->kind = REC_PROG;
        cmd->vtx_count = b->program->vertex_count;
        cmd->ib_count = dd->count;
    } else if (b->ffp) {
        cmd->kind = REC_FFP;
        cmd->vtx_count = b->ffp->vertex_count;
        cmd->ib_count = dd->count;
    } else {
        cmd->kind = b->full ? REC_FULL : REC_SIMPLE;
        cmd->vtx_count = dd->count;
    }
    cmd->vtx_stride = cmd->vtx_count ? (uint32_t)(dd->vbytes / cmd->vtx_count) : 0;
    if (!rec_push_vb(rf, dd->verts, cmd->vb_bytes, &cmd->vb_off))
        return;
    if (dd->indices && !rec_push_ib(rf, dd->indices, dd->count, &cmd->ib_off))
        return;
    if (cmd->kind == REC_PROG && !rec_push_prog(rf, (const ProgConsts *)dd->vsc, &cmd->prog_idx))
        return;
    if (cmd->kind == REC_FFP && !rec_push_ffp(rf, (const FfpConsts *)dd->vsc, &cmd->ffp_idx))
        return;
    cmd->ds = *st;
    for (i = 0; i < 4; i++) {
        cmd->ds.v2[i] = rec_stable_view(rf, st->v2[i]);
        cmd->ds.vc[i] = rec_stable_view(rf, st->vc[i]);
    }
    if (cmd->kind == REC_FFP) {
        /* Material / texture / topology hash (invariant across skinning & camera movement) */
        const Nv2aFfpBatch *fb = b->ffp;
        uint64_t sh = 14695981039346656037ull;
        uint32_t s;
        sh = fnv1a_u32(sh, fb->vertex_count);
        sh = fnv1a_u32(sh, fb->index_count);
        sh = fnv1a_u32(sh, fb->attr_flags);
        sh = fnv1a_u32(sh, b->stage_valid);
        for (s = 0; s < 4; s++) {
            if (!((b->stage_valid >> s) & 1u))
                continue;
            sh = fnv1a_u32(sh, b->stage[s].offset);
            sh = fnv1a_u32(sh, b->stage[s].width);
            sh = fnv1a_u32(sh, b->stage[s].height);
            sh = fnv1a_u32(sh, b->stage[s].color);
        }
        if (b->combiner) {
            sh = fnv1a_u32(sh, b->combiner->control);
            sh = fnv1a_u32(sh, b->combiner->final0);
            sh = fnv1a_u32(sh, b->combiner->final1);
            sh = fnv1a_u32(sh, b->combiner->stage_program);
        }
        sh = fnv1a_u32(sh, rs->blend_enable | (rs->depth_test_enable << 1)
                           | (rs->depth_write << 2) | (rs->cull_enable << 3));
        sh = fnv1a_u32(sh, rs->cull_face);
        sh = fnv1a_u32(sh, (uint32_t)(uintptr_t)st->pipe);
        cmd->view[0] = st->sc.offset.x;
        cmd->view[1] = st->sc.offset.y;
        cmd->view[2] = st->sc.offset.x + (int)st->sc.extent.width;
        cmd->view[3] = st->sc.offset.y + (int)st->sc.extent.height;
        for (s = 0; s < 4; s++)
            sh = fnv1a_u32(sh, (uint32_t)cmd->view[s]);
        cmd->mat_key = sh;
    }
    rf->cmd_count++;
}

/* ---- Matching and blending (the window's thread, under s_lock) ----------
 * nv2a_d3d11_backend.c's, as it is. */

static int interp_diag_on(void)
{
    if (s_interp_diag < 0) {
        const char *e = getenv("RECOMP_INTERP_DIAG");
        s_interp_diag = (e && e[0] != '0') ? 1 : 0;
    }
    return s_interp_diag;
}

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t i;
    for (i = 0; i < bytes; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ull;
    }
    return h;
}

static uint64_t fnv1a_u32(uint64_t h, uint32_t v)
{
    return fnv1a_bytes(h, &v, sizeof v);
}

static void mat4_mul(const float A[4][4], const float B[4][4], float C[4][4])
{
    int i, j, k;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            float s = 0.0f;
            for (k = 0; k < 4; k++)
                s += A[i][k] * B[k][j];
            C[i][j] = s;
        }
    }
}

static void mat4_transpose(const float A[4][4], float T[4][4])
{
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            T[i][j] = A[j][i];
}

static int mat4_invert(const float m_in[4][4], float inv_out[4][4])
{
    const float *m = &m_in[0][0];
    float inv[16], det;
    int i;

    inv[0] = m[5]*m[10]*m[15] - m[5]*m[11]*m[14] - m[9]*m[6]*m[15]
           + m[9]*m[7]*m[14] + m[13]*m[6]*m[11] - m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15] + m[4]*m[11]*m[14] + m[8]*m[6]*m[15]
           - m[8]*m[7]*m[14] - m[12]*m[6]*m[11] + m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15] - m[4]*m[11]*m[13] - m[8]*m[5]*m[15]
           + m[8]*m[7]*m[13] + m[12]*m[5]*m[11] - m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14] + m[4]*m[10]*m[13] + m[8]*m[5]*m[14]
            - m[8]*m[6]*m[13] - m[12]*m[5]*m[10] + m[12]*m[6]*m[9];

    inv[1] = -m[1]*m[10]*m[15] + m[1]*m[11]*m[14] + m[9]*m[2]*m[15]
           - m[9]*m[3]*m[14] - m[13]*m[2]*m[11] + m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15] - m[0]*m[11]*m[14] - m[8]*m[2]*m[15]
           + m[8]*m[3]*m[14] + m[12]*m[2]*m[11] - m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15] + m[0]*m[11]*m[13] + m[8]*m[1]*m[15]
           - m[8]*m[3]*m[13] - m[12]*m[1]*m[11] + m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14] - m[0]*m[10]*m[13] - m[8]*m[1]*m[14]
            + m[8]*m[2]*m[13] + m[12]*m[1]*m[10] - m[12]*m[2]*m[9];

    inv[2] = m[1]*m[6]*m[15] - m[1]*m[7]*m[14] - m[5]*m[2]*m[15]
           + m[5]*m[3]*m[14] + m[13]*m[2]*m[7] - m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15] + m[0]*m[7]*m[14] + m[4]*m[2]*m[15]
           - m[4]*m[3]*m[14] - m[12]*m[2]*m[7] + m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15] - m[0]*m[7]*m[13] - m[4]*m[1]*m[15]
            + m[4]*m[3]*m[13] + m[12]*m[1]*m[7] - m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14] + m[0]*m[6]*m[13] + m[4]*m[1]*m[14]
            - m[4]*m[2]*m[13] - m[12]*m[1]*m[6] + m[12]*m[2]*m[5];

    inv[3] = -m[1]*m[6]*m[11] + m[1]*m[7]*m[10] + m[5]*m[2]*m[11]
           - m[5]*m[3]*m[10] - m[9]*m[2]*m[7] + m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11] - m[0]*m[7]*m[10] - m[4]*m[2]*m[11]
           + m[4]*m[3]*m[10] + m[8]*m[2]*m[7] - m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11] + m[0]*m[7]*m[9] + m[4]*m[1]*m[11]
            - m[4]*m[3]*m[9] - m[8]*m[1]*m[7] + m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10] - m[0]*m[6]*m[9] - m[4]*m[1]*m[10]
            + m[4]*m[2]*m[9] + m[8]*m[1]*m[6] - m[8]*m[2]*m[5];

    det = m[0]*inv[0] + m[1]*inv[4] + m[2]*inv[8] + m[3]*inv[12];
    if (fabsf(det) < 1e-12f || !isfinite(det))
        return 0;
    det = 1.0f / det;
    for (i = 0; i < 16; i++) {
        inv_out[i / 4][i % 4] = inv[i] * det;
        if (!isfinite(inv_out[i / 4][i % 4]))
            return 0;
    }
    return 1;
}

static int mv_decompose(const float mv[4][4], float T[3], float q[4], float S[3])
{
    float r0[3], r1[3], r2[3], cx[3], det, tr, s, d01, len;
    float R[3][3];
    int i;

    if (fabsf(mv[3][0]) > 1e-4f || fabsf(mv[3][1]) > 1e-4f
            || fabsf(mv[3][2]) > 1e-4f || fabsf(mv[3][3] - 1.0f) > 1e-3f)
        return 0;

    for (i = 0; i < 3; i++) {
        T[i] = mv[i][3];
        r0[i] = mv[i][0];
        r1[i] = mv[i][1];
        r2[i] = mv[i][2];
    }
    S[0] = sqrtf(r0[0]*r0[0] + r0[1]*r0[1] + r0[2]*r0[2]);
    S[1] = sqrtf(r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2]);
    S[2] = sqrtf(r2[0]*r2[0] + r2[1]*r2[1] + r2[2]*r2[2]);
    if (S[0] < 1e-7f || S[1] < 1e-7f || S[2] < 1e-7f)
        return 0;
    for (i = 0; i < 3; i++) {
        r0[i] /= S[0];
        r1[i] /= S[1];
        r2[i] /= S[2];
    }
    cx[0] = r1[1]*r2[2] - r1[2]*r2[1];
    cx[1] = r1[2]*r2[0] - r1[0]*r2[2];
    cx[2] = r1[0]*r2[1] - r1[1]*r2[0];
    det = r0[0]*cx[0] + r0[1]*cx[1] + r0[2]*cx[2];
    if (fabsf(det) < 0.25f)
        return 0;
    if (det < 0.0f) {
        S[0] = -S[0];
        r0[0] = -r0[0]; r0[1] = -r0[1]; r0[2] = -r0[2];
    }
    /* Orthonormalize R gently via Gram-Schmidt */
    d01 = r0[0]*r1[0] + r0[1]*r1[1] + r0[2]*r1[2];
    for (i = 0; i < 3; i++)
        r1[i] -= d01 * r0[i];
    len = sqrtf(r1[0]*r1[0] + r1[1]*r1[1] + r1[2]*r1[2]);
    if (len < 1e-6f)
        return 0;
    for (i = 0; i < 3; i++)
        r1[i] /= len;
    r2[0] = r0[1]*r1[2] - r0[2]*r1[1];
    r2[1] = r0[2]*r1[0] - r0[0]*r1[2];
    r2[2] = r0[0]*r1[1] - r0[1]*r1[0];
    for (i = 0; i < 3; i++) {
        R[i][0] = r0[i];
        R[i][1] = r1[i];
        R[i][2] = r2[i];
    }

    tr = R[0][0] + R[1][1] + R[2][2];
    if (tr > 0.0f) {
        s = sqrtf(tr + 1.0f) * 2.0f;
        q[0] = 0.25f * s;
        q[1] = (R[2][1] - R[1][2]) / s;
        q[2] = (R[0][2] - R[2][0]) / s;
        q[3] = (R[1][0] - R[0][1]) / s;
    } else if (R[0][0] > R[1][1] && R[0][0] > R[2][2]) {
        s = sqrtf(1.0f + R[0][0] - R[1][1] - R[2][2]) * 2.0f;
        q[0] = (R[2][1] - R[1][2]) / s;
        q[1] = 0.25f * s;
        q[2] = (R[0][1] + R[1][0]) / s;
        q[3] = (R[0][2] + R[2][0]) / s;
    } else if (R[1][1] > R[2][2]) {
        s = sqrtf(1.0f + R[1][1] - R[0][0] - R[2][2]) * 2.0f;
        q[0] = (R[0][2] - R[2][0]) / s;
        q[1] = (R[0][1] + R[1][0]) / s;
        q[2] = 0.25f * s;
        q[3] = (R[1][2] + R[2][1]) / s;
    } else {
        s = sqrtf(1.0f + R[2][2] - R[0][0] - R[1][1]) * 2.0f;
        q[0] = (R[1][0] - R[0][1]) / s;
        q[1] = (R[0][2] + R[2][0]) / s;
        q[2] = (R[1][2] + R[2][1]) / s;
        q[3] = 0.25f * s;
    }
    len = sqrtf(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    if (len < 1e-6f)
        return 0;
    for (i = 0; i < 4; i++)
        q[i] /= len;
    return 1;
}

static void quat_slerp(const float a[4], const float b_in[4], float t, float out[4])
{
    float b[4], cosom, len;
    int i;

    cosom = a[0]*b_in[0] + a[1]*b_in[1] + a[2]*b_in[2] + a[3]*b_in[3];
    if (cosom < 0.0f) {
        cosom = -cosom;
        for (i = 0; i < 4; i++) b[i] = -b_in[i];
    } else {
        for (i = 0; i < 4; i++) b[i] = b_in[i];
    }
    if (cosom > 0.9995f) {
        for (i = 0; i < 4; i++)
            out[i] = a[i] + t * (b[i] - a[i]);
    } else {
        float omega = acosf(cosom > 1.0f ? 1.0f : cosom);
        float sinom = sinf(omega);
        float s0 = sinf((1.0f - t) * omega) / sinom;
        float s1 = sinf(t * omega) / sinom;
        for (i = 0; i < 4; i++)
            out[i] = s0 * a[i] + s1 * b[i];
    }
    len = sqrtf(out[0]*out[0] + out[1]*out[1] + out[2]*out[2] + out[3]*out[3]);
    if (len > 1e-8f)
        for (i = 0; i < 4; i++) out[i] /= len;
}

static void mv_compose(const float T[3], const float q[4], const float S[3], float mv[4][4])
{
    float w = q[0], x = q[1], y = q[2], z = q[3];
    float R[3][3];
    int i, j;

    R[0][0] = 1.0f - 2.0f*(y*y + z*z);
    R[0][1] = 2.0f*(x*y - z*w);
    R[0][2] = 2.0f*(x*z + y*w);
    R[1][0] = 2.0f*(x*y + z*w);
    R[1][1] = 1.0f - 2.0f*(x*x + z*z);
    R[1][2] = 2.0f*(y*z - x*w);
    R[2][0] = 2.0f*(x*z - y*w);
    R[2][1] = 2.0f*(y*z + x*w);
    R[2][2] = 1.0f - 2.0f*(x*x + y*y);

    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++)
            mv[i][j] = R[i][j] * S[j];
        mv[i][3] = T[i];
    }
    mv[3][0] = mv[3][1] = mv[3][2] = 0.0f;
    mv[3][3] = 1.0f;
}

static int mat4_is_identity(const float M[4][4])
{
    int i, j;
    for (i = 0; i < 4; i++) {
        for (j = 0; j < 4; j++) {
            float want = (i == j) ? 1.0f : 0.0f;
            if (fabsf(M[i][j] - want) > 1e-4f)
                return 0;
        }
    }
    return 1;
}

static void mat4_transform_pt(const float M[4][4], const float p[3], float out[3])
{
    int i;
    for (i = 0; i < 3; i++)
        out[i] = M[i][0]*p[0] + M[i][1]*p[1] + M[i][2]*p[2] + M[i][3];
}

static int is_clean_proj_vp(const float P[4][4])
{
    float p00 = fabsf(P[0][0]), p11 = fabsf(P[1][1]), p32 = fabsf(P[3][2]);
    float p2mag = fabsf(P[2][2]) + fabsf(P[2][3]) + 1.0f;
    if (p00 < 1.0f || p11 < 1.0f || p32 < 0.1f)
        return 0;
    if (fabsf(P[3][0]) + fabsf(P[3][1]) + fabsf(P[3][3]) > 1e-2f * p32)
        return 0;
    if (fabsf(P[0][1]) + fabsf(P[0][3]) > 1e-2f * p00)
        return 0;
    if (fabsf(P[1][0]) + fabsf(P[1][3]) > 1e-2f * p11)
        return 0;
    if (fabsf(P[2][0]) + fabsf(P[2][1]) > 1e-2f * p2mag)
        return 0;
    return 1;
}


/* ---- Matching (window thread) --------------------------------------------
 *
 * Everything from here to the replay runs on the thread that shows frames, on
 * recorded frames it has pinned: the game's thread only copies its draws. */

/* Keys, centroids and transforms of a frame's fixed-function draws. */
static uint64_t hash_words(uint64_t h, const void *data, size_t bytes)
{
    const uint8_t *p = (const uint8_t *)data;
    uint64_t v;
    for (; bytes >= 8; bytes -= 8, p += 8) {
        memcpy(&v, p, 8);
        h = (h ^ v) * 0x9FB21C651E98DF25ull;
        h ^= h >> 32;
    }
    return fnv1a_bytes(h, p, bytes);
}

static void rec_analyze_ffp(const RecFrame *rf, RecCmd *cmd)
{
    const FfpConsts *fc = &rf->ffp_data[cmd->ffp_idx];
    const Nv2aFfpVertex *v = (const Nv2aFfpVertex *)(rf->vb_data + cmd->vb_off);
    float mv_inv[4][4];
    uint32_t i;

    cmd->topo_key = hash_words(cmd->mat_key, rf->ib_data + cmd->ib_off,
                               (size_t)cmd->ib_count * sizeof(uint32_t));
    cmd->exact_key = hash_words(cmd->topo_key, v, cmd->vb_bytes);

    if (cmd->vtx_count > 0) {
        uint32_t step = cmd->vtx_count > 16u ? cmd->vtx_count / 16u : 1u, cnt = 0;
        float c[3] = { 0.0f, 0.0f, 0.0f };
        for (i = 0; i < cmd->vtx_count; i += step, cnt++) {
            c[0] += v[i].pos[0];
            c[1] += v[i].pos[1];
            c[2] += v[i].pos[2];
        }
        for (i = 0; i < 3; i++)
            cmd->centroid_local[i] = c[i] / (float)cnt;
    }

    memcpy(cmd->mv_eff, fc->mv, sizeof cmd->mv_eff);
    cmd->mv_is_identity = mat4_is_identity(fc->mv);
    cmd->lighting_on = (fc->flags[0] & 1u) != 0u;
    cmd->mv_ok = mv_decompose(fc->mv, cmd->mv_T, cmd->mv_q, cmd->mv_S);
    if (mat4_invert(fc->mv, mv_inv)) {
        float mv_inv_t[4][4], err_raw = 0.0f, err_tr = 0.0f;
        int r, c;
        mat4_mul(fc->composite, mv_inv, cmd->proj_vp);
        cmd->proj_ok = 1;
        cmd->is_3d = (fabsf(cmd->proj_vp[3][0]) + fabsf(cmd->proj_vp[3][1])
                      + fabsf(cmd->proj_vp[3][2])) > 1e-4f;
        mat4_transpose(mv_inv, mv_inv_t);
        for (r = 0; r < 3; r++) {
            for (c = 0; c < 3; c++) {
                err_raw += fabsf(fc->inv_mv[r][c] - mv_inv[r][c]);
                err_tr  += fabsf(fc->inv_mv[r][c] - mv_inv_t[r][c]);
            }
        }
        cmd->inv_mv_transposed = (err_tr <= err_raw) ? 1 : 0;
    } else {
        cmd->proj_ok = 0;
        cmd->is_3d = (fabsf(fc->composite[3][0]) + fabsf(fc->composite[3][1])
                      + fabsf(fc->composite[3][2])) > 1e-4f;
    }
    mat4_transform_pt(cmd->mv_eff, cmd->centroid_local, cmd->centroid_eye);
}

/* World particles.
 *
 * PSO projects these itself and draws each as a quad of screen-space
 * (D3DFVF_XYZRHW) vertices with rhw 1, through a vertex program. z is the real
 * projected depth, for the depth test, so with the frame's projection each
 * vertex goes back to where it was in front of the camera. The HUD is drawn the
 * same way but at fixed depths well under PARTICLE_MIN_Z, which in the world is
 * only a few units from the camera. */
#define PARTICLE_STRIDE  160u       /* ten float4 attributes: position, -, diffuse, ... */
#define PARTICLE_COLOR   2
#define PARTICLE_TC0     6
#define PARTICLE_MIN_Z   0.93f
#define PARTICLE_MAX     512

static const float *particle_vtx(const RecFrame *rf, const RecCmd *c, uint32_t v)
{
    return (const float *)(rf->vb_data + c->vb_off + (size_t)v * c->vtx_stride);
}

/* Eye-space point of a screen-space vertex, and back. The projection takes eye
 * space to surface pixels; depth comes out in z-buffer units (k.vp[2] is one
 * over the largest). */
static int particle_unproject(const float P[4][4], float zs, const float *v, float out[3])
{
    float a = P[2][2] * zs, b = P[2][3] * zs, c = P[3][2];
    float d = v[2] * c - a, w;

    if (fabsf(d) < 1e-9f)
        return 0;
    out[2] = b / d;
    w = c * out[2];
    if (!(w > 0.01f) || !isfinite(w))
        return 0;
    out[0] = (v[0] * w - P[0][2] * out[2] - P[0][3]) / P[0][0];
    out[1] = (v[1] * w - P[1][2] * out[2] - P[1][3]) / P[1][1];
    return 1;
}

static int particle_project(const float P[4][4], float zs, const float e[3], float out[3])
{
    float w = P[3][2] * e[2];
    if (!(w > 0.01f))
        return 0;
    out[0] = (P[0][0] * e[0] + P[0][2] * e[2] + P[0][3]) / w;
    out[1] = (P[1][1] * e[1] + P[1][2] * e[2] + P[1][3]) / w;
    out[2] = (P[2][2] * e[2] + P[2][3]) * zs / w;
    return out[2] <= 1.0f;
}

static void rec_analyze_particle(const RecFrame *rf, RecCmd *c)
{
    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, e[3];
    uint32_t i, j;

    if (!rf->has_proj_vp || !c->blend || !c->ztest || c->zwrite
            || c->vtx_stride != PARTICLE_STRIDE || c->vtx_count < 3 || c->vtx_count > 64)
        return;
    for (i = 0; i < c->vtx_count; i++) {
        const float *v = particle_vtx(rf, c, i);
        if (v[3] != 1.0f || v[2] < PARTICLE_MIN_Z || v[2] >= 1.0f
                || !particle_unproject(rf->proj_vp, c->ds.k.vp[2], v, e))
            return;
        for (j = 0; j < 3; j++) {
            if (e[j] < lo[j]) lo[j] = e[j];
            if (e[j] > hi[j]) hi[j] = e[j];
        }
    }
    for (j = 0; j < 3; j++)
        c->centroid_eye[j] = 0.5f * (lo[j] + hi[j]);
    c->size = 0.5f * sqrtf((hi[0]-lo[0])*(hi[0]-lo[0]) + (hi[1]-lo[1])*(hi[1]-lo[1])
                           + (hi[2]-lo[2])*(hi[2]-lo[2]));
    c->particle = 1;
}

/* Marks the 3D draws that have a view of their own: a smaller part of the
 * picture than the world's, seen by another camera. The minimap is one, 2000
 * units from its camera: moved with the world's, it swung about its window. */
static void rec_mark_views(RecFrame *rf)
{
    const RecCmd *world = NULL;
    long long area, best = 0;
    size_t i;

    for (i = 0; i < rf->cmd_count; i++) {
        const RecCmd *c = &rf->cmds[i];
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != rf->fb_va)
            continue;
        area = (long long)(c->view[2] - c->view[0]) * (c->view[3] - c->view[1]);
        if (area > best) {
            best = area;
            world = c;
        }
    }
    for (i = 0; world && i < rf->cmd_count; i++) {
        RecCmd *c = &rf->cmds[i];
        if (c->kind == REC_FFP)
            c->own_view = memcmp(c->view, world->view, sizeof c->view) != 0;
    }
}

static void rec_finalize_frame(RecFrame *rf)
{
    size_t i;
    int found = 0;

    rec_mark_views(rf);

    rf->has_proj_vp = 0;
    rf->stat_stale_mv = 0;
    for (i = 0; i < rf->cmd_count; i++) {
        const RecCmd *c = &rf->cmds[i];
        if (c->kind != REC_FFP || c->color_va != rf->fb_va || c->pitch != rf->pitch || c->own_view)
            continue;
        if (c->proj_ok && is_clean_proj_vp(c->proj_vp)) {
            if (!found || c->lighting_on) {
                memcpy(rf->proj_vp, c->proj_vp, sizeof rf->proj_vp);
                found = 1;
                if (c->lighting_on)
                    break;
            }
        }
    }
    if (found) {
        rf->has_proj_vp = 1;
        memcpy(s_last_proj_vp, rf->proj_vp, sizeof s_last_proj_vp);
        s_last_proj_w = rf->w;
        s_last_proj_h = rf->h;
        s_last_proj_ok = 1;
    } else if (s_last_proj_ok && s_last_proj_w == rf->w && s_last_proj_h == rf->h) {
        memcpy(rf->proj_vp, s_last_proj_vp, sizeof rf->proj_vp);
        rf->has_proj_vp = 1;
    }

    if (!rf->has_proj_vp || !mat4_invert(rf->proj_vp, rf->proj_vp_inv))
        return;

    for (i = 0; i < rf->cmd_count; i++) {
        RecCmd *c = &rf->cmds[i];
        const FfpConsts *fc;
        float MV_true[4][4], T[3], q[4], S[3];
        if (c->kind != REC_FFP || c->color_va != rf->fb_va || c->pitch != rf->pitch || c->own_view)
            continue;
        if (c->proj_ok && is_clean_proj_vp(c->proj_vp))
            continue;
        fc = &rf->ffp_data[c->ffp_idx];
        if ((fabsf(fc->composite[3][0]) + fabsf(fc->composite[3][1])
                + fabsf(fc->composite[3][2])) <= 1e-4f)
            continue;
        mat4_mul(rf->proj_vp_inv, fc->composite, MV_true);
        if (!mv_decompose(MV_true, T, q, S))
            continue;
        memcpy(c->mv_eff, MV_true, sizeof c->mv_eff);
        memcpy(c->mv_T, T, sizeof T);
        memcpy(c->mv_q, q, sizeof q);
        memcpy(c->mv_S, S, sizeof S);
        c->mv_ok = 1;
        memcpy(c->proj_vp, rf->proj_vp, sizeof c->proj_vp);
        c->proj_ok = 1;
        c->mv_from_composite = 1;
        c->mv_is_identity = mat4_is_identity(MV_true);
        mat4_transform_pt(MV_true, c->centroid_local, c->centroid_eye);
        if (!c->is_3d) {
            c->is_3d = 1;
            rf->ffp_3d_count++;
        }
        rf->stat_stale_mv++;
    }
}

static int rec_pair_cut_guard(const RecFrame *curr, const RecCmd *p, const RecCmd *c)
{
    int i, j;
    if (p->mv_ok && c->mv_ok) {
        float cT[3], cq[4], cS[3];
        const float *cq_use = c->mv_q, *cS_use = c->mv_S;
        float M1_in_0[4][4];
        if (curr->cam_ok && !c->own_view && !p->mv_is_identity && !c->mv_is_identity) {
            mat4_mul(curr->cam_dv_inv, c->mv_eff, M1_in_0);
            if (mv_decompose(M1_in_0, cT, cq, cS)) {
                cq_use = cq;
                cS_use = cS;
            }
        }
        {
            float dotq = fabsf(p->mv_q[0]*cq_use[0] + p->mv_q[1]*cq_use[1]
                               + p->mv_q[2]*cq_use[2] + p->mv_q[3]*cq_use[3]);
            if (dotq < 0.793f) /* > ~75 deg local rotation between adjacent 30fps frames */
                return 1;
        }
        if ((p->mv_S[0] < 0.0f) != (cS_use[0] < 0.0f))
            return 1;
        for (i = 0; i < 3; i++) {
            float sa = fabsf(p->mv_S[i]), sb = fabsf(cS_use[i]);
            if (sa > 1e-5f && sb > 1e-5f && (sa > sb * 3.0f || sb > sa * 3.0f))
                return 1;
        }
    }
    if (p->proj_ok && c->proj_ok) {
        float diff = 0.0f, mag = 1.0f;
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                float d = fabsf(c->proj_vp[i][j] - p->proj_vp[i][j]);
                float a = fabsf(c->proj_vp[i][j]);
                if (i == 0 && j == 3) continue; /* ignore small stereo/viewport jitter */
                if (i == 1 && j == 3) continue;
                diff += d;
                mag += a;
            }
        }
        if (diff > mag * 0.25f)
            return 1;
    }
    return 0;
}

static void rec_estimate_camera_delta(const RecFrame *prev, RecFrame *curr)
{
    size_t cands[64], nc = 0, i, k, m;
    uint32_t best_inliers = 0, best_vtx = 0;
    float best_dv[4][4], inv_best[4][4], dS[3];

    curr->cam_ok = 0;
    curr->cam_inliers = 0;

    for (i = 0; i < curr->cmd_count && nc < 64u; i++) {
        const RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        if (c->match_idx < 0 || c->kind != REC_FFP || !c->is_3d || !c->mv_ok || c->mv_is_identity || c->own_view)
            continue;
        p = &prev->cmds[c->match_idx];
        if (!p->mv_ok || p->mv_is_identity)
            continue;
        cands[nc++] = i;
    }
    if (!nc)
        return;

    for (k = 0; k < nc; k++) {
        const RecCmd *ck = &curr->cmds[cands[k]];
        const RecCmd *pk = &prev->cmds[ck->match_idx];
        float pk_inv[4][4], dv[4][4], T[3], q[4], S[3];
        uint32_t inliers = 0, vtx_sum = 0;

        if (!mat4_invert(pk->mv_eff, pk_inv))
            continue;
        mat4_mul(ck->mv_eff, pk_inv, dv);
        if (!mv_decompose(dv, T, q, S))
            continue;
        if (S[0] < 0.97f || S[0] > 1.03f || S[1] < 0.97f || S[1] > 1.03f
                || S[2] < 0.97f || S[2] > 1.03f)
            continue;

        for (m = 0; m < nc; m++) {
            const RecCmd *cm = &curr->cmds[cands[m]];
            const RecCmd *pm = &prev->cmds[cm->match_idx];
            float pred[4][4], tol_t;
            int r, col, ok = 1;

            mat4_mul(dv, pm->mv_eff, pred);
            for (r = 0; r < 3 && ok; r++) {
                for (col = 0; col < 3; col++) {
                    if (fabsf(pred[r][col] - cm->mv_eff[r][col]) >= 0.02f) {
                        ok = 0;
                        break;
                    }
                }
            }
            if (!ok) continue;
            tol_t = 0.1f + 0.01f * (fabsf(cm->mv_T[0]) + fabsf(cm->mv_T[1]) + fabsf(cm->mv_T[2]));
            for (r = 0; r < 3; r++) {
                if (fabsf(pred[r][3] - cm->mv_T[r]) >= tol_t) {
                    ok = 0;
                    break;
                }
            }
            if (ok) {
                inliers++;
                vtx_sum += cm->vtx_count;
            }
        }
        if (inliers > best_inliers || (inliers == best_inliers && vtx_sum > best_vtx)) {
            best_inliers = inliers;
            best_vtx = vtx_sum;
            memcpy(best_dv, dv, sizeof best_dv);
        }
    }

    if (!(best_inliers >= 2u || (best_inliers == 1u && nc == 1u && best_vtx >= 16u)))
        return;
    if (!mat4_invert(best_dv, inv_best))
        return;
    if (!mv_decompose(inv_best, curr->cam_T, curr->cam_q, dS))
        return;
    if (dS[0] < 0.97f || dS[0] > 1.03f || dS[1] < 0.97f || dS[1] > 1.03f
            || dS[2] < 0.97f || dS[2] > 1.03f)
        return;

    memcpy(curr->cam_dv, best_dv, sizeof curr->cam_dv);
    memcpy(curr->cam_dv_inv, inv_best, sizeof curr->cam_dv_inv);
    curr->cam_ok = 1;
    curr->cam_inliers = best_inliers;
}

static void rec_match_rebuild_hash(const RecFrame *prev, size_t ht_cap, int pass)
{
    size_t np = prev->cmd_count, mask = ht_cap - 1u, i;
    memset(s_match_head, -1, ht_cap * sizeof *s_match_head);
    for (i = 0; i < np; i++) {
        const RecCmd *p = &prev->cmds[i];
        uint64_t key;
        size_t bkt;
        s_match_next[i] = -1;
        if (s_match_used[i] || p->kind != REC_FFP || !p->is_3d || p->color_va != prev->fb_va)
            continue;
        key = (pass == 0) ? p->exact_key : p->topo_key;
        bkt = (size_t)(key ^ (key >> 32)) & mask;
        s_match_next[i] = s_match_head[bkt];
        s_match_head[bkt] = (int)i;
    }
}

/* RECOMP_INTERP_DUMP=<file>: while the file exists, every recorded frame's
 * draws and how they were matched go to <file>.txt and, if the file isn't
 * empty, each in-between frame to <file>_<frame>_<t>.bmp. */
static const char *interp_dump(void)
{
    static const char *path = (const char *)-1;
    if (path == (const char *)-1)
        path = getenv("RECOMP_INTERP_DUMP");
    if (path && *path) {
        FILE *f = fopen(path, "rb");
        if (f) {
            fclose(f);
            return path;
        }
    }
    return NULL;
}

static void interp_dump_draws(const RecFrame *rf)
{
    const char *path = interp_dump();
    char name[512];
    size_t i;
    uint32_t j;
    FILE *f;

    if (!path)
        return;
    snprintf(name, sizeof name, "%s.txt", path);
    f = fopen(name, "a");
    if (!f)
        return;
    fprintf(f, "FRAME %u ms %.2f cam %d inl %u T %.3f %.3f %.3f q %.5f cut %d\n", s_frame, now_ms(),
            rf->cam_ok, rf->cam_inliers, rf->cam_T[0], rf->cam_T[1], rf->cam_T[2], rf->cam_q[0],
            rf->scene_cut);
    for (i = 0; i < rf->cmd_count; i++) {
        const RecCmd *c = &rf->cmds[i];
        fprintf(f, "%d k%d fb%d v%u i%u bl%d zw%d zt%d srv %p", (int)i, c->kind, c->color_va == rf->fb_va,
                c->vtx_count, c->ib_count, c->blend, c->zwrite, c->ztest,
                (void *)(c->ds.v2[0] ? c->ds.v2[0] : c->ds.vc[0]));
        if (c->kind == REC_FFP) {
            fprintf(f, " 3d%d m%d vl%d ok%d id%d st%d topo %08x ex %08x eye %.2f %.2f %.2f T %.2f %.2f %.2f S %.3f %.3f %.3f",
                    c->is_3d, c->match_idx, c->match_vlerp, c->mv_ok, c->mv_is_identity,
                    c->mv_from_composite, (uint32_t)c->topo_key, (uint32_t)c->exact_key,
                    c->centroid_eye[0], c->centroid_eye[1], c->centroid_eye[2],
                    c->mv_T[0], c->mv_T[1], c->mv_T[2], c->mv_S[0], c->mv_S[1], c->mv_S[2]);
            fprintf(f, " q %.4f %.4f %.4f %.4f", c->mv_q[0], c->mv_q[1], c->mv_q[2], c->mv_q[3]);
            fprintf(f, " view %d %d %d %d own%d eye%d", c->view[0], c->view[1], c->view[2], c->view[3],
                    c->own_view, c->match_eye);
            if (c->blend || c->vtx_count <= 8) {
                const Nv2aFfpVertex *v = (const Nv2aFfpVertex *)(rf->vb_data + c->vb_off);
                for (j = 0; j < c->vtx_count && j < 4; j++)
                    fprintf(f, " | %.2f %.2f %.2f uv %.3f %.3f a %.2f", v[j].pos[0], v[j].pos[1],
                            v[j].pos[2], v[j].tc[0][0], v[j].tc[0][1], v[j].col[3]);
            }
        }
        if (c->kind == REC_PROG) {
            const float *v = (const float *)(rf->vb_data + c->vb_off);
            uint32_t n = c->vtx_stride / 16u, a;
            fprintf(f, " vs %p bs %p ps %p pt%d pm%d eye %.2f %.2f %.2f", (void *)c->ds.pipe, (void *)0,
                    (void *)0, c->particle, c->match_idx, c->centroid_eye[0], c->centroid_eye[1],
                    c->centroid_eye[2]);
            for (j = 0; j < c->vtx_count && j < 4; j++) {
                fprintf(f, " |");
                for (a = 0; a < n; a++)
                    fprintf(f, " [%.3f %.3f %.5f %.5f]", v[(j * n + a) * 4], v[(j * n + a) * 4 + 1],
                            v[(j * n + a) * 4 + 2], v[(j * n + a) * 4 + 3]);
            }
        }
        fputc('\n', f);
    }
    fclose(f);
}

/* Where a draw of the previous frame should be now: carried by the camera and
 * by its own motion between the two frames before. */
static void rec_predict(const RecFrame *curr, const RecCmd *p, int use_vel, float out[3])
{
    float q[3];
    int i;
    for (i = 0; i < 3; i++)
        q[i] = p->centroid_eye[i] + (use_vel && p->has_vel ? p->vel[i] : 0.0f);
    if (curr->cam_ok && !p->own_view)
        mat4_transform_pt(curr->cam_dv, q, out);
    else
        memcpy(out, q, sizeof q);
}

static float dist3(const float a[3], const float b[3])
{
    float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return sqrtf(x*x + y*y + z*z);
}

static void rec_set_match(const RecFrame *prev, RecFrame *curr, RecCmd *c, int pi, int vlerp)
{
    const RecCmd *p = &prev->cmds[pi];
    float was[3];
    int i;

    s_match_used[pi] = 1;
    c->match_idx = pi;
    c->match_vlerp = vlerp;
    rec_predict(curr, p, 0, was);
    for (i = 0; i < 3; i++)
        c->vel[i] = c->centroid_eye[i] - was[i];
    c->has_vel = 1;
}

/* Standing still in the world: where the camera's move alone puts it. */
static int rec_is_still(const RecFrame *curr, const RecCmd *p, const RecCmd *c)
{
    float pred[4][4], tol;
    int r, k;

    if (!p->mv_ok || !c->mv_ok)
        return 0;
    if (curr->cam_ok && !p->own_view)
        mat4_mul(curr->cam_dv, p->mv_eff, pred);
    else
        memcpy(pred, p->mv_eff, sizeof pred);
    tol = 0.05f + 0.001f * (fabsf(c->mv_T[0]) + fabsf(c->mv_T[1]) + fabsf(c->mv_T[2]));
    for (r = 0; r < 3; r++) {
        if (fabsf(pred[r][3] - c->mv_T[r]) > tol)
            return 0;
        for (k = 0; k < 3; k++)
            if (fabsf(pred[r][k] - c->mv_eff[r][k]) > 0.01f * fabsf(c->mv_S[k]) + 1e-4f)
                return 0;
    }
    return 1;
}

typedef struct { float cost; int c, p; } RecPair;
static RecPair *s_pairs;
static size_t   s_pair_cap;

static int rec_pair_cmp(const void *a, const void *b)
{
    float x = ((const RecPair *)a)->cost, y = ((const RecPair *)b)->cost;
    return x < y ? -1 : x > y;
}

static size_t rec_bucket(uint64_t key, size_t mask)
{
    return (size_t)(key ^ (key >> 32)) & mask;
}

/* Match identical draws (by exact geometry, then by topology).
 *
 * Forests and corridors are the same few models many times over, and when the
 * camera turns some come into view that the last frame didn't draw. Taking the
 * nearest free one for each draw in turn let such a newcomer take its
 * neighbour's, which then took the next one's: they slid from one place to
 * another for a frame. So what stands still is settled first, and what is left
 * is matched cheapest pair first and only within reach; anything else is new,
 * and only moves with the camera. */
static void rec_match_still(const RecFrame *prev, RecFrame *curr, size_t ht_cap)
{
    size_t i, nc = curr->cmd_count;

    rec_match_rebuild_hash(prev, ht_cap, 0);
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        int pi, best = -1;
        long long best_d = 0;
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va || c->match_idx >= 0)
            continue;
        for (pi = s_match_head[rec_bucket(c->exact_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            long long d = llabs((long long)pi - (long long)i);
            if (s_match_used[pi] || p->exact_key != c->exact_key || !p->proj_ok || !c->proj_ok
                    || (best >= 0 && d >= best_d) || !rec_is_still(curr, p, c))
                continue;
            best = pi;
            best_d = d;
        }
        if (best >= 0)
            rec_set_match(prev, curr, c, best, 0);
    }
}

/* How far c is from where p was heading; NAN when out of reach. */
static float rec_mover_dist(const RecFrame *curr, const RecCmd *p, const RecCmd *c)
{
    float pred[3], cost, gate;

    rec_predict(curr, p, 1, pred);
    cost = dist3(pred, c->centroid_eye);
    gate = p->has_vel ? 10.0f + 0.75f * sqrtf(p->vel[0]*p->vel[0] + p->vel[1]*p->vel[1]
                                              + p->vel[2]*p->vel[2])
                      : 40.0f;
    return cost <= gate ? cost : NAN;
}

/* A model draws its parts in the same order every frame. Matching a turning
 * character's skinned parts by distance alone swapped look-alikes: her hair is
 * thirty strips under one transform, and a strip often ended nearer its
 * neighbour's last place than its own, so the vertex blend stretched one strip
 * into another and opened holes the face showed through. So each draw first
 * gets the one at the same place in the order, counted from the last draw
 * matched before it, if it has the same shape and is in reach. */
static void rec_match_order(const RecFrame *prev, RecFrame *curr)
{
    size_t i, nc = curr->cmd_count, np = prev->cmd_count;
    long long off = 0;

    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        long long pi = (long long)i + off;
        if (c->match_idx >= 0) {
            off = (long long)c->match_idx - (long long)i;
            continue;
        }
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va || pi < 0 || pi >= (long long)np
                || s_match_used[pi])
            continue;
        p = &prev->cmds[pi];
        if (p->kind != REC_FFP || p->topo_key != c->topo_key || p->vtx_count != c->vtx_count
                || p->ib_count != c->ib_count || isnan(rec_mover_dist(curr, p, c)))
            continue;
        rec_set_match(prev, curr, c, (int)pi, 1);
    }
}

static void rec_match_movers(const RecFrame *prev, RecFrame *curr, size_t ht_cap, int pass)
{
    size_t i, n = 0, nc = curr->cmd_count;

    rec_match_rebuild_hash(prev, ht_cap, pass);
    for (i = 0; i < nc; i++) {
        const RecCmd *c = &curr->cmds[i];
        uint64_t key = pass ? c->topo_key : c->exact_key;
        int pi;
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va || c->match_idx >= 0)
            continue;
        for (pi = s_match_head[rec_bucket(key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            float cost;
            if (s_match_used[pi] || (pass ? p->topo_key : p->exact_key) != key
                    || p->vtx_count != c->vtx_count || p->ib_count != c->ib_count)
                continue;
            cost = rec_mover_dist(curr, p, c);
            if (isnan(cost))
                continue;
            if (p->mv_ok && c->mv_ok && !c->mv_is_identity) {
                /* parts in one place, told apart by how they are turned */
                float M[4][4], T[3], q[4], S[3], dot = 0.0f;
                int k;
                if (curr->cam_ok && !p->own_view)
                    mat4_mul(curr->cam_dv, p->mv_eff, M);
                else
                    memcpy(M, p->mv_eff, sizeof M);
                if (mv_decompose(M, T, q, S)) {
                    for (k = 0; k < 4; k++)
                        dot += q[k] * c->mv_q[k];
                    cost += 20.0f * (1.0f - fabsf(dot));
                }
            }
            cost += 1e-3f * (float)llabs((long long)pi - (long long)i);
            if (n == s_pair_cap) {
                size_t ncap = s_pair_cap ? s_pair_cap * 2 : 4096;
                RecPair *np = (RecPair *)realloc(s_pairs, ncap * sizeof *np);
                if (!np)
                    break;
                s_pairs = np;
                s_pair_cap = ncap;
            }
            s_pairs[n].cost = cost;
            s_pairs[n].c = (int)i;
            s_pairs[n++].p = pi;
        }
    }
    if (n)
        qsort(s_pairs, n, sizeof *s_pairs, rec_pair_cmp);
    for (i = 0; i < n; i++) {
        RecCmd *c = &curr->cmds[s_pairs[i].c];
        const RecCmd *p = &prev->cmds[s_pairs[i].p];
        if (c->match_idx >= 0 || s_match_used[s_pairs[i].p])
            continue;
        rec_set_match(prev, curr, c, s_pairs[i].p,
                      pass == 1 || !p->mv_ok || !c->mv_ok || !p->proj_ok || !c->proj_ok);
    }
}

/* The cell of a flipbook texture a particle shows: -1 for a whole texture. */
static int particle_cell(const RecFrame *rf, const RecCmd *c)
{
    float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f;
    uint32_t i;
    int cols;
    for (i = 0; i < c->vtx_count; i++) {
        const float *t = particle_vtx(rf, c, i) + PARTICLE_TC0 * 4;
        if (t[0] < u0) u0 = t[0];
        if (t[0] > u1) u1 = t[0];
        if (t[1] < v0) v0 = t[1];
        if (t[1] > v1) v1 = t[1];
    }
    if (u1 - u0 > 0.51f || v1 - v0 > 0.51f || u1 - u0 < 0.02f || v1 - v0 < 0.02f)
        return -1;
    cols = (int)lrintf(1.0f / (u1 - u0));
    return (int)lrintf(v0 / (v1 - v0)) * cols + (int)lrintf(u0 / (u1 - u0));
}

/* Cost of p having become c, 1 at the edge of what is plausible; more: not it. */
static float particle_cost(const RecFrame *curr, const RecCmd *p, const RecCmd *c, int cp, int cc)
{
    float pred[3], size = p->size > c->size ? p->size : c->size, gate, cost, r;

    rec_predict(curr, p, 1, pred);
    gate = 4.0f + 0.75f * size;
    if (p->has_vel)
        gate += 0.5f * sqrtf(p->vel[0]*p->vel[0] + p->vel[1]*p->vel[1] + p->vel[2]*p->vel[2]);
    else
        gate *= 2.0f;
    cost = dist3(pred, c->centroid_eye) / gate;
    if (!(cost <= 1.0f))
        return 10.0f;
    r = (p->size + 0.01f) / (c->size + 0.01f);
    if (r < 1.0f) r = 1.0f / r;
    if (r > 3.0f)
        return 10.0f;
    cost += 0.3f * (r - 1.0f);
    /* The flipbook plays on: the same cell or the next. */
    if (cp >= 0 && cc >= 0 && cc != cp && cc != cp + 1)
        cost += 0.5f;
    return cost;
}

/* Match particles. An emitter draws its particles in a fixed order, dropping
 * the dead and adding the new at an end, so each texture's are lined up as two
 * sequences, keeping the order (the cheapest alignment, by dynamic
 * programming): nearest-first would pair a steady stream with its neighbours
 * and have it crawl, stand still or run backwards. */
static void rec_match_particles(const RecFrame *prev, RecFrame *curr)
{
    static float   s_row[2][PARTICLE_MAX + 1];
    static uint8_t s_step[(PARTICLE_MAX + 1) * (PARTICLE_MAX + 1)];
    static int     pl[PARTICLE_MAX], cl[PARTICLE_MAX], pcell[PARTICLE_MAX], ccell[PARTICLE_MAX];
    const float skip = 0.6f;
    size_t i, k;

    for (i = 0; i < curr->cmd_count; i++)
        curr->cmds[i].grouped = 0;
    for (i = 0; i < curr->cmd_count; i++) {
        const RecCmd *g = &curr->cmds[i];
        int n = 0, m = 0, a, b;

        if (!g->particle || g->grouped || g->color_va != curr->fb_va)
            continue;
#define SAME_EMITTER(x) ((x)->particle && (x)->ds.v2[0] == g->ds.v2[0] && (x)->ds.pipe == g->ds.pipe \
                         && (x)->vtx_count == g->vtx_count)
        for (k = i; k < curr->cmd_count; k++) {
            RecCmd *c = &curr->cmds[k];
            if (k > i ? !SAME_EMITTER(c) || c->grouped || c->color_va != curr->fb_va : 0)
                continue;
            c->grouped = 1;
            if (m < PARTICLE_MAX) {
                ccell[m] = particle_cell(curr, c);
                cl[m++] = (int)k;
            }
        }
        for (k = 0; k < prev->cmd_count; k++) {
            const RecCmd *p = &prev->cmds[k];
            if (n < PARTICLE_MAX && SAME_EMITTER(p) && p->color_va == prev->fb_va) {
                pcell[n] = particle_cell(prev, p);
                pl[n++] = (int)k;
            }
        }
#undef SAME_EMITTER
        if (!n)
            continue;
        for (b = 0; b <= m; b++) {
            s_row[0][b] = skip * (float)b;
            s_step[b] = 2;
        }
        for (a = 1; a <= n; a++) {
            float *was = s_row[(a - 1) & 1], *now = s_row[a & 1];
            uint8_t *st = &s_step[(size_t)a * (PARTICLE_MAX + 1)];
            now[0] = skip * (float)a;
            st[0] = 1;
            for (b = 1; b <= m; b++) {
                float both = was[b - 1] + particle_cost(curr, &prev->cmds[pl[a - 1]],
                                                        &curr->cmds[cl[b - 1]],
                                                        pcell[a - 1], ccell[b - 1]);
                float died = was[b] + skip, born = now[b - 1] + skip;
                if (both <= died && both <= born) { now[b] = both; st[b] = 0; }
                else if (died <= born)            { now[b] = died; st[b] = 1; }
                else                              { now[b] = born; st[b] = 2; }
            }
        }
        for (a = n, b = m; a > 0 || b > 0;) {
            uint8_t s = s_step[(size_t)a * (PARTICLE_MAX + 1) + (size_t)b];
            if (s == 0) {
                a--; b--;
                rec_set_match(prev, curr, &curr->cmds[cl[b]], pl[a], 1);
            } else if (s == 1) {
                a--;
            } else {
                b--;
            }
        }
    }
}

/* Effects that loop. A transporter's rings rise, each to where the next one
 * started, and then all start over: what one sees is each ring going on as the
 * next one, a new one at the bottom and the top one gone. Matched with
 * themselves, they slid back down between the two frames. So a draw thrown back
 * against its own motion is matched with the look-alike that was heading for
 * its place, and is new if there is none and another took its old self. */
static void rec_match_loops(const RecFrame *prev, RecFrame *curr, size_t ht_cap)
{
    size_t i, k, n = 0, nc = curr->cmd_count;

    if (!curr->cam_ok)
        return;
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        float dot = 0.0f, was = 0.0f, now = 0.0f;
        c->loop_from = -1;
        if (c->kind != REC_FFP || !c->blend || !c->is_3d || c->match_idx < 0 || !c->mv_ok || c->own_view)
            continue;
        p = &prev->cmds[c->match_idx];
        if (!p->has_vel || !c->has_vel)
            continue;
        for (k = 0; k < 3; k++) {
            dot += c->vel[k] * p->vel[k];
            was += p->vel[k] * p->vel[k];
            now += c->vel[k] * c->vel[k];
        }
        if (dot >= 0.0f || now < 4.0f * was + 0.01f)
            continue;
        s_match_used[c->match_idx] = 0;
        c->loop_from = c->match_idx;
        c->match_idx = -1;
        n++;
    }
    if (!n)
        return;
    rec_match_rebuild_hash(prev, ht_cap, 1);
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        float best_d = 0.0f;
        int pi, best = -1;
        if (c->loop_from < 0)
            continue;
        for (pi = s_match_head[rec_bucket(c->topo_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            float pred[3], d;
            if (s_match_used[pi] || pi == c->loop_from || p->topo_key != c->topo_key || !p->has_vel
                    || !p->mv_ok || !p->proj_ok || !c->proj_ok)
                continue;
            rec_predict(curr, p, 1, pred);
            d = dist3(pred, c->centroid_eye);
            if (d > 0.25f + 0.75f * sqrtf(p->vel[0]*p->vel[0] + p->vel[1]*p->vel[1] + p->vel[2]*p->vel[2])
                    || (best >= 0 && d >= best_d))
                continue;
            best = pi;
            best_d = d;
        }
        if (best >= 0)
            rec_set_match(prev, curr, c, best, 0);
    }
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        if (c->loop_from < 0 || c->match_idx >= 0)
            continue;
        if (s_match_used[c->loop_from]) {
            c->match_vlerp = 0;
            c->has_vel = 0;
        } else {
            s_match_used[c->loop_from] = 1;
            c->match_idx = c->loop_from;
        }
    }
}

#define SHAPE_MAX_VERTS 64

/* Puts c's corners and p's (carried by the camera's move) in eye space, finds
 * for each of c's corners the nearest of p's, and returns how far that is on
 * average. Nearest, not the same index: a shape that looks the same turned 90
 * or 180 degrees comes back with its corners in another order. */
static float rec_shape_near(const RecFrame *prev, const RecFrame *curr, const RecCmd *p, const RecCmd *c,
                            float pe[][3], float ce[][3], uint8_t *nearest)
{
    const Nv2aFfpVertex *vp = (const Nv2aFfpVertex *)(prev->vb_data + p->vb_off);
    const Nv2aFfpVertex *vc = (const Nv2aFfpVertex *)(curr->vb_data + c->vb_off);
    float M[4][4], sum = 0.0f;
    uint32_t i, j;

    mat4_mul(curr->cam_dv, p->mv_eff, M);
    for (i = 0; i < c->vtx_count; i++) {
        mat4_transform_pt(M, vp[i].pos, pe[i]);
        mat4_transform_pt(c->mv_eff, vc[i].pos, ce[i]);
    }
    for (i = 0; i < c->vtx_count; i++) {
        float best = dist3(ce[i], pe[0]), d;
        nearest[i] = 0;
        for (j = 1; j < c->vtx_count; j++) {
            d = dist3(ce[i], pe[j]);
            if (d < best) { best = d; nearest[i] = (uint8_t)j; }
        }
        sum += best;
    }
    return sum / (float)c->vtx_count;
}

/* Effects that spin. A laser fence's beam is a cross of four arms, each its own
 * draw, turned about 72 degrees a frame; the cross looks the same every 90, so
 * what one sees is each arm taking the place of its neighbour, 18 degrees back,
 * a slow spin. Each arm matched with itself turned 72 degrees forward between
 * frames (spinning one way, then seeming to jump back), or was cut and stood
 * still. So an effect that turned far is matched with whichever draw of the
 * same kind was nearest its shape, and each corner is moved straight from the
 * nearest of that draw's (interp_record). */
static void rec_match_shapes(const RecFrame *prev, RecFrame *curr, size_t ht_cap)
{
    size_t i, n = 0, nc = curr->cmd_count;

    if (!curr->cam_ok)
        return;
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        const RecCmd *p;
        float M[4][4], T[3], q[4], S[3], dot = 0.0f;
        int k;
        if (c->kind != REC_FFP || !c->blend || !c->is_3d || c->match_idx < 0 || !c->mv_ok || c->own_view)
            continue;
        p = &prev->cmds[c->match_idx];
        if (!p->mv_ok)
            continue;
        mat4_mul(curr->cam_dv_inv, c->mv_eff, M);
        if (!mv_decompose(M, T, q, S))
            continue;
        for (k = 0; k < 4; k++)
            dot += q[k] * p->mv_q[k];
        if (fabsf(dot) < 0.924f) {          /* turned more than 45 degrees */
            s_match_used[c->match_idx] = 0;
            c->match_idx = -1;
            c->match_vlerp = 0;
            c->has_vel = 0;
        }
    }
    rec_match_rebuild_hash(prev, ht_cap, 1);
    for (i = 0; i < nc; i++) {
        const RecCmd *c = &curr->cmds[i];
        const Nv2aFfpVertex *v;
        float gate = 0.0f, d;
        uint32_t k;
        int pi;
        if (c->kind != REC_FFP || !c->blend || !c->is_3d || c->match_idx >= 0 || !c->mv_ok
                || c->color_va != curr->fb_va || !c->vtx_count || c->vtx_count > SHAPE_MAX_VERTS || c->own_view)
            continue;
        v = (const Nv2aFfpVertex *)(curr->vb_data + c->vb_off);
        for (k = 0; k < c->vtx_count; k++) {
            d = dist3(v[k].pos, c->centroid_local);
            if (d > gate) gate = d;
        }
        gate = 1.0f + 0.25f * gate;
        for (pi = s_match_head[rec_bucket(c->topo_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi]) {
            const RecCmd *p = &prev->cmds[pi];
            float pe[SHAPE_MAX_VERTS][3], ce[SHAPE_MAX_VERTS][3], cost;
            uint8_t nearest[SHAPE_MAX_VERTS];
            if (s_match_used[pi] || p->topo_key != c->topo_key || p->vtx_count != c->vtx_count || !p->mv_ok)
                continue;
            cost = rec_shape_near(prev, curr, p, c, pe, ce, nearest);
            if (!(cost <= gate))
                continue;
            if (n == s_pair_cap) {
                size_t ncap = s_pair_cap ? s_pair_cap * 2 : 4096;
                RecPair *np = (RecPair *)realloc(s_pairs, ncap * sizeof *np);
                if (!np)
                    break;
                s_pairs = np;
                s_pair_cap = ncap;
            }
            s_pairs[n].cost = cost;
            s_pairs[n].c = (int)i;
            s_pairs[n++].p = pi;
        }
    }
    if (n)
        qsort(s_pairs, n, sizeof *s_pairs, rec_pair_cmp);
    for (i = 0; i < n; i++) {
        RecCmd *c = &curr->cmds[s_pairs[i].c];
        if (c->match_idx >= 0 || s_match_used[s_pairs[i].p])
            continue;
        s_match_used[s_pairs[i].p] = 1;
        c->match_idx = s_pairs[i].p;
        c->match_eye = 1;
    }
}

static void rec_match_frames(const RecFrame *prev, RecFrame *curr)
{
    size_t np = prev->cmd_count, nc = curr->cmd_count;
    size_t ht_cap = 16, i;
    uint32_t cuts = 0, matched = 0, total_3d = 0;

    curr->stat_exact = curr->stat_vlerp = curr->stat_unmatched = curr->stat_2d = curr->stat_cuts = 0;
    curr->stat_part = curr->stat_part_new = 0;
    curr->cam_ok = 0;
    curr->cam_inliers = 0;
    curr->scene_cut = 0;
    for (i = 0; i < nc; i++) {
        curr->cmds[i].match_idx = -1;
        curr->cmds[i].match_vlerp = 0;
        curr->cmds[i].has_vel = 0;
        curr->cmds[i].match_eye = 0;
    }
    if (!np || !nc)
        return;

    while (ht_cap < np * 2u)
        ht_cap *= 2u;
    if (ht_cap > s_match_ht_cap) {
        int *p = (int *)realloc(s_match_head, ht_cap * sizeof *p);
        if (!p) return;
        s_match_head = p;
        s_match_ht_cap = ht_cap;
    }
    if (np > s_match_item_cap) {
        int *nx = (int *)realloc(s_match_next, np * sizeof *nx);
        uint8_t *us = (uint8_t *)realloc(s_match_used, np * sizeof *us);
        if (nx) s_match_next = nx;
        if (us) s_match_used = us;
        if (!nx || !us)
            return;
        s_match_item_cap = np;
    }

    /* The camera's move, from geometry only one draw in each frame has. */
    memset(s_match_used, 0, np);
    rec_match_rebuild_hash(prev, ht_cap, 0);
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        int pi, found = -1, cnt = 0;
        if (c->kind != REC_FFP || !c->is_3d || c->color_va != curr->fb_va)
            continue;
        for (pi = s_match_head[rec_bucket(c->exact_key, ht_cap - 1u)]; pi >= 0; pi = s_match_next[pi])
            if (prev->cmds[pi].exact_key == c->exact_key) {
                found = pi;
                if (s_match_used[pi] || ++cnt > 1)
                    break;
            }
        if (cnt == 1 && !s_match_used[found]) {
            s_match_used[found] = 1;
            c->match_idx = found;
        }
    }
    rec_estimate_camera_delta(prev, curr);
    if (!curr->cam_ok) {
        /* Too little that is unique: whatever kept its place in the order. */
        for (i = 0; i < nc && i < np; i++) {
            RecCmd *c = &curr->cmds[i];
            const RecCmd *p = &prev->cmds[i];
            c->match_idx = c->kind == REC_FFP && p->kind == REC_FFP && c->is_3d
                           && c->exact_key == p->exact_key ? (int)i : -1;
        }
        rec_estimate_camera_delta(prev, curr);
    }
    for (i = 0; i < nc; i++)
        curr->cmds[i].match_idx = -1;
    if (curr->cam_ok && fabsf(curr->cam_q[0]) < 0.707f) {
        curr->scene_cut = 1;
        return;
    }

    memset(s_match_used, 0, np);
    rec_match_still(prev, curr, ht_cap);
    rec_match_movers(prev, curr, ht_cap, 0);
    rec_match_order(prev, curr);
    rec_match_movers(prev, curr, ht_cap, 1);
    rec_match_particles(prev, curr);

    rec_match_loops(prev, curr, ht_cap);
    rec_match_shapes(prev, curr, ht_cap);

    /* Cut guards and statistics */
    for (i = 0; i < nc; i++) {
        RecCmd *c = &curr->cmds[i];
        if (c->color_va != curr->fb_va)
            continue;
        if (c->particle) {
            if (c->match_idx >= 0) curr->stat_part++;
            else                   curr->stat_part_new++;
            continue;
        }
        if (c->kind != REC_FFP)
            continue;
        if (!c->is_3d) {
            curr->stat_2d++;
            continue;
        }
        total_3d++;
        if (c->match_idx >= 0 && !c->match_eye && rec_pair_cut_guard(curr, &prev->cmds[c->match_idx], c)) {
            c->match_idx = -1;
            c->match_vlerp = 0;
            c->has_vel = 0;
            cuts++;
        }
        if (c->match_idx >= 0) {
            matched++;
            if (c->match_vlerp) curr->stat_vlerp++;
            else                curr->stat_exact++;
        } else {
            curr->stat_unmatched++;
        }
    }
    curr->stat_cuts = cuts;
    if (curr->has_clear != prev->has_clear)
        curr->scene_cut = 1;
    else if (total_3d >= 4u && (cuts > matched || matched * 5u < total_3d * 2u))
        curr->scene_cut = 1;
}

/* What the replay needs of a frame, worked out once. */
static void rec_analyze(RecFrame *rf)
{
    size_t i;
    if (rf->analyzed)
        return;
    rf->analyzed = 1;
    for (i = 0; i < rf->cmd_count; i++) {
        RecCmd *c = &rf->cmds[i];
        if (c->kind == REC_FFP && c->color_va == rf->fb_va) {
            rec_analyze_ffp(rf, c);
            rf->ffp_3d_count += c->is_3d != 0;
        }
    }
    rec_finalize_frame(rf);
    for (i = 0; i < rf->cmd_count; i++)
        if (rf->cmds[i].kind == REC_PROG && rf->cmds[i].color_va == rf->fb_va)
            rec_analyze_particle(rf, &rf->cmds[i]);
}

static void rec_prepare(RecFrame *prev, RecFrame *curr)
{
    rec_analyze(prev);
    rec_analyze(curr);
    if (curr->matched)
        return;
    curr->matched = 1;
    if (prev->ffp_3d_count > 0 && curr->ffp_3d_count > 0)
        rec_match_frames(prev, curr);
    else
        curr->scene_cut = 1;
    interp_dump_draws(curr);
}


static void interp_write_mv(FfpConsts *out, const float mv_t[4][4], int update_mv, int inv_mv_transposed)
{
    if (!update_mv)
        return;
    memcpy(out->mv, mv_t, sizeof out->mv);
    {
        float inv_m[4][4], inv_mt[4][4];
        if (mat4_invert(mv_t, inv_m)) {
            if (inv_mv_transposed) {
                mat4_transpose(inv_m, inv_mt);
                memcpy(out->inv_mv, inv_mt, sizeof out->inv_mv);
            } else {
                memcpy(out->inv_mv, inv_m, sizeof out->inv_mv);
            }
        }
    }
}

/* Texture coordinates that move less than this in a game frame are a scroll,
 * and are blended. More is another cell of a flipbook (the smallest seen is an
 * eighth of the texture), which blended would slide the picture across. */
#define UV_STEP 0.05f

static void interp_tex_mat(const float a[4][4], const float b[4][4], float t, float out[4][4])
{
    float d[4][4];
    int i, j, turned = 0;

    /* out holds b */
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            d[i][j] = b[i][j] - a[i][j];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 2; j++)
            turned |= fabsf(d[i][j]) > 1e-4f;
    for (i = 0; i < 2 && !turned; i++)      /* a scroll that started over */
        for (j = 2; j < 4; j++)
            d[i][j] -= (float)lrintf(d[i][j]);
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            if (!(fabsf(d[i][j]) < (turned ? 4.0f * UV_STEP : UV_STEP)))
                return;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            out[i][j] = b[i][j] - (1.0f - t) * d[i][j];
}

static void interp_ffp_consts(const RecCmd *p, const RecCmd *c,
                              const FfpConsts *fp, const FfpConsts *fc_in,
                              float t, const float V_rel[4][4], const float cam_dv_inv[4][4],
                              FfpConsts *out)
{
    float it = 1.0f - t;
    uint32_t i, j;

    *out = *fc_in;
    if (V_rel && cam_dv_inv && p->mv_ok && c->mv_ok && p->proj_ok && c->proj_ok
            && !p->mv_is_identity && !c->mv_is_identity) {
        float M1_in_0[4][4], M_t[4][4], mv_t[4][4], P[4][4];
        float max_diff = 0.0f, T1[3], q1[4], S1[3];

        mat4_mul(cam_dv_inv, c->mv_eff, M1_in_0);
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                float d = fabsf(M1_in_0[i][j] - p->mv_eff[i][j]);
                if (d > max_diff) max_diff = d;
            }
        }
        if (max_diff < 1e-4f) {
            mat4_mul(V_rel, p->mv_eff, mv_t);
        } else if (mv_decompose(M1_in_0, T1, q1, S1)) {
            float T[3], q[4], S[3];
            for (i = 0; i < 3; i++) {
                T[i] = it * p->mv_T[i] + t * T1[i];
                S[i] = it * p->mv_S[i] + t * S1[i];
            }
            quat_slerp(p->mv_q, q1, t, q);
            mv_compose(T, q, S, M_t);
            mat4_mul(V_rel, M_t, mv_t);
        } else {
            for (i = 0; i < 4; i++)
                for (j = 0; j < 4; j++)
                    M_t[i][j] = it * p->mv_eff[i][j] + t * M1_in_0[i][j];
            mat4_mul(V_rel, M_t, mv_t);
        }
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                P[i][j] = it * p->proj_vp[i][j] + t * c->proj_vp[i][j];
        mat4_mul(P, mv_t, out->composite);
        interp_write_mv(out, mv_t, !c->mv_from_composite, c->inv_mv_transposed);
    } else if (p->mv_ok && c->mv_ok && p->proj_ok && c->proj_ok) {
        float T[3], q[4], S[3], mv_t[4][4], P[4][4];
        for (i = 0; i < 3; i++) {
            T[i] = it * p->mv_T[i] + t * c->mv_T[i];
            S[i] = it * p->mv_S[i] + t * c->mv_S[i];
        }
        quat_slerp(p->mv_q, c->mv_q, t, q);
        mv_compose(T, q, S, mv_t);
        for (i = 0; i < 4; i++)
            for (j = 0; j < 4; j++)
                P[i][j] = it * p->proj_vp[i][j] + t * c->proj_vp[i][j];
        mat4_mul(P, mv_t, out->composite);
        interp_write_mv(out, mv_t, !c->mv_from_composite, c->inv_mv_transposed);
    } else {
        for (i = 0; i < 4; i++) {
            for (j = 0; j < 4; j++) {
                out->composite[i][j] = it * fp->composite[i][j] + t * fc_in->composite[i][j];
                if (!c->mv_from_composite) {
                    out->mv[i][j]     = it * fp->mv[i][j]     + t * fc_in->mv[i][j];
                    out->inv_mv[i][j] = it * fp->inv_mv[i][j] + t * fc_in->inv_mv[i][j];
                }
            }
        }
    }

    for (i = 0; i < 4; i++) {
        out->scene_amb[i] = it * fp->scene_amb[i] + t * fc_in->scene_amb[i];
        out->mat_emiss[i] = it * fp->mat_emiss[i] + t * fc_in->mat_emiss[i];
        out->fog_plane[i] = it * fp->fog_plane[i] + t * fc_in->fog_plane[i];
    }
    if (fp->pf[0] != 0.0f && fc_in->pf[0] != 0.0f) {
        out->pf[2] = it * fp->pf[2] + t * fc_in->pf[2];
        out->pf[3] = it * fp->pf[3] + t * fc_in->pf[3];
    }
    for (i = 0; i < 8; i++) {
        if (((fp->flags[1] >> i) & 1u) == 0u || ((fc_in->flags[1] >> i) & 1u) == 0u)
            continue;
        for (j = 0; j < 4; j++) {
            out->light_amb[i][j] = it * fp->light_amb[i][j] + t * fc_in->light_amb[i][j];
            out->light_dif[i][j] = it * fp->light_dif[i][j] + t * fc_in->light_dif[i][j];
            out->light_pos[i][j] = it * fp->light_pos[i][j] + t * fc_in->light_pos[i][j];
            out->light_att[i][j] = it * fp->light_att[i][j] + t * fc_in->light_att[i][j];
        }
    }
    if ((fp->flags[0] & 0x0F00u) == (fc_in->flags[0] & 0x0F00u) && (fc_in->flags[0] & 0x0F00u)) {
        for (i = 0; i < 16; i += 4)
            interp_tex_mat(&fp->tex_mat[i], &fc_in->tex_mat[i], t, &out->tex_mat[i]);
    }
}

static void interp_ffp_vertices(const Nv2aFfpVertex *vp, const Nv2aFfpVertex *vc,
                                Nv2aFfpVertex *vo, uint32_t count, float t)
{
    float it = 1.0f - t;
    uint32_t i, st, j;
    int uv_ok[4];
    for (st = 0; st < 4; st++) {
        uv_ok[st] = 1;
        for (i = 0; i < count && uv_ok[st]; i++)
            uv_ok[st] = fabsf(vc[i].tc[st][0] - vp[i].tc[st][0]) < UV_STEP
                     && fabsf(vc[i].tc[st][1] - vp[i].tc[st][1]) < UV_STEP;
    }
    for (i = 0; i < count; i++) {
        float nx, ny, nz, nlen;
        vo[i].pos[0] = it * vp[i].pos[0] + t * vc[i].pos[0];
        vo[i].pos[1] = it * vp[i].pos[1] + t * vc[i].pos[1];
        vo[i].pos[2] = it * vp[i].pos[2] + t * vc[i].pos[2];
        vo[i].pos[3] = vc[i].pos[3];
        nx = it * vp[i].nrm[0] + t * vc[i].nrm[0];
        ny = it * vp[i].nrm[1] + t * vc[i].nrm[1];
        nz = it * vp[i].nrm[2] + t * vc[i].nrm[2];
        nlen = sqrtf(nx*nx + ny*ny + nz*nz);
        if (nlen > 1e-6f) { nx /= nlen; ny /= nlen; nz /= nlen; }
        vo[i].nrm[0] = nx; vo[i].nrm[1] = ny; vo[i].nrm[2] = nz;
        for (j = 0; j < 4; j++) {
            vo[i].col[j]  = it * vp[i].col[j]  + t * vc[i].col[j];
            vo[i].spec[j] = it * vp[i].spec[j] + t * vc[i].spec[j];
        }
        vo[i].fog_x = it * vp[i].fog_x + t * vc[i].fog_x;
        for (st = 0; st < 4; st++)
            for (j = 0; j < 4; j++)
                vo[i].tc[st][j] = uv_ok[st] ? it * vp[i].tc[st][j] + t * vc[i].tc[st][j]
                                            : vc[i].tc[st][j];
    }
}


/* A particle's vertices at t: from where the previous frame had it, if it was
 * there, and in any case moved with the camera. Its flipbook cell stays this
 * frame's, for as long as the game shows it. */
static void interp_particle(const RecFrame *prev, const RecFrame *curr, const RecCmd *c, float t,
                            int cam, const float V_rel[4][4], const float V_unmatched[4][4],
                            uint8_t *dst)
{
    const RecCmd *p = c->match_idx >= 0 ? &prev->cmds[c->match_idx] : NULL;
    float P[4][4], e0[3], e1[3], e[3], o[3];
    uint32_t i, j;

    if (!p && !cam)
        return;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            P[i][j] = prev->has_proj_vp ? prev->proj_vp[i][j] + t * (curr->proj_vp[i][j] - prev->proj_vp[i][j])
                                        : curr->proj_vp[i][j];
    for (i = 0; i < c->vtx_count; i++) {
        float *v = (float *)(dst + (size_t)i * c->vtx_stride);
        if (!particle_unproject(curr->proj_vp, c->ds.k.vp[2], v, e1))
            continue;
        if (p) {
            const float *vp = particle_vtx(prev, p, i);
            if (!particle_unproject(prev->proj_vp, p->ds.k.vp[2], vp, e0))
                continue;
            if (cam) {
                mat4_transform_pt(curr->cam_dv_inv, e1, e);
                memcpy(e1, e, sizeof e1);
            }
            for (j = 0; j < 3; j++)
                e1[j] = e0[j] + t * (e1[j] - e0[j]);
            if (cam)
                mat4_transform_pt(V_rel, e1, e);
            else
                memcpy(e, e1, sizeof e);
            for (j = 0; j < 4; j++) {
                float a = vp[PARTICLE_COLOR * 4 + j];
                v[PARTICLE_COLOR * 4 + j] = a + t * (v[PARTICLE_COLOR * 4 + j] - a);
            }
        } else {
            mat4_transform_pt(V_unmatched, e1, e);
        }
        if (particle_project(P, c->ds.k.vp[2], e, o))
            memcpy(v, o, sizeof o);
    }
}

/* How fast what is shown moves, 1 being the game's own speed: for the
 * diagnostic line. */
static uint32_t s_speed_n, s_speed_off;
static double   s_speed_sum;

static double   s_step;             /* interp_step's, 0: not stepped */

static void interp_speed(const RecFrame *curr, float t, int64_t now)
{
    static double last_pos;
    static int64_t last_now;
    double pos = (double)curr->seq + t, speed;

    if (last_now && now > last_now && now - last_now < s_interp_qpc_freq / 10) {
        speed = (pos - last_pos) * (double)(s_interp_qpc_freq / 30) / (double)(now - last_now);
        if (s_step > 0.0)           /* whole steps, one a refresh: the time of the call says little */
            speed = (pos - last_pos) / s_step;
        s_speed_n++;
        s_speed_sum += speed;
        s_speed_off += speed < 0.75 || speed > 1.25;
    }
    last_pos = pos;
    last_now = now;
}

/* Where the window's rate is a multiple of the game's 30, the times shown are
 * whole steps of it: one of each frame's steps is then the frame itself, which
 * needs no drawing (vk_render_interp). They follow the clock's position (a
 * frame's number + t), one step a call for as long as they stay close to it. */
static void interp_step(RecFrame **prev, RecFrame **curr, float *t, int *n)
{
    static double shown;
    const int steps = (guest_frame_interp_fps() + 1) / 30;
    const double step = steps ? 1.0 / steps : 0.0, pos = (double)(*curr)->seq + *t;
    const double newest = s_rec[s_rec_hist[0]].seq;
    double next = shown + step;
    int i;

    s_step = 0.0;
    if (steps < 2 || abs(guest_frame_interp_fps() - steps * 30) > 1)
        return;
    if (fabs(next - (pos + 0.5 * step)) > 0.9 * step)
        next = (floor(pos * steps) + 1.0) * step;
    if (next > newest + 1.0)
        next = newest + 1.0;
    i = next > newest + 1e-6 ? 0 : 1;
    if (s_rec_hist[i + 1] < 0 || next < newest - i + 1e-6)
        return;
    shown = next;
    s_step = step;
    *n = i;
    *curr = &s_rec[s_rec_hist[i]];
    *prev = &s_rec[s_rec_hist[i + 1]];
    *t = (float)(next - (newest - i));
}

/* The two frames to show between now, and how far. Called with the lock held.
 * 0: none, 1: towards the newest, 2: towards the one before it. */
static int interp_pick(RecFrame **prev, RecFrame **curr, float *t)
{
    struct { int64_t QuadPart; } now;
    double f;
    int n = 0;

    if (s_rec_hist[0] < 0 || s_rec_hist[1] < 0)
        return 0;
    now.QuadPart = qpc_now();
    /* The newest came a little early: the pair before it isn't done yet. */
    if (now.QuadPart < s_rec[s_rec_hist[0]].show_qpc && s_rec_hist[2] >= 0)
        n = 1;
    *curr = &s_rec[s_rec_hist[n]];
    *prev = &s_rec[s_rec_hist[n + 1]];
    f = (double)(now.QuadPart - (*curr)->show_qpc) / (double)(*curr)->show_ticks;
    *t = (float)(f < 0.0 ? 0.0 : f > 1.0 ? 1.0 : f);
    interp_step(prev, curr, t, &n);
    if (interp_diag_on())
        interp_speed(*curr, *t, now.QuadPart);
    return n + 1;
}

static void interp_diag(const RecFrame *curr, float t, double replay_ms, double held_ms)
{
    static uint32_t frames, sum[8];
    static double t_sum, replay, replay_max, held, held_max;
    double n;

    if (!interp_diag_on())
        return;
    frames++;
    sum[0] += curr->stat_exact;
    sum[1] += curr->stat_vlerp;
    sum[2] += curr->stat_unmatched;
    sum[3] += curr->stat_cuts;
    sum[4] += curr->stat_part;
    sum[5] += curr->stat_part_new;
    sum[6] += curr->cam_ok != 0;
    t_sum += t;
    replay += replay_ms;
    held += held_ms;
    if (replay_ms > replay_max) replay_max = replay_ms;
    if (held_ms > held_max) held_max = held_ms;
    if (frames < 120u)
        return;
    n = (double)frames;
    fprintf(stderr, "[INTERP] %u subframes, each: exact %.1f, vlerp %.1f, unmatched %.1f, cuts %.1f, "
                    "particles %.1f (%.1f new), cam %u/%u, avg_t %.3f, speed %.2f (%u of %u uneven); replay %.2f ms (max %.1f), "
                    "lock held %.2f ms (max %.1f), game waited %.1f ms in all (max %.1f)\n",
            frames, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, sum[4] / n, sum[5] / n,
            sum[6], frames, t_sum / n, s_speed_n ? s_speed_sum / s_speed_n : 0.0, s_speed_off, s_speed_n, replay / n, replay_max, held / n, held_max,
            s_diag_wait_ms, s_diag_wait_max);
    fflush(stderr);
    frames = 0;
    memset(sum, 0, sizeof sum);
    t_sum = replay = replay_max = held = held_max = 0.0;
    s_diag_wait_ms = s_diag_wait_max = 0.0;
    s_speed_n = s_speed_off = 0;
    s_speed_sum = 0.0;
}


/* ---- Replay (the window's thread, under s_lock) ------------------------- */

static int rec_ensure_interp_surfaces(uint32_t w, uint32_t h)
{
    if (s_interp_rt.image && s_interp_ds.image && s_interp_w == w && s_interp_h == h)
        return 1;
    rec_free_interp_surfaces();
    if (!img_create(&s_interp_rt, VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT)
            || !img_create(&s_interp_ds, s_depth_fmt, w, h, 1, 1, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                           VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)) {
        img_destroy(&s_interp_rt);
        img_destroy(&s_interp_ds);
        return 0;
    }
    s_interp_w = w;
    s_interp_h = h;
    return 1;
}

/* A host-visible buffer for read-backs, of at least `bytes`. The old one
 * must be finished with. */

static void host_buf_free(HostBuf *hb)
{
    if (hb->map) vkUnmapMemory(s_dev, hb->mem);
    if (hb->buf) vkDestroyBuffer(s_dev, hb->buf, NULL);
    if (hb->mem) vkFreeMemory(s_dev, hb->mem, NULL);
    memset(hb, 0, sizeof *hb);
}

static int host_buf_for(HostBuf *hb, VkDeviceSize bytes, VkBufferUsageFlags usage)
{
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements mr;

    if (bytes <= hb->bytes)
        return 1;
    host_buf_free(hb);
    bi.size = bytes;
    bi.usage = usage;
    if (!vk_ok(vkCreateBuffer(s_dev, &bi, NULL, &hb->buf), "vkCreateBuffer (frame)"))
        return 0;
    vkGetBufferMemoryRequirements(s_dev, hb->buf, &mr);
    ai.allocationSize = mr.size;
    if (usage == VK_BUFFER_USAGE_TRANSFER_DST_BIT)
        ai.memoryTypeIndex = mem_type_read(mr.memoryTypeBits);
    else        /* the CPU writes it */
        ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                                        | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (!vk_ok(vkAllocateMemory(s_dev, &ai, NULL, &hb->mem), "vkAllocateMemory (frame)")
            || !vk_ok(vkBindBufferMemory(s_dev, hb->buf, hb->mem, 0), "vkBindBufferMemory")
            || !vk_ok(vkMapMemory(s_dev, hb->mem, 0, VK_WHOLE_SIZE, 0, &hb->map), "vkMapMemory"))
        return 0;
    hb->bytes = bytes;
    return 1;
}

static int host_buf(HostBuf *hb, VkDeviceSize bytes)
{
    return host_buf_for(hb, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
}

/* Record the copy of an image of the drawing size into hb, on cmd. */
static void copy_to_host_on(VkCommandBuffer cmd, Img *im, uint32_t w, uint32_t h, const HostBuf *hb)
{
    VkBufferImageCopy c;
    to_layout_on(cmd, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&c, 0, sizeof c);
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = w;
    c.imageExtent.height = h;
    c.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, im->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hb->buf, 1, &c);
    host_read_barrier(cmd);
}

static void copy_to_host(Img *im, uint32_t w, uint32_t h, const HostBuf *hb)
{
    end_rendering();
    cmd_begin();
    copy_to_host_on(s_cmd, im, w, h, hb);
}

/* w x h pixels of a finished read-back into *buf as 0xAARRGGBB. */
static int host_pixels(const HostBuf *hb, uint32_t w, uint32_t h, uint32_t bpp,
                       uint32_t **buf, uint32_t *cap, uint32_t *out_w, uint32_t *out_h)
{
    uint32_t need = w * h, n;
    if (!*buf || *cap < need) {
        uint32_t *p = (uint32_t *)realloc(*buf, (size_t)need * sizeof(uint32_t));
        if (!p)
            return 0;
        *buf = p;
        *cap = need;
    }
    host_read_begin(hb->mem);
    if (bpp == 4) {
        memcpy(*buf, hb->map, (size_t)need * 4);        /* B8G8R8A8: 0xAARRGGBB */
    } else {
        const uint16_t *p = (const uint16_t *)hb->map;
        for (n = 0; n < need; n++) {
            uint16_t v = p[n];
            (*buf)[n] = (((uint32_t)((v >> 11) & 0x1F) * 255u / 31u) << 16)
                      | (((uint32_t)((v >> 5) & 0x3F) * 255u / 63u) << 8)
                      | ((uint32_t)(v & 0x1F) * 255u / 31u);
        }
    }
    *out_w = w;
    *out_h = h;
    return 1;
}

static HostBuf s_pres, s_ihost;     /* the flip's large frame; an in-between frame */

/* Where the flip's large frame is read back to: its recording's own (RecFrame.pix),
 * before or after rec_commit, or s_pres. */
static HostBuf *present_buf(int committed)
{
    if (committed)
        return s_rec_committed && s_rec_hist[0] >= 0 ? &s_rec[s_rec_hist[0]].pix : &s_pres;
    return guest_frame_get_interp() && !s_rec_committed && s_rec_build >= 0 ? &s_rec[s_rec_build].pix : &s_pres;
}

/* An image of the drawing size read back whole into hb, waiting for it. */
static int read_back(Img *im, uint32_t w, uint32_t h, uint32_t bpp, HostBuf *hb,
                     uint32_t **buf, uint32_t *cap, uint32_t *out_w, uint32_t *out_h)
{
    if ((VkDeviceSize)w * h * bpp > hb->bytes) {
        cmd_finish();           /* the old one may be in use */
        if (!host_buf(hb, (VkDeviceSize)w * h * bpp))
            return 0;
    }
    copy_to_host(im, w, h, hb);
    cmd_finish();
    return host_pixels(hb, w, h, bpp, buf, cap, out_w, out_h);
}

/* ---- The window's lane: its own command buffer, ring and descriptor sets,
 * so that recording an in-between frame doesn't hold s_vk_lock. Only the
 * window's thread uses these, one frame at a time (it waits for each). */
static VkCommandPool    s_ipool;
static VkCommandBuffer  s_icmd;
static VkDescriptorPool s_idpool;
static uint32_t         s_idpool_sets;
static HostBuf          s_iring;
static VkDeviceSize     s_iring_pos;
static DrawBind         s_ibind;
static int              s_irendering;

static int lane_up(uint32_t sets, VkDeviceSize ring_bytes)
{
    if (!s_ipool) {
        VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        pi.queueFamilyIndex = s_qfam;
        if (!vk_ok(vkCreateCommandPool(s_dev, &pi, NULL, &s_ipool), "vkCreateCommandPool (interp)"))
            return 0;
        ai.commandPool = s_ipool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (!vk_ok(vkAllocateCommandBuffers(s_dev, &ai, &s_icmd), "vkAllocateCommandBuffers (interp)"))
            return 0;
    }
    if (sets > s_idpool_sets) {
        VkDescriptorPoolSize ps[3];
        VkDescriptorPoolCreateInfo dpi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        if (s_idpool)
            vkDestroyDescriptorPool(s_dev, s_idpool, NULL);
        s_idpool = VK_NULL_HANDLE;
        s_idpool_sets = 0;
        sets = sets * 2 > 4096 ? sets * 2 : 4096;
        ps[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC; ps[0].descriptorCount = 3 * sets;
        ps[1].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;  ps[1].descriptorCount = 8 * sets;
        ps[2].type = VK_DESCRIPTOR_TYPE_SAMPLER;        ps[2].descriptorCount = 4 * sets;
        dpi.maxSets = sets;
        dpi.poolSizeCount = 3;
        dpi.pPoolSizes = ps;
        if (!vk_ok(vkCreateDescriptorPool(s_dev, &dpi, NULL, &s_idpool), "vkCreateDescriptorPool (interp)"))
            return 0;
        s_idpool_sets = sets;
    }
    if (!host_buf_for(&s_iring, ring_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT
                                            | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT))
        return 0;
    vkResetDescriptorPool(s_dev, s_idpool, 0);
    vkResetCommandPool(s_dev, s_ipool, 0);
    s_iring_pos = 0;
    memset(&s_ibind, 0, sizeof s_ibind);
    s_irendering = 0;
    return 1;
}

static VkDeviceSize lane_put(const void *src, VkDeviceSize bytes, VkDeviceSize align)
{
    VkDeviceSize off = (s_iring_pos + align - 1) / align * align;
    if (src)
        memcpy((uint8_t *)s_iring.map + off, src, (size_t)bytes);
    s_iring_pos = off + bytes;
    return off;
}

static void lane_end_rendering(void)
{
    if (s_irendering)
        vkCmdEndRendering(s_icmd);
    s_irendering = 0;
}

/* The replay's pass over s_interp_rt, with its depth buffer or without (as
 * the draw's pipeline was made). Its depth starts out far each replay. */
static void interp_begin(int zeta)
{
    VkRenderingAttachmentInfo ca = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingAttachmentInfo da = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };

    if (s_irendering && s_ipass == zeta + 1)
        return;
    lane_end_rendering();
    to_layout_on(s_icmd, &s_interp_rt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    ca.imageView = s_interp_rt.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ri.renderArea.extent.width = s_interp_w;
    ri.renderArea.extent.height = s_interp_h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    if (zeta) {
        to_layout_on(s_icmd, &s_interp_ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
        da.imageView = s_interp_ds.view;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = s_ipass_fresh ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        da.clearValue.depthStencil.depth = 1.0f;
        s_ipass_fresh = 0;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &da;
    }
    vkCmdBeginRendering(s_icmd, &ri);
    s_irendering = 1;
    s_ipass = zeta + 1;
}

/* Record prev -> curr at t into s_interp_rt and its read-back into s_ihost,
 * on the lane (D3D11's interp_record). prev and curr are pinned. */
static int interp_replay(const RecFrame *prev, const RecFrame *curr, float t)
{
    static FfpConsts fc_buf;
    VkCommandBufferBeginInfo cbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    float V_rel[4][4], V_unmatched[4][4];
    const VkDeviceSize per_draw = 3 * s_ubo_align + sizeof(Consts) + sizeof(FullConsts) + sizeof(FfpConsts)
                                + sizeof(ProgConsts);
    VkDeviceSize vbase, ibase;
    uint8_t *vtx;
    int cam = 0;
    size_t i;

    if (!lane_up((uint32_t)curr->cmd_count + 16, curr->vb_used + curr->ib_used * 4u
                 + curr->cmd_count * per_draw + 65536)
            || !host_buf(&s_ihost, (VkDeviceSize)curr->tw * curr->th * 4))
        return 0;
    if (curr->cam_ok) {
        static const float q_ident[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
        static const float ones[3] = { 1.0f, 1.0f, 1.0f };
        float C_T[3], C_q[4], C_t[4][4];
        int k;
        for (k = 0; k < 3; k++)
            C_T[k] = t * curr->cam_T[k];
        quat_slerp(q_ident, curr->cam_q, t, C_q);
        mv_compose(C_T, C_q, ones, C_t);
        if (mat4_invert(C_t, V_rel)) {
            mat4_mul(V_rel, curr->cam_dv_inv, V_unmatched);
            cam = 1;
        }
    }

    /* Every vertex and index of the frame in one go, at the offsets they were
     * recorded at, the moving ones already moved. */
    vbase = lane_put(curr->vb_data, curr->vb_used, 16);
    ibase = lane_put(curr->ib_data, curr->ib_used * 4u, 16);
    vtx = (uint8_t *)s_iring.map + vbase;
    for (i = 0; i < curr->cmd_count; i++) {
        const RecCmd *c = &curr->cmds[i];
        if (c->color_va != curr->fb_va || c->pitch != curr->pitch)
            continue;
        if (c->particle) {
            interp_particle(prev, curr, c, t, cam, V_rel, V_unmatched, vtx + c->vb_off);
        } else if (c->kind == REC_FFP && c->match_eye && cam) {
            Nv2aFfpVertex *vo = (Nv2aFfpVertex *)(vtx + c->vb_off);
            float pe[SHAPE_MAX_VERTS][3], ce[SHAPE_MAX_VERTS][3], inv[4][4], e[3];
            uint8_t nearest[SHAPE_MAX_VERTS];
            uint32_t k, j;
            rec_shape_near(prev, curr, &prev->cmds[c->match_idx], c, pe, ce, nearest);
            if (mat4_invert(c->mv_eff, inv)) {
                for (k = 0; k < c->vtx_count; k++) {
                    for (j = 0; j < 3; j++)
                        e[j] = ce[k][j] + (1.0f - t) * (pe[nearest[k]][j] - ce[k][j]);
                    mat4_transform_pt(inv, e, vo[k].pos);
                }
            }
        } else if (c->kind == REC_FFP && c->match_idx >= 0 && c->match_vlerp) {
            const RecCmd *p = &prev->cmds[c->match_idx];
            if (p->vb_bytes == c->vb_bytes)
                interp_ffp_vertices((const Nv2aFfpVertex *)(prev->vb_data + p->vb_off),
                                    (const Nv2aFfpVertex *)(curr->vb_data + c->vb_off),
                                    (Nv2aFfpVertex *)(vtx + c->vb_off), c->vtx_count, t);
        }
    }

    cbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(s_icmd, &cbi);
    s_ipass = 0;
    s_ipass_fresh = 1;
    for (i = 0; i < curr->cmd_count; i++) {
        const RecCmd *c = &curr->cmds[i];
        const void *vsc = NULL;
        VkDeviceSize coff, foff = 0, poff = 0;
        int zeta, indexed;

        if (c->color_va != curr->fb_va || c->pitch != curr->pitch)
            continue;
        zeta = c->has_zeta ? 1 : 0;
        if (c->kind == REC_CLEAR) {
            VkClearAttachment ca[2];
            VkClearRect cr;
            uint32_t n = 0;
            interp_begin(zeta);
            memset(ca, 0, sizeof ca);
            if (c->clear_flags & 0xF0u) {
                ca[n].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                memcpy(ca[n].clearValue.color.float32, c->clear_color, 16);
                n++;
            }
            if ((c->clear_flags & 3u) && zeta) {
                ca[n].aspectMask = ((c->clear_flags & 1u) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0)
                                 | ((c->clear_flags & 2u) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
                ca[n].clearValue.depthStencil.depth = c->clear_depth;
                ca[n].clearValue.depthStencil.stencil = c->clear_stencil;
                n++;
            }
            if (n) {
                memset(&cr, 0, sizeof cr);
                cr.rect.extent.width = s_interp_w;
                cr.rect.extent.height = s_interp_h;
                cr.layerCount = 1;
                vkCmdClearAttachments(s_icmd, n, ca, 1, &cr);
            }
            continue;
        }
        if (c->kind == REC_SIMPLE || c->kind == REC_FULL) {
            if (!c->vtx_count)
                continue;
        } else if (c->kind == REC_PROG) {
            if (!c->ib_count)
                continue;
            vsc = &curr->prog_data[c->prog_idx];
        } else {
            const FfpConsts *fc_curr = &curr->ffp_data[c->ffp_idx];
            if (!c->ib_count)
                continue;
            vsc = fc_curr;
            if (c->match_idx >= 0 && !c->match_eye) {
                const RecCmd *p = &prev->cmds[c->match_idx];
                interp_ffp_consts(p, c, &prev->ffp_data[p->ffp_idx], fc_curr, t,
                                  cam && !c->own_view ? V_rel : NULL, cam && !c->own_view ? curr->cam_dv_inv : NULL, &fc_buf);
                vsc = &fc_buf;
            } else if (c->is_3d && cam && !c->own_view && c->mv_ok && c->proj_ok && !c->mv_is_identity) {
                float mv_t[4][4];
                fc_buf = *fc_curr;
                mat4_mul(V_unmatched, c->mv_eff, mv_t);
                mat4_mul(c->proj_vp, mv_t, fc_buf.composite);
                interp_write_mv(&fc_buf, mv_t, !c->mv_from_composite, c->inv_mv_transposed);
                vsc = &fc_buf;
            }
        }
        indexed = c->kind == REC_PROG || c->kind == REC_FFP;
        interp_begin(zeta);
        coff = lane_put(&c->ds.k, sizeof c->ds.k, s_ubo_align);
        if (c->ds.combiner)
            foff = lane_put(&c->ds.f, sizeof c->ds.f, s_ubo_align);
        if (c->ds.vsc_bytes)
            poff = lane_put(vsc, c->ds.vsc_bytes, s_ubo_align);
        if (!issue_draw(s_icmd, &s_ibind, s_idpool, s_iring.buf, &c->ds, c->vb_bytes != 0,
                        vbase + c->vb_off, indexed, ibase + c->ib_off * 4u, coff, foff, poff,
                        indexed ? c->ib_count : c->vtx_count, s_interp_w, s_interp_h))
            break;
    }
    lane_end_rendering();
    s_ipass = 0;
    copy_to_host_on(s_icmd, &s_interp_rt, curr->tw, curr->th, &s_ihost);
    return vk_ok(vkEndCommandBuffer(s_icmd), "vkEndCommandBuffer (interp)");
}

/* The shown frame's recording, committed with when to show it (D3D11's, in
 * be_present_shared_locked). */
static void rec_commit(const Surf *r, uint32_t fb_va, uint32_t pitch)
{
    RecFrame *rf;
    int64_t now, nominal, dt, ideal;

    if (!guest_frame_get_interp() || s_rec_committed || s_rec_build < 0 || r->bpp != 4)
        return;
    rf = &s_rec[s_rec_build];
    nominal = s_interp_qpc_freq / 30;
    now = qpc_now();
    dt = now - s_interp_flip_qpc;
    if (!s_interp_flip_qpc || dt > s_interp_qpc_freq / 2) {
        /* Long gap (pause / movie / loading): drop stale history */
        s_rec_hist[0] = s_rec_hist[1] = s_rec_hist[2] = -1;
        s_interp_dt_ticks = nominal;
    } else if (dt >= s_interp_qpc_freq / 120) {
        s_interp_dt_ticks = (s_interp_dt_ticks * 3 + dt) / 4;
    }
    s_interp_flip_qpc = now;
    rf->seq = s_rec_seq++;
    rf->fb_va = fb_va;
    rf->pitch = pitch;
    rf->tw = r->tw;
    rf->th = r->th;
    rf->w = r->w;
    rf->h = r->h;
    rf->fx = r->fx;
    rf->fy = r->fy;

    /* When to start moving to this frame. A frame is done a few ms sooner
     * or later each time, by how much there was to draw; shown from that
     * moment, motion sped up and slowed down with it. So each starts where
     * the one before ends, drawn slowly towards a little after the frames
     * come; one later than that starts at once. */
    rf->show_ticks = s_interp_dt_ticks > nominal ? s_interp_dt_ticks : nominal;
    rf->show_qpc = now;
    if (s_rec_hist[0] >= 0) {
        ideal = s_rec[s_rec_hist[0]].show_qpc + s_rec[s_rec_hist[0]].show_ticks;
        ideal += (now + nominal / 8 - ideal) / 8;
        if (ideal > now)
            rf->show_qpc = ideal < now + nominal ? ideal : now + nominal;
    }
    s_rec_hist[2] = s_rec_hist[1];
    s_rec_hist[1] = s_rec_hist[0];
    s_rec_hist[0] = s_rec_build;
    s_rec_committed = 1;
    rec_pick_build();
}

/* After the flip: the next frame records afresh (D3D11's be_after_flip). */
static void rec_after_flip(void)
{
    int i;
    late_age(0);
    if (s_rec_build < 0)
        rec_pick_build();
    else if (!s_rec_committed)
        rec_reset(&s_rec[s_rec_build]);
    s_rec_committed = 0;
    if (!guest_frame_get_interp() && (s_rec_hist[0] >= 0 || s_interp_rt.image)) {
        rec_clear_history();
        rec_free_interp_surfaces();
        late_age(1);
        for (i = 0; i < REC_POOL; i++)
            if (!s_rec[i].pins)
                host_buf_free(&s_rec[i].pix);
    }
}

/* An in-between frame for the window, as pixels: 0 to show the newest frame
 * (none yet, a cut, or the newest is due). s_vk_lock is held only to pick
 * and pin the two frames, and to submit. */
static int vk_render_interp(uint32_t **buf, uint32_t *cap, uint32_t *out_w, uint32_t *out_h)
{
    RecFrame *prev = NULL, *curr = NULL;
    float t = 1.0f;
    double t0, t1, held;
    int age = 0, ok = 0;
    static uint32_t last_seq;       /* the game's own frame last handed over, if that was the last */
    static int last_own;

    t0 = now_ms();
    vk_lock();
    if (s_state > 0 && guest_frame_get_interp()) {
        age = interp_pick(&prev, &curr, &t);
        if (age && t >= 0.999f && curr->has_pix) {      /* the game's own frame */
            if (last_own && last_seq == curr->seq) {
                vk_unlock();
                return 2;
            }
            curr->pins++;
            vk_unlock();
            ok = host_pixels(&curr->pix, curr->tw, curr->th, 4, buf, cap, out_w, out_h);
            last_seq = curr->seq;
            last_own = ok;
            vk_lock();
            curr->pins--;
            vk_unlock();
            return ok;
        }
        if (age && (prev->tw != curr->tw || prev->th != curr->th || (age == 1 && t >= 0.999f)
                    || prev->broken || curr->broken || !rec_ensure_interp_surfaces(curr->tw, curr->th)))
            age = 0;
        if (age) {
            prev->pins++;
            curr->pins++;
            s_interp_busy = 1;
        }
    }
    vk_unlock();
    last_own = 0;
    held = now_ms() - t0;
    if (!age)
        return 0;

    rec_prepare(prev, curr);
    ok = !curr->scene_cut && interp_replay(prev, curr, t);
    t1 = now_ms();
    if (ok)
        interp_diag(curr, t, t1 - t0, held);    /* while it is pinned */

    vk_lock();
    if (ok) {
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        if (!s_ifence) {
            VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            ok = vk_ok(vkCreateFence(s_dev, &fi, NULL, &s_ifence), "vkCreateFence");
        }
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s_icmd;
        ok = ok && vk_ok(vkQueueSubmit(s_iqueue, 1, &si, s_ifence), "vkQueueSubmit (interp)");
        s_ifence_busy = ok;
    }
    prev->pins--;
    curr->pins--;
    s_interp_busy = 0;
    if (s_interp_drop) {
        s_interp_drop = 0;
        rec_free_interp_surfaces();
    }
    vk_unlock();
    if (!ok)
        return 0;
    vkWaitForFences(s_dev, 1, &s_ifence, VK_TRUE, UINT64_MAX);
    vk_lock();                  /* the game may be waiting for it too (cmd_finish) */
    vkResetFences(s_dev, 1, &s_ifence);
    s_ifence_busy = 0;
    vk_unlock();
    return host_pixels(&s_ihost, curr->tw, curr->th, 4, buf, cap, out_w, out_h);
}

/* The window's frame at the drawing size, as D3D11's be_present_frame: the
 * flip's surface read back whole (called after present_sync, on the same
 * thread), or 0 to have guest_frame.c take guest memory's. Its recording is
 * committed here too, as D3D11 does at its shared present. */
static int vk_present_frame_locked(uint32_t fb_va, uint32_t pitch, uint32_t **buf, uint32_t *cap,
                                   uint32_t *out_w, uint32_t *out_h)
{
    static uint32_t shown;
    Surf *r = NULL;
    HostBuf *hb;
    uint32_t i;
    int ok;

    if (s_state <= 0)
        return 0;
    for (i = 0; i < SURFS; i++) {
        Surf *o = &s_surf[i];
        if (o->im.image && !o->swz && o->va == fb_va && o->pitch == pitch
                && o->frame + 1 == s_frame && !o->stale) {
            r = o;
            break;
        }
    }
    if (!r)
        return 0;
    rec_commit(r, fb_va, pitch);
    if (!r->big)
        return 0;
    if (r->va != s_shown_va[0] && r->va != s_shown_va[1] && r->va != s_shown_va[2] && r->va != s_shown_va[3])
        s_shown_va[shown++ & 3] = r->va;
    hb = r->bpp == 4 ? present_buf(1) : &s_pres;
    ok = s_early == r && s_early_buf == hb ? host_pixels(hb, r->tw, r->th, 4, buf, cap, out_w, out_h)
                                           : read_back(&r->im, r->tw, r->th, r->bpp, hb, buf, cap, out_w, out_h);
    s_early = NULL;
    if (hb != &s_pres)
        s_rec[s_rec_hist[0]].has_pix = ok;
    return ok;
}

static int vk_present_frame(uint32_t fb_va, uint32_t pitch, uint32_t **buf, uint32_t *cap,
                            uint32_t *out_w, uint32_t *out_h)
{
    int ok;
    vk_lock_game();
    ok = vk_present_frame_locked(fb_va, pitch, buf, cap, out_w, out_h);
    vk_unlock();
    return ok;
}

/* The entry points, under s_vk_lock. */
static void vk_clear_entry(const Nv2aSurface *s, const Nv2aRenderState *rs,
                           uint32_t flags, uint32_t argb, uint32_t zstencil)
{
    vk_lock_game();
    vk_clear(s, rs, flags, argb, zstencil);
    vk_unlock();
}

static void vk_draw_entry(const Nv2aSurface *s, const Nv2aBatch *b)
{
    vk_lock_game();
    vk_draw(s, b);
    vk_unlock();
}

static void vk_flip_entry(void)
{
    vk_lock_game();
    vk_flip();
    vk_unlock();
}

static void vk_sync_entry(void)
{
    vk_lock_game();
    vk_sync();
    vk_unlock();
}

static void vk_cpu_access_entry(uint32_t va, uint32_t bytes, int written)
{
    vk_lock_game();
    vk_cpu_access(va, bytes, written);
    vk_unlock();
}

static int vk_copy_entry(uint32_t src, uint32_t src_pitch, uint32_t dst, uint32_t dst_pitch,
                         uint32_t w, uint32_t h, uint32_t bpp)
{
    int ok;
    vk_lock_game();
    ok = vk_copy(src, src_pitch, dst, dst_pitch, w, h, bpp);
    vk_unlock();
    return ok;
}

static void vk_present_sync_entry(void)
{
    vk_lock_game();
    vk_present_sync();
    vk_unlock();
}

static Nv2aBackend s_backend = {
    vk_clear_entry, vk_draw_entry, vk_flip_entry, vk_sync_entry, NV2A_BACKEND_CAP_PROGRAM | NV2A_BACKEND_CAP_FFP,
    vk_cpu_access_entry, vk_copy_entry
};

void pso_vk_backend_register(void)
{
    nv2a_backend_register_with_present_sync(&s_backend, vk_present_sync_entry);
    guest_frame_set_provider(vk_present_frame);
    guest_frame_set_interp_pixels(vk_render_interp);
    scale_xy(&s_fx, &s_fy);
    fprintf(stderr, "[VK] Vulkan back end registered (step 3: vertex work on the GPU)\n");
}
