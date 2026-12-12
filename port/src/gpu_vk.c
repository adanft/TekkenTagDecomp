/*
 * The Vulkan 1.1 device (gpu.h): what gs_hw.c asks of a GPU, in Vulkan. Vulkan is loaded through SDL 3
 * (SDL_Vulkan_GetVkGetInstanceProcAddr, passed in GpuInit); nothing links against the Vulkan loader.
 *
 * How the GL-shaped calls become Vulkan:
 *   - Commands are recorded into one command buffer per frame slot (FRAMES of them in flight). A slot is submitted at
 *     the window's swap, at a read back (which waits for it) and when its parameter ring or descriptor pool fills.
 *   - A target is a render pass begun lazily at the first draw or clear and ended by anything that needs the images
 *     outside it (a transfer, a layout change of a sampled texture, another target). Images track their layout; a
 *     change is one barrier that waits only for the stages and accesses of the old layout's uses (layout_use).
 *   - A program and the fixed-function state are a pipeline, made on first use and kept (with a VkPipelineCache).
 *   - Parameters go into a ring of uniform memory per slot, bound with a dynamic offset; samplers and the state
 *     record's texel buffer are one descriptor set, written again only when a binding changes.
 *   - Rings the emulation writes unsynchronised (vertices, state records) are host-visible buffers, two per ring:
 *     a wrap ("fresh") moves to the other one once the GPU is done with it.
 *
 * Integer only, like the GS path: the API's float fields (viewports, line width, priorities, clear colours) are
 * written as bit patterns, and the timestamp period is read as one.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>
#include "gpu.h"

#define memset __builtin_memset
#define memcpy __builtin_memcpy
#define memcmp __builtin_memcmp

/* ------------------------------------------------------------------------------------------------ the API */

/* clang-format off */
#define VK_GLOBAL(X) \
    X(vkCreateInstance) \
    X(vkEnumerateInstanceLayerProperties)
#define VK_INSTANCE(X) \
    X(vkDestroyInstance) \
    X(vkEnumeratePhysicalDevices) \
    X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceFeatures) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkGetPhysicalDeviceMemoryProperties) \
    X(vkGetPhysicalDeviceFormatProperties) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) \
    X(vkCreateDevice) \
    X(vkGetDeviceProcAddr) \
    X(vkDestroySurfaceKHR) \
    X(vkEnumerateDeviceExtensionProperties) \
    X(vkGetPhysicalDeviceFeatures2)
#define VK_DEVICE(X) \
    X(vkDestroyDevice) \
    X(vkGetDeviceQueue) \
    X(vkCreateCommandPool) \
    X(vkAllocateCommandBuffers) \
    X(vkBeginCommandBuffer) \
    X(vkEndCommandBuffer) \
    X(vkResetCommandBuffer) \
    X(vkQueueSubmit) \
    X(vkQueueWaitIdle) \
    X(vkDeviceWaitIdle) \
    X(vkCreateFence) \
    X(vkWaitForFences) \
    X(vkResetFences) \
    X(vkCreateSemaphore) \
    X(vkCreateImage) \
    X(vkDestroyImage) \
    X(vkGetImageMemoryRequirements) \
    X(vkAllocateMemory) \
    X(vkFreeMemory) \
    X(vkBindImageMemory) \
    X(vkCreateImageView) \
    X(vkDestroyImageView) \
    X(vkCreateBuffer) \
    X(vkDestroyBuffer) \
    X(vkGetBufferMemoryRequirements) \
    X(vkBindBufferMemory) \
    X(vkMapMemory) \
    X(vkCreateBufferView) \
    X(vkDestroyBufferView) \
    X(vkCreateSampler) \
    X(vkCreateShaderModule) \
    X(vkCreateDescriptorSetLayout) \
    X(vkCreatePipelineLayout) \
    X(vkCreateDescriptorPool) \
    X(vkResetDescriptorPool) \
    X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) \
    X(vkCreateRenderPass) \
    X(vkCreateFramebuffer) \
    X(vkDestroyFramebuffer) \
    X(vkCreateGraphicsPipelines) \
    X(vkCreatePipelineCache) \
    X(vkGetPipelineCacheData) \
    X(vkCmdBeginRenderPass) \
    X(vkCmdEndRenderPass) \
    X(vkCmdBindPipeline) \
    X(vkCmdBindDescriptorSets) \
    X(vkCmdBindVertexBuffers) \
    X(vkCmdSetViewport) \
    X(vkCmdSetScissor) \
    X(vkCmdDraw) \
    X(vkCmdClearAttachments) \
    X(vkCmdClearColorImage) \
    X(vkCmdPipelineBarrier) \
    X(vkCmdCopyBufferToImage) \
    X(vkCmdCopyImageToBuffer) \
    X(vkCmdCopyImage) \
    X(vkCmdBlitImage) \
    X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) \
    X(vkGetSwapchainImagesKHR) \
    X(vkAcquireNextImageKHR) \
    X(vkQueuePresentKHR) \
    X(vkCreateQueryPool) \
    X(vkCmdResetQueryPool) \
    X(vkCmdWriteTimestamp) \
    X(vkGetQueryPoolResults)
/* clang-format on */

static PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
#define X(f) static PFN_##f f;
VK_GLOBAL(X)
VK_INSTANCE(X)
VK_DEVICE(X)
#undef X

/* ------------------------------------------------------------------------------------------------ limits */

#define FRAMES        3 /* command buffers in flight (a picture is two: its GS work, then the window's) */
#define MAX_TEX       4096
#define MAX_BUF       16
#define MAX_FB        64
#define MAX_PROG      32
#define MAX_SLOTS     16
#define PIPE_SLOTS    2048       /* the pipeline table (open addressing) */
#define UBO_BYTES     (8u << 20) /* parameter ring per frame slot */
#define DESC_SETS     8192       /* descriptor sets per frame slot */
#define STAGING_BYTES (32u << 20)
#define MAX_SWAP      8
#define MAX_DEFER     512

/* The stages that touch a swapchain image (the picture's blit and clear, the overlay): those wait for its
   acquisition. Only the window's commands are in that submission (acquire() submits the GS work before), so the
   GPU runs a picture's targets without waiting for the display to free an image. */
#define SWAP_STAGES (VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT)

/* ------------------------------------------------------------------------------------------------ state */

typedef struct {
    VkImage img;
    VkImageView view;
    VkDeviceMemory mem;
    VkImageLayout layout;
    uint8_t fmt, used, filter, wrap;
    uint32_t levels;
    int w, h;
    uint32_t gen; /* bumped when its view changes (descriptor keys) */
} VTex;

typedef struct {
    VkBuffer buf[2];
    VkDeviceMemory mem[2];
    uint8_t *map[2];
    VkBufferView view[2];
    uint64_t lastUse[2]; /* the submission that last read it */
    int cur, usage, mapped;
    size_t bytes;
} VBuf;

typedef struct {
    VkShaderModule vs, fs;
    const GpuProgram *desc;
    uint8_t *last; /* the parameters last put in the ring, at lastAt in submission lastSerial */
    uint32_t lastAt;
    uint64_t lastSerial;
} VProg;

typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkDescriptorPool pool;
    VkBuffer ubo;
    VkDeviceMemory uboMem;
    uint8_t *uboMap;
    uint32_t uboAt, sets;
    VkSemaphore acquired, done;
    int presenting;  /* a swapchain image is acquired for this slot */
    uint64_t serial; /* the submission it holds */
} VFrame;

typedef struct {
    uint64_t key[2];
    VkPipeline pipe;
} VPipe;

static GpuInit sInit; /* a copy: the caller's lives on its stack */
static const GpuInit *sIn = &sInit;
static VkInstance sInstance;
static VkSurfaceKHR sSurface;
static VkPhysicalDevice sPhys;
static VkPhysicalDeviceProperties sProps;
static VkPhysicalDeviceMemoryProperties sMemProps;
static VkDevice sDev;
static VkQueue sQueue;
static uint32_t sFamily;
static VkCommandPool sPool;
static VFrame sFrame[FRAMES];
static int sSlot;
static uint64_t sSerial = 1, sDone; /* submissions made, and the newest known finished */
static VkDescriptorSetLayout sSetLayout;
static VkPipelineLayout sPipeLayout;
static VkPipelineCache sPipeCache;
static VkSampler sSampler[3][2]; /* by filter, wrap */
/* MAX_TEX entries, allocated by vk_init: not in the program image, which must stay inside the state hash's window for
   host addresses (plat_state.c HOST_HI) */
static VTex *sTex;
static VBuf sBuf[MAX_BUF];
static VProg sProg[MAX_PROG];
static VPipe sPipe[PIPE_SLOTS];
static uint8_t sSlotKind[MAX_SLOTS]; /* 0 float sampler, 1 integer sampler, 2 texel buffer */
static int sNslots;

/* what the emulation set */
static GpuTex sBound[MAX_SLOTS];
static GpuBuf sBoundBuf[MAX_SLOTS], sVerts[GPU_LAYOUTS];
static GpuTex sWantC, sWantZ;
static int sProgId = -1;
static const void *sParams;
static GpuState sState;
static VkViewport sViewport;
static VkRect2D sScissor;
static int sScissorOn;

/* what is recorded */
static struct {
    int active;
    GpuTex c, z;
    VkRenderPass rp;
    uint32_t w, h;
    int rpClass;
} sPass;
static struct {
    GpuTex c, z;
    VkFramebuffer fb;
} sFb[MAX_FB];
static VkRenderPass sRp[GPU_FORMATS + 1][GPU_FORMATS + 1]; /* by colour format + 1, depth format + 1 (0: none) */
static VkDescriptorSet sSet;
static uint64_t sSetKey[MAX_SLOTS + 1];
static int sSetValid;
/* What the command buffer has bound (dynamic state persists across pipelines that declare it dynamic) */
static struct {
    VkPipeline pipe;
    VkDescriptorSet set;
    uint32_t setOff;
    VkBuffer vbuf;
    int haveView;
    VkViewport view;
    VkRect2D scissor;
    int z[3]; /* depth test, write, compare op (extended dynamic state); -1: not set */
} sCmd;

/* VK_EXT_extended_dynamic_state: depth test, write and compare op set per draw, not baked into pipelines (fewer
   pipelines: each is a full shader compile on some drivers, ~0.4 s on an Intel UHD). TTT_VK_EDS=0: off. */
static int sEds;
static PFN_vkCmdSetDepthTestEnableEXT vkCmdSetDepthTestEnableEXT;
static PFN_vkCmdSetDepthWriteEnableEXT vkCmdSetDepthWriteEnableEXT;
static PFN_vkCmdSetDepthCompareOpEXT vkCmdSetDepthCompareOpEXT;

/* The command buffer's bindings unknown: bound again at the next draw. */
static void cmd_state_lost(void) {
    memset(&sCmd, 0, sizeof sCmd);
    sCmd.z[0] = sCmd.z[1] = sCmd.z[2] = -1;
}

/* dummies for empty slots: a float and an integer 1 x 1 texture, a texel buffer */
static GpuTex sDummyF, sDummyU;
static GpuBuf sDummyBuf;

/* the window */
static VkSwapchainKHR sSwap;
static VkImage sSwapImg[MAX_SWAP];
static VkImageView sSwapView[MAX_SWAP];
static VkFramebuffer sSwapFb[MAX_SWAP];
static VkImageLayout sSwapLayout[MAX_SWAP];
static VkRenderPass sRpWindow;                               /* the window as a target (the overlay), LOAD */
#define WINDOW_CLASS ((GPU_FORMATS + 1) * (GPU_FORMATS + 1)) /* its render pass class in pipeline keys */
static uint32_t sSwapN, sSwapIndex, sSwapW, sSwapH;
static int sSwapAskW, sSwapAskH; /* the window size the swapchain was made for (the driver may give another) */
static VkFormat sSwapFmt;
static VkPresentModeKHR sPresentMode;
static VkPresentModeKHR sModes[8]; /* the surface's present modes */
static uint32_t sNmodes;
static int sSwapStale;

/* staging and read back */
static VkBuffer sStage, sReadBuf;
static VkDeviceMemory sStageMem, sReadMem;
static uint8_t *sStageMap, *sReadMap;
static size_t sStageAt, sReadBytes;
static uint64_t sStageSerial; /* the submission that last read the staging ring before it wrapped */

static struct {
    void (*fn)(uint64_t a, uint64_t b);
    uint64_t a, b, serial;
} sDefer[MAX_DEFER];
static int sNdefer;

static uint32_t sUploads[2];
/* The shutdown's report; the window thread's waits (ns): for a frame slot, a read back, a swapchain image, the
   queue's present. */
static struct {
    uint64_t passes, barriers, submits, sets;
    uint64_t slotNs, readNs, acquireNs, presentNs, submitNs, submitWinNs;
} sCount;

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static char sDescribe[256], sGpuInfo[192];
static uint32_t sUboAlign;

static const VkFormat kVkFmt[GPU_FORMATS] = {VK_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R16_UINT, VK_FORMAT_R16G16B16A16_SFLOAT,
                                             VK_FORMAT_D32_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM};
static const int kBpp[GPU_FORMATS] = {4, 2, 8, 4, 4};

/* ------------------------------------------------------------------------------------------------ helpers */

/* The IEEE single bits of a small integer (exact below 2^24), written into a float field without float arithmetic. */
static uint32_t f32_bits(int v) {
    uint32_t s = 0, m;
    int e = 0;
    if (v == 0) {
        return 0;
    }
    if (v < 0) {
        s = 0x80000000u;
        v = -v;
    }
    m = (uint32_t)v;
    while (m >= (1u << 24)) {
        m >>= 1;
        e++;
    }
    while (m < (1u << 23)) {
        m <<= 1;
        e--;
    }
    return s | (uint32_t)(127 + 23 + e) << 23 | (m & 0x7FFFFFu);
}
static void set_f32(void *field, int v) {
    uint32_t b = f32_bits(v);
    memcpy(field, &b, 4);
}

static int fail(char *why, int whylen, const char *what, VkResult r) {
    snprintf(why, (size_t)whylen, "%s (VkResult %d)", what, (int)r);
    return 0;
}

static uint32_t mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    uint32_t i;
    for (i = 0; i < sMemProps.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (sMemProps.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

static int buffer(size_t bytes, VkBufferUsageFlags usage, int host, VkBuffer *b, VkDeviceMemory *m, uint8_t **map) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    VkMemoryRequirements req;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    bi.size = bytes;
    bi.usage = usage;
    if (vkCreateBuffer(sDev, &bi, NULL, b) != VK_SUCCESS) {
        return 0;
    }
    vkGetBufferMemoryRequirements(sDev, *b, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type(req.memoryTypeBits,
                                  host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                       : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(sDev, &ai, NULL, m) != VK_SUCCESS) {
        vkDestroyBuffer(sDev, *b, NULL);
        return 0;
    }
    vkBindBufferMemory(sDev, *b, *m, 0);
    if (map != NULL && vkMapMemory(sDev, *m, 0, VK_WHOLE_SIZE, 0, (void **)map) != VK_SUCCESS) {
        return 0;
    }
    return 1;
}

static VkCommandBuffer cmd(void) {
    return sFrame[sSlot].cmd;
}

static void device_idle(void);

/* Done with a resource once the GPU finishes the current submission. */
static void defer(void (*fn)(uint64_t, uint64_t), uint64_t a, uint64_t b) {
    if (sNdefer == MAX_DEFER) {
        device_idle();
        while (sNdefer > 0) {
            sNdefer--;
            sDefer[sNdefer].fn(sDefer[sNdefer].a, sDefer[sNdefer].b);
        }
    }
    sDefer[sNdefer].fn = fn;
    sDefer[sNdefer].a = a;
    sDefer[sNdefer].b = b;
    sDefer[sNdefer].serial = sSerial;
    sNdefer++;
}

static void run_deferred(void) {
    int i = 0;
    while (i < sNdefer) {
        if (sDefer[i].serial <= sDone) {
            sDefer[i].fn(sDefer[i].a, sDefer[i].b);
            sDefer[i] = sDefer[--sNdefer];
        } else {
            i++;
        }
    }
}

/* ------------------------------------------------------------------------------------------------ submissions */

static void pass_end(void);
static void queries_reset(void);
static void wait_frame(const VFrame *f);

static void frame_begin(void) {
    VFrame *f = &sFrame[sSlot];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    uint64_t t0 = now_ns();
    wait_frame(f);
    sCount.slotNs += now_ns() - t0;
    if (f->serial > sDone) {
        sDone = f->serial;
    }
    run_deferred();
    vkResetFences(sDev, 1, &f->fence);
    vkResetCommandBuffer(f->cmd, 0);
    vkResetDescriptorPool(sDev, f->pool, 0);
    f->uboAt = 0;
    f->sets = 0;
    f->serial = sSerial;
    sSetValid = 0;
    cmd_state_lost();
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f->cmd, &bi);
    queries_reset();
}

/* ------------------------------------------------------------------------------------------------ the submission
   thread. vkQueueSubmit can take milliseconds in a driver (about 5 ms a call on Intel's Windows driver, 6 s of a
   fight), during which the window thread would carry out no GS command; GL's drivers submit on a thread of their
   own. So the window thread records and hands each submission (and the present that follows it) to this thread,
   which makes them in order. TTT_VK_THREAD=0: the window thread submits itself. The swapchain is used under
   sSwapLock; vkDeviceWaitIdle only once the thread is idle (device_idle). */
typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore wait, signal; /* writing a swapchain image: its acquisition, the commands' end (else null) */
    int present;              /* then present the image */
    uint32_t image;
} SubJob;
#define SUB_JOBS 8 /* (at most FRAMES are ever queued: a slot is reused only once its fence is signalled) */
static SubJob sJob[SUB_JOBS];
static uint64_t sJobHead, sJobTail; /* one job per submission: tail is the last serial handed to Vulkan */
static int sSubOn, sSubStop;
static pthread_t sSubThread;
static pthread_mutex_t sSubLock = PTHREAD_MUTEX_INITIALIZER, sSwapLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sSubWake = PTHREAD_COND_INITIALIZER, sSubIdle = PTHREAD_COND_INITIALIZER;

void Port_Fatal(int code, const char *msg); /* plat_crash.c */

static void check_submission(const char *op, VkResult r) {
    if (r != VK_SUCCESS) {
        char msg[128];
        fail(msg, sizeof msg, op, r);
        Port_Fatal(1, msg);
    }
}

/* On AMD Windows a wait on a reset but not yet submitted fence returned VK_TIMEOUT even with UINT64_MAX.
   Wait for this slot's handoff first, not for later jobs or for the whole device to go idle. */
static void wait_frame(const VFrame *f) {
    if (sSubOn) {
        pthread_mutex_lock(&sSubLock);
        while (sJobTail < f->serial) {
            pthread_cond_wait(&sSubIdle, &sSubLock);
        }
        pthread_mutex_unlock(&sSubLock);
    }
    check_submission("vkWaitForFences", vkWaitForFences(sDev, 1, &f->fence, VK_TRUE, UINT64_MAX));
}

static void run_job(const SubJob *j) {
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    VkPipelineStageFlags stage = SWAP_STAGES;
    uint64_t t0 = now_ns();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &j->cmd;
    if (j->wait != VK_NULL_HANDLE) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &j->wait;
        si.pWaitDstStageMask = &stage;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &j->signal;
    }
    check_submission("vkQueueSubmit", vkQueueSubmit(sQueue, 1, &si, j->fence));
    *(j->wait != VK_NULL_HANDLE ? &sCount.submitWinNs : &sCount.submitNs) += now_ns() - t0;
    if (j->present) {
        VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        VkResult r;
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &j->signal;
        pi.swapchainCount = 1;
        pi.pSwapchains = &sSwap;
        pi.pImageIndices = &j->image;
        t0 = now_ns();
        pthread_mutex_lock(&sSwapLock);
        r = vkQueuePresentKHR(sQueue, &pi);
        pthread_mutex_unlock(&sSwapLock);
        sCount.presentNs += now_ns() - t0;
        if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) {
            __atomic_store_n(&sSwapStale, 1, __ATOMIC_RELAXED);
        }
    }
}

static void *sub_main(void *arg) {
    (void)arg;
    pthread_mutex_lock(&sSubLock);
    for (;;) {
        SubJob j;
        while (sJobHead == sJobTail && !sSubStop) {
            pthread_cond_wait(&sSubWake, &sSubLock);
        }
        if (sJobHead == sJobTail) {
            break; /* (stopping, and nothing left) */
        }
        j = sJob[sJobTail % SUB_JOBS];
        pthread_mutex_unlock(&sSubLock);
        run_job(&j);
        pthread_mutex_lock(&sSubLock);
        sJobTail++;
        pthread_cond_broadcast(&sSubIdle);
    }
    pthread_mutex_unlock(&sSubLock);
    return NULL;
}

static void sub_push(const SubJob *j) {
    if (!sSubOn) {
        run_job(j);
        return;
    }
    pthread_mutex_lock(&sSubLock);
    sJob[sJobHead % SUB_JOBS] = *j;
    sJobHead++;
    pthread_cond_signal(&sSubWake);
    pthread_mutex_unlock(&sSubLock);
}

/* The GPU idle, with nothing left for the submission thread (before destroying what submissions may use). */
static void device_idle(void) {
    pthread_mutex_lock(&sSubLock);
    while (sJobHead != sJobTail) {
        pthread_cond_wait(&sSubIdle, &sSubLock);
    }
    vkDeviceWaitIdle(sDev);
    pthread_mutex_unlock(&sSubLock);
}

static void sub_start(void) {
    const char *e = getenv("TTT_VK_THREAD");
    sJobHead = sJobTail = 0;
    sSubStop = 0;
    sSubOn = (e == NULL || strcmp(e, "0") != 0) && pthread_create(&sSubThread, NULL, sub_main, NULL) == 0;
}

static void sub_stop(void) {
    if (sSubOn) {
        pthread_mutex_lock(&sSubLock);
        sSubStop = 1;
        pthread_cond_signal(&sSubWake);
        pthread_mutex_unlock(&sSubLock);
        pthread_join(sSubThread, NULL);
        sSubOn = 0;
    }
}

/* Submits the slot's commands (waiting for the acquired swapchain image and signalling `done` when presenting, then
   presenting it when `present`) and moves to the next slot. wait: until the GPU has run them. */
static void submit_present(int wait, int present) {
    VFrame *f = &sFrame[sSlot];
    SubJob j;
    pass_end();
    vkEndCommandBuffer(f->cmd);
    memset(&j, 0, sizeof j);
    j.cmd = f->cmd;
    j.fence = f->fence;
    if (f->presenting) {
        j.present = present;
        j.wait = f->acquired;
        j.signal = f->done;
        j.image = sSwapIndex;
    }
    sub_push(&j);
    sCount.submits++;
    if (wait) {
        uint64_t t0 = now_ns();
        wait_frame(f);
        sCount.readNs += now_ns() - t0;
        sDone = f->serial;
    }
    sSerial++;
    sSlot = (sSlot + 1) % FRAMES;
    frame_begin();
}

static void submit(int wait) {
    submit_present(wait, 0);
}

/* ------------------------------------------------------------------------------------------------ images */

static VkImageAspectFlags aspect(int fmt) {
    return fmt == GPU_DEPTH32F ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

/* What an image in a layout is used by: the stages and accesses a layout change waits for (as the old layout) or
   holds back (as the new one). Only these, so the GPU does not drain between unrelated work. */
static void layout_use(VkImageLayout l, VkPipelineStageFlags *stage, VkAccessFlags *access) {
    switch (l) {
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = VK_ACCESS_TRANSFER_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = VK_ACCESS_TRANSFER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        *access = VK_ACCESS_SHADER_READ_BIT;
        break;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        *access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        *access = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        break;
    case VK_IMAGE_LAYOUT_PRESENT_SRC_KHR:
        *stage = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
        *access = 0;
        break;
    default: /* UNDEFINED: nothing to wait for */
        *stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        *access = 0;
        break;
    }
}

/* A change of an image's layout: from -> to; swap: a swapchain image (from UNDEFINED: just acquired). */
static void layout_barrier(VkImage img, VkImageAspectFlags asp, VkImageLayout from, VkImageLayout to, int swap) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    VkPipelineStageFlags src, dst;
    layout_use(from, &src, &b.srcAccessMask);
    layout_use(to, &dst, &b.dstAccessMask);
    if (swap && from == VK_IMAGE_LAYOUT_UNDEFINED) {
        src = SWAP_STAGES; /* a swapchain image just acquired: after the semaphore's wait at those stages */
    }
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = asp;
    b.subresourceRange.levelCount = VK_REMAINING_MIP_LEVELS;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd(), src, dst, 0, 0, NULL, 0, NULL, 1, &b);
}

/* Transfer writes into an image after earlier ones (uploads one after another may overlap). */
static void transfer_after_transfer(void) {
    VkMemoryBarrier b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b, 0, NULL, 0,
                         NULL);
}

/* An image ready for a use: a layout change when the use changes; transfer
   writes after transfer writes wait for them (the other uses that write, attachments, are ordered by the render
   pass's external dependency). */
static void barrier(VTex *t, VkImageLayout to) {
    if (t->layout == to) {
        if (to == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            transfer_after_transfer();
        }
        return;
    }
    layout_barrier(t->img, aspect(t->fmt), t->layout, to, 0);
    t->layout = to;
    sCount.barriers++;
}

static void free_image(uint64_t a, uint64_t b) {
    VTex t;
    memcpy(&t, (void *)(uintptr_t)a, sizeof t);
    free((void *)(uintptr_t)a);
    (void)b;
    vkDestroyImageView(sDev, t.view, NULL);
    vkDestroyImage(sDev, t.img, NULL);
    vkFreeMemory(sDev, t.mem, NULL);
}

static void free_framebuffer(uint64_t a, uint64_t b) {
    (void)b;
    vkDestroyFramebuffer(sDev, (VkFramebuffer)(uintptr_t)a, NULL);
}

/* Room in the staging ring for `bytes`; returns its offset (the ring wraps once the GPU is done with its start). */
static size_t stage_alloc(size_t bytes) {
    size_t at = (sStageAt + 15) & ~(size_t)15;
    if (at + bytes > STAGING_BYTES) {
        if (sStageSerial >= sDone) {
            submit(1); /* everything recorded so far reads the ring: let it finish before writing over it */
        }
        at = 0;
        sStageSerial = sSerial;
    }
    sStageAt = at + bytes;
    return at;
}

static void upload_rect(VTex *t, int x, int y, int w, int h, const void *data) {
    size_t bytes = (size_t)w * h * kBpp[t->fmt], at;
    VkBufferImageCopy r;
    pass_end();
    if (bytes > STAGING_BYTES) {
        return; /* (none so large: the largest is 4 MB, GS memory's mirror) */
    }
    at = stage_alloc(bytes);
    memcpy(sStageMap + at, data, bytes);
    memset(&r, 0, sizeof r);
    r.bufferOffset = at;
    r.imageSubresource.aspectMask = aspect(t->fmt);
    r.imageSubresource.layerCount = 1;
    r.imageOffset.x = x;
    r.imageOffset.y = y;
    r.imageExtent.width = (uint32_t)w;
    r.imageExtent.height = (uint32_t)h;
    r.imageExtent.depth = 1;
    barrier(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyBufferToImage(cmd(), sStage, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    /* (left for writing: the next use changes the layout, so uploads one after another change none) */
}

static GpuTex vk_tex_create(GpuFormat f, int w, int h, const void *data) {
    GpuTex i;
    VTex *t;
    VkImageCreateInfo ii = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    VkMemoryRequirements req;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    uint32_t levels = 1;
    for (i = 1; i < MAX_TEX && sTex[i].used; i++) {
    }
    if (i == MAX_TEX) {
        return 0;
    }
    t = &sTex[i];
    if (f == GPU_RGBA8 && data != NULL) { /* texture pack replacements may get mipmaps */
        int m = w > h ? w : h;
        while (m > 1) {
            m >>= 1;
            levels++;
        }
    }
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = kVkFmt[f];
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = levels;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
               (f == GPU_DEPTH32F ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(sDev, &ii, NULL, &t->img) != VK_SUCCESS) {
        return 0;
    }
    vkGetImageMemoryRequirements(sDev, t->img, &req);
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vkAllocateMemory(sDev, &ai, NULL, &t->mem) != VK_SUCCESS) {
        vkDestroyImage(sDev, t->img, NULL);
        return 0;
    }
    vkBindImageMemory(sDev, t->img, t->mem, 0);
    vi.image = t->img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = kVkFmt[f];
    vi.subresourceRange.aspectMask = aspect(f);
    vi.subresourceRange.levelCount = levels;
    vi.subresourceRange.layerCount = 1;
    vkCreateImageView(sDev, &vi, NULL, &t->view);
    t->used = 1;
    t->fmt = (uint8_t)f;
    t->w = w;
    t->h = h;
    t->levels = levels;
    t->filter = GPU_NEAREST;
    t->wrap = GPU_CLAMP;
    t->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    t->gen++;
    pass_end();
    if (f == GPU_DEPTH32F) { /* a known start, as GL's drivers give: zero */
        VkClearDepthStencilValue z;
        VkImageSubresourceRange r = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        memset(&z, 0, sizeof z);
        barrier(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        /* (a depth image is cleared through its own command) */
        {
            PFN_vkCmdClearDepthStencilImage clearZ =
                    (PFN_vkCmdClearDepthStencilImage)vkGetDeviceProcAddr(sDev, "vkCmdClearDepthStencilImage");
            clearZ(cmd(), t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &z, 1, &r);
        }
    } else {
        VkClearColorValue c;
        VkImageSubresourceRange r = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 1};
        memset(&c, 0, sizeof c);
        barrier(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        vkCmdClearColorImage(cmd(), t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &r);
    }
    if (data != NULL) {
        upload_rect(t, 0, 0, w, h, data);
    }
    return i;
}

static void vk_tex_destroy(GpuTex i) {
    VTex *copy;
    int k;
    if (i == 0 || !sTex[i].used) {
        return;
    }
    if (sPass.active && (sPass.c == i || sPass.z == i)) {
        pass_end();
    }
    for (k = 0; k < MAX_FB; k++) {
        if (sFb[k].fb != VK_NULL_HANDLE && (sFb[k].c == i || sFb[k].z == i)) {
            defer(free_framebuffer, (uint64_t)(uintptr_t)sFb[k].fb, 0);
            sFb[k].fb = VK_NULL_HANDLE;
        }
    }
    for (k = 0; k < MAX_SLOTS; k++) {
        if (sBound[k] == i) {
            sBound[k] = 0;
        }
    }
    copy = malloc(sizeof *copy);
    if (copy != NULL) {
        memcpy(copy, &sTex[i], sizeof *copy);
        defer(free_image, (uint64_t)(uintptr_t)copy, 0);
    }
    {
        uint32_t gen = sTex[i].gen;
        memset(&sTex[i], 0, sizeof sTex[i]);
        sTex[i].gen = gen + 1;
    }
    sSetValid = 0;
}

static void vk_tex_sampling(GpuTex i, int filter, int wrap) {
    sTex[i].filter = (uint8_t)filter;
    sTex[i].wrap = (uint8_t)wrap;
    sTex[i].gen++;
    sSetValid = 0;
}

static void vk_tex_upload(GpuTex i, int x, int y, int w, int h, const void *data) {
    sUploads[1]++;
    upload_rect(&sTex[i], x, y, w, h, data);
}

static void vk_tex_mipmaps(GpuTex i) {
    VTex *t = &sTex[i];
    uint32_t l;
    int w = t->w, h = t->h;
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    pass_end();
    barrier(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    for (l = 1; l < t->levels; l++) {
        VkImageBlit r;
        int nw = w > 1 ? w / 2 : 1, nh = h > 1 ? h / 2 : 1;
        b.subresourceRange.baseMipLevel = l - 1;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL,
                             0, NULL, 1, &b);
        memset(&r, 0, sizeof r);
        r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        r.srcSubresource.mipLevel = l - 1;
        r.dstSubresource.mipLevel = l;
        r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
        r.srcOffsets[1].x = w;
        r.srcOffsets[1].y = h;
        r.srcOffsets[1].z = 1;
        r.dstOffsets[1].x = nw;
        r.dstOffsets[1].y = nh;
        r.dstOffsets[1].z = 1;
        vkCmdBlitImage(cmd(), t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, t->img,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_LINEAR);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        vkCmdPipelineBarrier(cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL,
                             0, NULL, 1, &b);
        w = nw;
        h = nh;
    }
}

/* ------------------------------------------------------------------------------------------------ buffers */

static int buf_half(VBuf *v, int k) {
    VkBufferUsageFlags u = (v->usage & GPU_BUF_TEXEL ? VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT : 0) |
                           (v->usage & GPU_BUF_VERTEX ? VK_BUFFER_USAGE_VERTEX_BUFFER_BIT : 0);
    if (!buffer(v->bytes, u, 1, &v->buf[k], &v->mem[k], &v->map[k])) {
        return 0;
    }
    if (v->usage & GPU_BUF_TEXEL) {
        VkBufferViewCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        bi.buffer = v->buf[k];
        bi.format = VK_FORMAT_R32G32B32A32_UINT;
        bi.range = VK_WHOLE_SIZE;
        if (vkCreateBufferView(sDev, &bi, NULL, &v->view[k]) != VK_SUCCESS) {
            return 0;
        }
    }
    return 1;
}

static GpuBuf vk_buf_create(size_t bytes, int usage) {
    GpuBuf i;
    VBuf *v;
    for (i = 1; i < MAX_BUF && sBuf[i].bytes != 0; i++) {
    }
    if (i == MAX_BUF) {
        return 0;
    }
    v = &sBuf[i];
    v->bytes = bytes;
    v->usage = usage;
    if (!buf_half(v, 0) || !buf_half(v, 1)) {
        return 0;
    }
    return i;
}

static void *vk_buf_map(GpuBuf i, size_t at, size_t bytes, int fresh) {
    VBuf *v = &sBuf[i];
    (void)bytes;
    if (fresh) { /* the other half, once the GPU no longer reads it */
        int k = v->cur ^ 1;
        if (v->lastUse[k] >= sDone) {
            if (v->lastUse[k] == sSerial) {
                submit(1);
            } else {
                device_idle();
                sDone = sSerial - 1;
            }
        }
        v->cur = k;
        sSetValid = 0;
    }
    v->lastUse[v->cur] = sSerial;
    return v->map[v->cur] + at;
}

static void vk_buf_unmap(GpuBuf i) {
    (void)i; /* (coherent and mapped for good) */
}

static void vk_bind_tex(int slot, GpuTex t) {
    if (sBound[slot] != t) {
        sBound[slot] = t;
        sSetValid = 0;
    }
}

static void vk_bind_texel_buf(int slot, GpuBuf b) {
    sBoundBuf[slot] = b;
    sSetValid = 0;
}

static void vk_bind_vertices(GpuBuf b, int layout) {
    if (layout > GPU_LAYOUT_NONE && layout < GPU_LAYOUTS) {
        sVerts[layout] = b;
    }
}

/* ------------------------------------------------------------------------------------------------ render passes */

static VkRenderPass render_pass(int cf, int zf) {
    VkAttachmentDescription a[2];
    VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference zr = {0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sp;
    VkRenderPassCreateInfo ri = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    uint32_t n = 0;
    if (sRp[cf + 1][zf + 1] != VK_NULL_HANDLE) {
        return sRp[cf + 1][zf + 1];
    }
    memset(a, 0, sizeof a);
    memset(&sp, 0, sizeof sp);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (cf >= 0) {
        a[n].format = kVkFmt[cf];
        a[n].samples = VK_SAMPLE_COUNT_1_BIT;
        a[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = a[n].finalLayout = cr.layout;
        cr.attachment = n++;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &cr;
    }
    if (zf >= 0) {
        a[n].format = kVkFmt[zf];
        a[n].samples = VK_SAMPLE_COUNT_1_BIT;
        a[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[n].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a[n].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a[n].initialLayout = a[n].finalLayout = zr.layout;
        zr.attachment = n++;
        sp.pDepthStencilAttachment = &zr;
    }
    ri.attachmentCount = n;
    ri.pAttachments = a;
    ri.subpassCount = 1;
    ri.pSubpasses = &sp;
    { /* the attachments' writes of earlier passes before this one's use of them (layout changes have their own) */
        static const VkSubpassDependency kDep = {
                VK_SUBPASS_EXTERNAL,
                0,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                        VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                0};
        ri.dependencyCount = 1;
        ri.pDependencies = &kDep;
    }
    vkCreateRenderPass(sDev, &ri, NULL, &sRp[cf + 1][zf + 1]);
    return sRp[cf + 1][zf + 1];
}

static VkFramebuffer framebuffer(GpuTex c, GpuTex z, VkRenderPass rp, uint32_t *w, uint32_t *h) {
    VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
    VkImageView views[2];
    int k, free_ = -1;
    uint32_t n = 0;
    *w = (uint32_t)(c ? sTex[c].w : sTex[z].w);
    *h = (uint32_t)(c ? sTex[c].h : sTex[z].h);
    if (c && z) {
        *w = *w < (uint32_t)sTex[z].w ? *w : (uint32_t)sTex[z].w;
        *h = *h < (uint32_t)sTex[z].h ? *h : (uint32_t)sTex[z].h;
    }
    for (k = 0; k < MAX_FB; k++) {
        if (sFb[k].fb != VK_NULL_HANDLE && sFb[k].c == c && sFb[k].z == z) {
            return sFb[k].fb;
        }
        if (sFb[k].fb == VK_NULL_HANDLE && free_ < 0) {
            free_ = k;
        }
    }
    if (free_ < 0) { /* full: start again */
        for (k = 0; k < MAX_FB; k++) {
            defer(free_framebuffer, (uint64_t)(uintptr_t)sFb[k].fb, 0);
            sFb[k].fb = VK_NULL_HANDLE;
        }
        free_ = 0;
    }
    if (c) {
        views[n++] = sTex[c].view;
    }
    if (z) {
        views[n++] = sTex[z].view;
    }
    fi.renderPass = rp;
    fi.attachmentCount = n;
    fi.pAttachments = views;
    fi.width = *w;
    fi.height = *h;
    fi.layers = 1;
    vkCreateFramebuffer(sDev, &fi, NULL, &sFb[free_].fb);
    sFb[free_].c = c;
    sFb[free_].z = z;
    return sFb[free_].fb;
}

static void pass_end(void) {
    if (sPass.active) {
        vkCmdEndRenderPass(cmd());
        sPass.active = 0;
    }
}

static int acquire(void);
static void swap_layout(VkImageLayout to);

static int pass_class(int cf, int zf) {
    return cf < 0 && zf < 0 ? WINDOW_CLASS : (cf + 1) * (GPU_FORMATS + 1) + zf + 1;
}

static void pass_begin(void) {
    VkRenderPassBeginInfo bi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    int cf = sWantC ? sTex[sWantC].fmt : -1, zf = sWantZ ? sTex[sWantZ].fmt : -1;
    if (!sWantC && !sWantZ) { /* the window: its swapchain image (acquired now if present() has not) */
        if (!acquire()) {
            return;
        }
        swap_layout(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        bi.renderPass = sRpWindow;
        bi.framebuffer = sSwapFb[sSwapIndex];
        bi.renderArea.extent.width = sPass.w = sSwapW;
        bi.renderArea.extent.height = sPass.h = sSwapH;
        vkCmdBeginRenderPass(cmd(), &bi, VK_SUBPASS_CONTENTS_INLINE);
        sPass.rp = sRpWindow;
        sPass.active = 1;
        sPass.c = sPass.z = 0;
        sPass.rpClass = WINDOW_CLASS;
        cmd_state_lost();
        return;
    }
    if (sWantC) {
        barrier(&sTex[sWantC], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    }
    if (sWantZ) {
        barrier(&sTex[sWantZ], VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    }
    sPass.rp = render_pass(cf, zf);
    bi.renderPass = sPass.rp;
    bi.framebuffer = framebuffer(sWantC, sWantZ, sPass.rp, &sPass.w, &sPass.h);
    bi.renderArea.extent.width = sPass.w;
    bi.renderArea.extent.height = sPass.h;
    vkCmdBeginRenderPass(cmd(), &bi, VK_SUBPASS_CONTENTS_INLINE);
    sCount.passes++;
    sPass.active = 1;
    sPass.c = sWantC;
    sPass.z = sWantZ;
    sPass.rpClass = pass_class(cf, zf);
    cmd_state_lost();
}

static void vk_target(GpuTex c, GpuTex z) {
    if (sPass.active && (sPass.c != c || sPass.z != z)) {
        pass_end();
    }
    if (sWantC != c || sWantZ != z) {
        sSetValid = 0; /* (a slot holding the new target reads a stand-in now) */
    }
    sWantC = c;
    sWantZ = z;
}

static void vk_viewport(int x, int y, int w, int h) {
    set_f32(&sViewport.x, x);
    set_f32(&sViewport.y, y);
    set_f32(&sViewport.width, w);
    set_f32(&sViewport.height, h);
    set_f32(&sViewport.minDepth, 0);
    set_f32(&sViewport.maxDepth, 1);
}

static void vk_scissor(int on, int x, int y, int w, int h) {
    sScissorOn = on;
    sScissor.offset.x = x;
    sScissor.offset.y = y;
    sScissor.extent.width = (uint32_t)(w > 0 ? w : 0);
    sScissor.extent.height = (uint32_t)(h > 0 ? h : 0);
}

/* ------------------------------------------------------------------------------------------------ pipelines */

static void vk_program(int id) {
    sProgId = id;
}
static void vk_params(const void *p, uint32_t bytes) {
    (void)bytes;
    sParams = p;
}
static void vk_state(const GpuState *s) {
    sState = *s;
}

static const VkCompareOp kZ[4] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_GREATER_OR_EQUAL,
                                  VK_COMPARE_OP_GREATER}; /* by GPU_Z_* */

static VkBlendFactor vk_factor(int f) {
    static const VkBlendFactor k[5] = {VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_ALPHA,
                                       VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_SRC1_ALPHA};
    return k[f];
}

/* A pipeline's key: the state's 12 bytes, the program, the topology and the render pass class (colour and depth
   formats + 1), so that a key alone makes its pipeline again (the cache file's warm start). The state is first
   reduced to what the pipeline uses: blend factors without blending, depth state without a depth test (or with
   dynamic depth state), a logic op on a target that is not RGBA8UI. Fewer keys, fewer compiles. */
static void pipe_key(uint64_t key[2], int prog, int topology, int rpClass, const GpuState *st) {
    GpuState n = *st;
    const GpuState *s = &n;
    uint32_t tail;
    int cf = rpClass == WINDOW_CLASS ? -1 : rpClass / (GPU_FORMATS + 1) - 1;
    if (!n.blend) {
        n.eq = n.src = n.dst = n.srcA = n.dstA = 0;
    }
    if (!n.ztest || sEds) {
        n.ztest = n.zfunc = n.zwrite = 0;
    }
    if (cf != GPU_RGBA8UI) {
        n.logic = 0;
    }
    n.pad = 0;
    memcpy(&key[0], s, 8);
    memcpy(&tail, (const char *)s + 8, 4);
    key[1] = (uint64_t)(uint32_t)prog | (uint64_t)topology << 8 | (uint64_t)(uint32_t)rpClass << 16 |
             (uint64_t)tail << 32;
}

static struct {
    uint32_t made, warm, seeded;
    uint64_t ns, warmNs;
} sPipeStat;
static uint64_t sPipeNew; /* last pipeline missing from the file (0: none since the cache file was written) */

static VkPipeline make_pipeline(const uint64_t key[2]) {
    static const VkPrimitiveTopology kTopo[4] = {VK_PRIMITIVE_TOPOLOGY_POINT_LIST, VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                                 VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    static const VkBlendOp kEq[3] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT};
    static const VkDynamicState kDyn[5] = {
            VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE_EXT,
            VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE_EXT, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP_EXT};
    GpuState state;
    const GpuState *s = &state;
    int prog = (int)(key[1] & 0xFF), topology = (int)((key[1] >> 8) & 0xFF), rpClass = (int)((key[1] >> 16) & 0xFFFF);
    int window = rpClass == WINDOW_CLASS;
    int cf = window ? -1 : rpClass / (GPU_FORMATS + 1) - 1, zf = window ? -1 : rpClass % (GPU_FORMATS + 1) - 1;
    const VProg *p = &sProg[prog];
    uint32_t tail = (uint32_t)(key[1] >> 32);
    VkPipelineShaderStageCreateInfo st[2];
    VkVertexInputBindingDescription vb = {0, sizeof(GpuVtx), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[6] = {
            {0, 0, VK_FORMAT_R32G32_SINT, offsetof(GpuVtx, x)}, {1, 0, VK_FORMAT_R32_UINT, offsetof(GpuVtx, z)},
            {2, 0, VK_FORMAT_R32_UINT, offsetof(GpuVtx, rgba)}, {3, 0, VK_FORMAT_R32G32B32_UINT, offsetof(GpuVtx, s)},
            {4, 0, VK_FORMAT_R32_UINT, offsetof(GpuVtx, fog)},  {5, 0, VK_FORMAT_R32_UINT, offsetof(GpuVtx, state)}};
    VkVertexInputAttributeDescription vu[3] = {{0, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GpuUiVtx, x)},
                                               {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(GpuUiVtx, u)},
                                               {2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(GpuUiVtx, rgba)}};
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState ba;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkGraphicsPipelineCreateInfo gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    VkPipeline pipe = VK_NULL_HANDLE;

    memcpy(&state, &key[0], 8);
    memcpy((char *)&state + 8, &tail, 4);
    if (prog >= MAX_PROG || p->desc == NULL || topology > 3 || rpClass > WINDOW_CLASS ||
        (window && sRpWindow == VK_NULL_HANDLE)) {
        return VK_NULL_HANDLE; /* (a key from a cache file of another build) */
    }
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = p->vs;
    st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = p->fs;
    st[1].pName = "main";
    if (p->desc->vertex == GPU_LAYOUT_GS) {
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = 6;
        vi.pVertexAttributeDescriptions = va;
    } else if (p->desc->vertex == GPU_LAYOUT_UI) {
        vb.stride = sizeof(GpuUiVtx);
        vi.vertexBindingDescriptionCount = 1;
        vi.pVertexBindingDescriptions = &vb;
        vi.vertexAttributeDescriptionCount = 3;
        vi.pVertexAttributeDescriptions = vu;
    }
    ia.topology = kTopo[topology];
    vp.viewportCount = vp.scissorCount = 1;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    set_f32(&rs.lineWidth, 1);
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    ds.depthTestEnable = s->ztest != 0;
    ds.depthWriteEnable = s->ztest && s->zwrite;
    ds.depthCompareOp = kZ[s->zfunc];
    memset(&ba, 0, sizeof ba);
    ba.blendEnable = s->blend != 0;
    ba.srcColorBlendFactor = vk_factor(s->src);
    ba.dstColorBlendFactor = vk_factor(s->dst);
    ba.colorBlendOp = kEq[s->eq];
    ba.srcAlphaBlendFactor = vk_factor(s->srcA);
    ba.dstAlphaBlendFactor = vk_factor(s->dstA);
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = s->cmask & 0xF;
    cb.logicOpEnable = s->logic != GPU_LOGIC_OFF && cf == GPU_RGBA8UI;
    cb.logicOp = s->logic == GPU_LOGIC_AND ? VK_LOGIC_OP_AND : VK_LOGIC_OP_OR;
    cb.attachmentCount = cf >= 0 || window ? 1 : 0;
    cb.pAttachments = &ba;
    dy.dynamicStateCount = sEds ? 5 : 2;
    dy.pDynamicStates = kDyn;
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
    gi.layout = sPipeLayout;
    gi.renderPass = window ? sRpWindow : render_pass(cf, zf);
    if (vkCreateGraphicsPipelines(sDev, sPipeCache, 1, &gi, NULL, &pipe) != VK_SUCCESS) {
        fprintf(stderr, "ttt: vk: no pipeline for program %s\n", p->desc->name);
    }
    return pipe;
}

/* The pipeline of a key, made now when it is new (warm: made before the first picture). */
static VkPipeline pipe_lookup(const uint64_t key[2], int warm) {
    uint32_t h = (uint32_t)((key[0] * 0x9E3779B97F4A7C15ull ^ key[1] * 0xC2B2AE3D27D4EB4Full) >> 40), i;
    for (i = 0; i < PIPE_SLOTS; i++) {
        VPipe *e = &sPipe[(h + i) % PIPE_SLOTS];
        if (e->pipe == VK_NULL_HANDLE) {
            uint64_t t0 = now_ns();
            e->pipe = make_pipeline(key);
            if (e->pipe == VK_NULL_HANDLE) {
                return VK_NULL_HANDLE;
            }
            e->key[0] = key[0];
            e->key[1] = key[1];
            if (warm) {
                sPipeStat.warm++;
                sPipeStat.warmNs += now_ns() - t0;
            } else {
                sPipeStat.made++;
                sPipeStat.ns += now_ns() - t0;
                sPipeNew = now_ns();
            }
            return e->pipe;
        }
        if (e->key[0] == key[0] && e->key[1] == key[1]) {
            return e->pipe;
        }
    }
    return VK_NULL_HANDLE;
}

static VkPipeline pipeline(int topology) {
    uint64_t key[2];
    pipe_key(key, sProgId, topology, sPass.rpClass, &sState);
    return pipe_lookup(key, 0);
}

/* The cache file (GpuInit.cacheFile): the driver's pipeline cache and the keys of the pipelines made, so that a run
   makes them all before the game starts instead of at their first draw (a stall the game may lose a frame to).
   Layout: "TTTVKPC2" ("TTTVKPD2" with dynamic depth state, whose keys hold no depth state), the device's pipeline
   cache UUID (16 bytes), the number of keys and of the driver's bytes (32 bits each), the keys (16 bytes each), the
   driver's bytes. Anything else, or another device's, is ignored. */
#define CACHE_MAGIC (sEds ? "TTTVKPD2" : "TTTVKPC2")
static char sCacheFile[1200];

static uint8_t *cache_read(uint32_t *nkeys, uint32_t *nblob) {
    FILE *f;
    long size;
    uint8_t *d;
    if (sCacheFile[0] == 0 || (f = fopen(sCacheFile, "rb")) == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    d = size > 32 && size < (64l << 20) ? malloc((size_t)size) : NULL;
    if (d == NULL || fread(d, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        free(d);
        return NULL;
    }
    fclose(f);
    memcpy(nkeys, d + 24, 4);
    memcpy(nblob, d + 28, 4);
    if (memcmp(d, CACHE_MAGIC, 8) != 0 || memcmp(d + 8, sProps.pipelineCacheUUID, 16) != 0 || *nkeys > PIPE_SLOTS ||
        32 + (uint64_t)*nkeys * 16 + *nblob != (uint64_t)size) {
        free(d);
        return NULL;
    }
    return d;
}

static void cache_write(void) {
    FILE *f;
    size_t blob = 0;
    uint32_t n = 0, nb, i;
    uint8_t *data = NULL;
    if (sCacheFile[0] == 0 || sPipeCache == VK_NULL_HANDLE) {
        return;
    }
    if (vkGetPipelineCacheData(sDev, sPipeCache, &blob, NULL) == VK_SUCCESS && blob > 0) {
        data = malloc(blob);
        if (data == NULL || vkGetPipelineCacheData(sDev, sPipeCache, &blob, data) != VK_SUCCESS) {
            blob = 0;
        }
    }
    for (i = 0; i < PIPE_SLOTS; i++) {
        n += sPipe[i].pipe != VK_NULL_HANDLE;
    }
    f = fopen(sCacheFile, "wb");
    if (f != NULL) {
        nb = (uint32_t)blob;
        fwrite(CACHE_MAGIC, 1, 8, f);
        fwrite(sProps.pipelineCacheUUID, 1, 16, f);
        fwrite(&n, 4, 1, f);
        fwrite(&nb, 4, 1, f);
        for (i = 0; i < PIPE_SLOTS; i++) {
            if (sPipe[i].pipe != VK_NULL_HANDLE) {
                fwrite(sPipe[i].key, 8, 2, f);
            }
        }
        if (blob > 0) {
            fwrite(data, 1, blob, f);
        }
        fclose(f);
    }
    free(data);
}

/* Restore the driver's cache and known keys first. On a cold start use the common draws, never a blob
   from a different device. pipe_key folds dynamic state just as it does during play. */
static void cache_start(const GpuInit *in) {
    VkPipelineCacheCreateInfo pc = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    uint32_t nkeys = 0, nblob = 0, i;
    uint8_t *d = cache_read(&nkeys, &nblob);
    if (d != NULL) {
        pc.initialDataSize = nblob;
        pc.pInitialData = d + 32 + (size_t)nkeys * 16;
    }
    if (vkCreatePipelineCache(sDev, &pc, NULL, &sPipeCache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        pc.pInitialData = NULL;
        vkCreatePipelineCache(sDev, &pc, NULL, &sPipeCache);
    }
    if (d != NULL && nkeys != 0) {
        for (i = 0; i < nkeys; i++) {
            uint64_t key[2];
            memcpy(key, d + 32 + (size_t)i * 16, 16);
            pipe_lookup(key, 1);
        }
    } else if (sCacheFile[0] != 0) {
        for (int j = 0; j < in->ncommon; j++) {
            const GpuPipeline *p = &in->common[j];
            uint64_t key[2];
            pipe_key(key, p->program, p->topology, pass_class(p->colour, p->depth), &p->state);
            pipe_lookup(key, 1);
        }
        sPipeStat.seeded = sPipeStat.warm;
        if (sPipeStat.seeded) {
            sPipeNew = now_ns(); /* save even if no new pipeline is needed while drawing */
        }
    }
    free(d);
}

/* ------------------------------------------------------------------------------------------------ draws */

/* The texture a slot reads now: the bound one, or a stand-in (none bound, the program does not read the slot, or it
   is the target being drawn), so that a slot the program ignores never costs a layout change. */
static GpuTex slot_tex(int k) {
    GpuTex t = sBound[k];
    if (t == 0 || !sTex[t].used || t == sWantC || t == sWantZ || !(sProg[sProgId].desc->slots >> k & 1)) {
        return sSlotKind[k] == 1 ? sDummyU : sDummyF;
    }
    return t;
}

static VkSampler sampler_of(const VTex *t) {
    int f = t->fmt == GPU_RGBA8 || t->fmt == GPU_RGBA16F ? t->filter : GPU_NEAREST;
    if (t->levels == 1 && f == GPU_LINEAR_MIPMAP) {
        f = GPU_LINEAR;
    }
    return sSampler[f][t->wrap];
}

/* The sampled images in the layout shaders read (outside a render pass), the descriptor set written again when a
   binding changed. */
static void bindings_ready(void) {
    int k, need = 0;
    uint64_t key[MAX_SLOTS + 1] = {0};
    if (sNslots < 0 || sNslots > MAX_SLOTS) {
        return; /* (never: vk_init clamps it; for the static analyser) */
    }
    for (k = 0; k < sNslots; k++) {
        if (sSlotKind[k] == 2) {
            const VBuf *b = &sBuf[sBoundBuf[k] ? sBoundBuf[k] : sDummyBuf];
            key[k] = (uint64_t)(uintptr_t)b->view[b->cur];
        } else {
            GpuTex t = slot_tex(k);
            need |= sTex[t].layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            key[k] = (uint64_t)t << 32 | sTex[t].gen;
        }
    }
    key[sNslots] = (uint64_t)(uintptr_t)sFrame[sSlot].ubo;
    if (need) {
        pass_end();
        for (k = 0; k < sNslots; k++) {
            if (sSlotKind[k] != 2) {
                barrier(&sTex[slot_tex(k)], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
        }
    }
    if (sSetValid && memcmp(key, sSetKey, sizeof(uint64_t) * (size_t)(sNslots + 1)) == 0) {
        return;
    }
    if (sFrame[sSlot].sets == DESC_SETS) {
        submit(0);
    }
    {
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        VkWriteDescriptorSet w[MAX_SLOTS + 1];
        VkDescriptorImageInfo ii[MAX_SLOTS];
        VkDescriptorBufferInfo bi;
        VkBufferView bv[MAX_SLOTS];
        ai.descriptorPool = sFrame[sSlot].pool;
        ai.descriptorSetCount = 1;
        ai.pSetLayouts = &sSetLayout;
        vkAllocateDescriptorSets(sDev, &ai, &sSet);
        sCount.sets++;
        sFrame[sSlot].sets++;
        memset(w, 0, sizeof w);
        bi.buffer = sFrame[sSlot].ubo;
        bi.offset = 0;
        bi.range = 2048; /* the largest parameter block, rounded up */
        w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].dstSet = sSet;
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        w[0].pBufferInfo = &bi;
        for (k = 0; k < sNslots; k++) {
            VkWriteDescriptorSet *e = &w[k + 1];
            e->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            e->dstSet = sSet;
            e->dstBinding = (uint32_t)k + 1;
            e->descriptorCount = 1;
            if (sSlotKind[k] == 2) {
                const VBuf *b = &sBuf[sBoundBuf[k] ? sBoundBuf[k] : sDummyBuf];
                bv[k] = b->view[b->cur];
                e->descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
                e->pTexelBufferView = &bv[k];
            } else {
                const VTex *t = &sTex[slot_tex(k)];
                ii[k].sampler = sampler_of(t);
                ii[k].imageView = t->view;
                ii[k].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                e->descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                e->pImageInfo = &ii[k];
            }
        }
        vkUpdateDescriptorSets(sDev, (uint32_t)sNslots + 1, w, 0, NULL);
    }
    memcpy(sSetKey, key, sizeof(uint64_t) * (size_t)(sNslots + 1));
    sSetValid = 1;
}

/* The current program's parameters in the slot's ring: their offset (the last copy again when unchanged). */
static uint32_t params_ready(void) {
    VProg *p = &sProg[sProgId];
    VFrame *f = &sFrame[sSlot];
    uint32_t n = p->desc->paramBytes, at;
    if (p->lastSerial == f->serial && memcmp(p->last, sParams, n) == 0) {
        return p->lastAt;
    }
    at = (f->uboAt + sUboAlign - 1) & ~(sUboAlign - 1);
    if (at + 2048 > UBO_BYTES) {
        submit(0);
        f = &sFrame[sSlot];
        at = 0;
    }
    memcpy(f->uboMap + at, sParams, n);
    f->uboAt = at + n;
    memcpy(p->last, sParams, n);
    p->lastAt = at;
    p->lastSerial = f->serial;
    return at;
}

/* Drawing into the window needs its swapchain image, acquired before anything is recorded for the draw (acquiring
   submits what was recorded and starts a new slot: parameters and descriptor sets of the old one are gone). 0: no
   image now (minimised): the draw is skipped. */
static int window_ready(void) {
    return sWantC || sWantZ || sFrame[sSlot].presenting || acquire();
}

static void vk_draw(int topology, uint32_t first, uint32_t count) {
    VkPipeline pipe;
    uint32_t off;
    VkRect2D sc;
    if (!window_ready()) {
        return;
    }
    {
        uint64_t serial = sSerial;
        off = params_ready();
        bindings_ready();
        if (sSerial != serial) { /* a slot filled up and was submitted: the parameters again, in the new one */
            off = params_ready();
            bindings_ready();
        }
    }
    if (!sPass.active) {
        pass_begin();
        if (!sPass.active) {
            return;
        }
    }
    pipe = pipeline(topology);
    if (pipe == VK_NULL_HANDLE) {
        return;
    }
    if (pipe != sCmd.pipe) {
        vkCmdBindPipeline(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        sCmd.pipe = pipe;
    }
    if (sSet != sCmd.set || off != sCmd.setOff) {
        vkCmdBindDescriptorSets(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, sPipeLayout, 0, 1, &sSet, 1, &off);
        sCmd.set = sSet;
        sCmd.setOff = off;
    }
    if (sProg[sProgId].desc->vertex != GPU_LAYOUT_NONE) {
        VBuf *b = &sBuf[sVerts[sProg[sProgId].desc->vertex]];
        VkDeviceSize zero = 0;
        if (b->buf[b->cur] != sCmd.vbuf) {
            vkCmdBindVertexBuffers(cmd(), 0, 1, &b->buf[b->cur], &zero);
            sCmd.vbuf = b->buf[b->cur];
        }
        b->lastUse[b->cur] = sSerial;
    }
    if (sScissorOn) {
        sc = sScissor;
    } else {
        sc.offset.x = sc.offset.y = 0;
        sc.extent.width = sPass.w;
        sc.extent.height = sPass.h;
    }
    if (!sCmd.haveView || memcmp(&sCmd.view, &sViewport, sizeof sViewport) != 0) {
        vkCmdSetViewport(cmd(), 0, 1, &sViewport);
        sCmd.view = sViewport;
    }
    if (!sCmd.haveView || memcmp(&sCmd.scissor, &sc, sizeof sc) != 0) {
        vkCmdSetScissor(cmd(), 0, 1, &sc);
        sCmd.scissor = sc;
    }
    sCmd.haveView = 1;
    if (sEds) {
        int test = sState.ztest != 0, write = test && sState.zwrite, op = test ? sState.zfunc : GPU_Z_ALWAYS;
        if (test != sCmd.z[0]) {
            vkCmdSetDepthTestEnableEXT(cmd(), (VkBool32)test);
            sCmd.z[0] = test;
        }
        if (write != sCmd.z[1]) {
            vkCmdSetDepthWriteEnableEXT(cmd(), (VkBool32)write);
            sCmd.z[1] = write;
        }
        if (op != sCmd.z[2]) {
            vkCmdSetDepthCompareOpEXT(cmd(), kZ[op]);
            sCmd.z[2] = op;
        }
    }
    vkCmdDraw(cmd(), count, 1, first, 0);
}

static void vk_clear(const uint32_t rgbaBits[4]) {
    VkClearAttachment a;
    VkClearRect r;
    if (!window_ready()) {
        return;
    }
    if (!sPass.active) {
        pass_begin();
    }
    memset(&a, 0, sizeof a);
    a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    memcpy(a.clearValue.color.uint32, rgbaBits, 16);
    memset(&r, 0, sizeof r);
    r.layerCount = 1;
    if (sScissorOn) {
        r.rect = sScissor;
    } else {
        r.rect.extent.width = sPass.w;
        r.rect.extent.height = sPass.h;
    }
    if (r.rect.extent.width != 0 && r.rect.extent.height != 0) {
        vkCmdClearAttachments(cmd(), 1, &a, 1, &r);
    }
}

static void vk_copy(GpuTex src, GpuTex dst, int x0, int y0, int x1, int y1) {
    VkImageCopy r;
    pass_end();
    memset(&r, 0, sizeof r);
    r.srcSubresource.aspectMask = r.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.srcSubresource.layerCount = r.dstSubresource.layerCount = 1;
    r.srcOffset.x = r.dstOffset.x = x0;
    r.srcOffset.y = r.dstOffset.y = y0;
    r.extent.width = (uint32_t)(x1 - x0);
    r.extent.height = (uint32_t)(y1 - y0);
    r.extent.depth = 1;
    barrier(&sTex[src], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    barrier(&sTex[dst], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vkCmdCopyImage(cmd(), sTex[src].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sTex[dst].img,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
}

static void vk_read(GpuTex i, int x, int y, int w, int h, void *out) {
    VTex *t = &sTex[i];
    size_t bytes = (size_t)w * h * kBpp[t->fmt];
    VkBufferImageCopy r;
    if (bytes > sReadBytes) {
        if (sReadBuf != VK_NULL_HANDLE) {
            device_idle();
            vkDestroyBuffer(sDev, sReadBuf, NULL);
            vkFreeMemory(sDev, sReadMem, NULL);
        }
        sReadBytes = bytes > (4u << 20) ? bytes : (4u << 20);
        if (!buffer(sReadBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &sReadBuf, &sReadMem, &sReadMap)) {
            sReadBytes = 0;
            memset(out, 0, bytes);
            return;
        }
    }
    pass_end();
    memset(&r, 0, sizeof r);
    r.imageSubresource.aspectMask = aspect(t->fmt);
    r.imageSubresource.layerCount = 1;
    r.imageOffset.x = x;
    r.imageOffset.y = y;
    r.imageExtent.width = (uint32_t)w;
    r.imageExtent.height = (uint32_t)h;
    r.imageExtent.depth = 1;
    barrier(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cmd(), t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sReadBuf, 1, &r);
    submit(1);
    memcpy(out, sReadMap, bytes);
}

static void vk_finish(void) {
    submit(1);
}

/* ------------------------------------------------------------------------------------------------ timers */

/* Timers (TTT_GL_TIMER): each query of a pool is two timestamps, its begin and its end (a stamp uses the begin
   alone). A query is reset outside a render pass before its next use, once its result was read. The GPU's ticks
   become ns through the device's timestamp period, read from its float bits. */
#define MAX_POOLS 4
static struct {
    VkQueryPool pool;
    int n, open;    /* queries; the one begun last (GL's end names none) */
    uint8_t *stamp; /* per query: 1 a stamp, 0 a span */
    uint8_t *dirty; /* per query: 0 reset, 1 written, 2 its result read (reset at the next command buffer) */
} sQp[MAX_POOLS];
static int sNqp;
static uint32_t sTickM, sTickShift; /* ns = ticks * sTickM >> sTickShift */

static void tick_scale(void) {
    uint32_t b;
    int e;
    memcpy(&b, &sProps.limits.timestampPeriod, 4);
    e = (int)((b >> 23) & 0xFF);
    sTickM = (b & 0x7FFFFFu) | 0x800000u;
    sTickShift = (uint32_t)(150 - e); /* period = m * 2^(e - 150) */
    if (e == 0 || 150 - e <= 0 || 150 - e > 40) {
        sTickM = 1; /* (an odd period: ticks taken as ns) */
        sTickShift = 0;
    }
}

static uint64_t ticks_ns(uint64_t t) {
    uint64_t hi = t >> 32, lo = t & 0xFFFFFFFFu;
    if (sTickShift == 0) {
        return t * sTickM;
    }
    return (sTickShift <= 32 ? (hi * sTickM) << (32 - sTickShift) : (hi * sTickM) >> (sTickShift - 32)) +
           ((lo * sTickM) >> sTickShift);
}

static int vk_query_pool(int n) {
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    int k;
    if (sNqp == MAX_POOLS || sProps.limits.timestampPeriod == 0) {
        return 0;
    }
    k = sNqp;
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = (uint32_t)n * 2;
    sQp[k].stamp = calloc((size_t)n, 1);
    sQp[k].dirty = calloc((size_t)n, 1);
    if (sQp[k].stamp == NULL || sQp[k].dirty == NULL ||
        vkCreateQueryPool(sDev, &qi, NULL, &sQp[k].pool) != VK_SUCCESS) {
        free(sQp[k].stamp);
        free(sQp[k].dirty);
        return 0;
    }
    pass_end();
    vkCmdResetQueryPool(cmd(), sQp[k].pool, 0, qi.queryCount);
    sQp[k].n = n;
    sNqp++;
    return k + 1;
}

/* Query q of pool p ready to be written: reset first if it was used (outside a render pass). */
static void query_fresh(int p, int q) {
    if (sQp[p].dirty[q]) { /* (rare: a query used again before the next command buffer reset it) */
        int active = sPass.active;
        pass_end();
        vkCmdResetQueryPool(cmd(), sQp[p].pool, (uint32_t)q * 2, 2);
        if (active) {
            pass_begin();
        }
    }
    sQp[p].dirty[q] = 1;
}

/* The queries whose results were read, reset at the start of a command buffer (outside any render pass), in runs. A
   reset inside the drawing would end the render pass at every timer span. */
static void queries_reset(void) {
    int p, q;
    for (p = 0; p < sNqp; p++) {
        for (q = 0; q < sQp[p].n;) {
            int e;
            if (sQp[p].dirty[q] != 2) {
                q++;
                continue;
            }
            for (e = q; e < sQp[p].n && sQp[p].dirty[e] == 2; e++) {
                sQp[p].dirty[e] = 0;
            }
            vkCmdResetQueryPool(cmd(), sQp[p].pool, (uint32_t)q * 2, (uint32_t)(e - q) * 2);
            q = e;
        }
    }
}

static void vk_query_begin(int pool, int q) {
    query_fresh(pool - 1, q);
    sQp[pool - 1].open = q;
    sQp[pool - 1].stamp[q] = 0;
    vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, sQp[pool - 1].pool, (uint32_t)q * 2);
}

static void vk_query_end(int pool, int q) {
    (void)q;
    vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sQp[pool - 1].pool,
                        (uint32_t)sQp[pool - 1].open * 2 + 1);
}

static void vk_query_stamp(int pool, int q) {
    query_fresh(pool - 1, q);
    sQp[pool - 1].stamp[q] = 1;
    vkCmdWriteTimestamp(cmd(), VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, sQp[pool - 1].pool, (uint32_t)q * 2);
}

static int vk_query_result(int pool, int q, uint64_t *ns) {
    uint64_t r[4]; /* value, availability for each of the two */
    int p = pool - 1, two = !sQp[p].stamp[q];
    VkResult e = vkGetQueryPoolResults(sDev, sQp[p].pool, (uint32_t)q * 2, two ? 2 : 1, sizeof r, r, 16,
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (e != VK_SUCCESS || r[1] == 0 || (two && r[3] == 0)) {
        return 0;
    }
    *ns = two ? ticks_ns(r[2] - r[0]) : ticks_ns(r[0]);
    sQp[p].dirty[q] = 2;
    return 1;
}

static void vk_samples_begin(void) {}
static uint32_t vk_samples_end(void) {
    return 0;
}

/* ------------------------------------------------------------------------------------------------ the window */

/* The swapchain images' views and framebuffers (the window as a target). */
static void swap_views_destroy(void) {
    uint32_t i;
    for (i = 0; i < MAX_SWAP; i++) {
        if (sSwapFb[i] != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(sDev, sSwapFb[i], NULL);
            sSwapFb[i] = VK_NULL_HANDLE;
        }
        if (sSwapView[i] != VK_NULL_HANDLE) {
            vkDestroyImageView(sDev, sSwapView[i], NULL);
            sSwapView[i] = VK_NULL_HANDLE;
        }
    }
}

static void swap_destroy(void) {
    if (sSwap != VK_NULL_HANDLE) {
        device_idle();
        swap_views_destroy();
        vkDestroySwapchainKHR(sDev, sSwap, NULL);
        sSwap = VK_NULL_HANDLE;
    }
}

static int swap_create(int w, int h) {
    VkSurfaceCapabilitiesKHR caps;
    VkSwapchainCreateInfoKHR si = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    VkSwapchainKHR old = sSwap;
    sSwapAskW = w;
    sSwapAskH = h;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(sPhys, sSurface, &caps);
    if (caps.currentExtent.width != UINT32_MAX) {
        w = (int)caps.currentExtent.width;
        h = (int)caps.currentExtent.height;
    }
    if (w <= 0 || h <= 0) {
        return 0; /* (minimised) */
    }
    si.surface = sSurface;
    si.minImageCount = caps.minImageCount + 1;
    if (caps.maxImageCount != 0 && si.minImageCount > caps.maxImageCount) {
        si.minImageCount = caps.maxImageCount;
    }
    si.imageFormat = sSwapFmt;
    si.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    si.imageExtent.width = (uint32_t)w;
    si.imageExtent.height = (uint32_t)h;
    si.imageArrayLayers = 1;
    si.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                    (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT); /* (readWindow) */
    si.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    si.preTransform = caps.currentTransform;
    si.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    si.presentMode = sPresentMode;
    si.clipped = VK_TRUE;
    si.oldSwapchain = old;
    device_idle();
    swap_views_destroy();
    if (vkCreateSwapchainKHR(sDev, &si, NULL, &sSwap) != VK_SUCCESS) {
        sSwap = VK_NULL_HANDLE;
        return 0;
    }
    if (old != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(sDev, old, NULL);
    }
    sSwapN = MAX_SWAP;
    vkGetSwapchainImagesKHR(sDev, sSwap, &sSwapN, sSwapImg);
    sSwapW = (uint32_t)w;
    sSwapH = (uint32_t)h;
    {
        uint32_t i;
        for (i = 0; i < sSwapN; i++) {
            VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            VkFramebufferCreateInfo fi = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
            vi.image = sSwapImg[i];
            vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
            vi.format = sSwapFmt;
            vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            vi.subresourceRange.levelCount = 1;
            vi.subresourceRange.layerCount = 1;
            vkCreateImageView(sDev, &vi, NULL, &sSwapView[i]);
            fi.renderPass = sRpWindow;
            fi.attachmentCount = 1;
            fi.pAttachments = &sSwapView[i];
            fi.width = sSwapW;
            fi.height = sSwapH;
            fi.layers = 1;
            vkCreateFramebuffer(sDev, &fi, NULL, &sSwapFb[i]);
            sSwapLayout[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }
    __atomic_store_n(&sSwapStale, 0, __ATOMIC_RELAXED);
    return 1;
}

static void swap_image_barrier(VkImage img, VkImageLayout from, VkImageLayout to) {
    layout_barrier(img, VK_IMAGE_ASPECT_COLOR_BIT, from, to, 1);
}

/* This frame's swapchain image, acquired once (the swapchain made again for a new window size). 0: none now
   (minimised, or out of date until the next picture). */
static int acquire(void) {
    VFrame *f = &sFrame[sSlot];
    VkResult r;
    uint64_t t0;
    int ww = 0, wh = 0;
    if (f->presenting) {
        return 1;
    }
    if (sIn->windowSize != NULL) {
        sIn->windowSize(&ww, &wh);
    }
    if (sSwap == VK_NULL_HANDLE || __atomic_load_n(&sSwapStale, __ATOMIC_RELAXED) || ww != sSwapAskW ||
        wh != sSwapAskH) {
        if (!swap_create(ww, wh)) {
            return 0;
        }
    }
    submit(0); /* the picture's GS work, which does not wait for the image */
    f = &sFrame[sSlot];
    t0 = now_ns();
    pthread_mutex_lock(&sSwapLock); /* (the submission thread presents with the swapchain) */
    r = vkAcquireNextImageKHR(sDev, sSwap, UINT64_MAX, f->acquired, VK_NULL_HANDLE, &sSwapIndex);
    pthread_mutex_unlock(&sSwapLock);
    sCount.acquireNs += now_ns() - t0;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        __atomic_store_n(&sSwapStale, 1, __ATOMIC_RELAXED);
        return 0;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        return 0;
    }
    __atomic_store_n(&sSwapStale, r == VK_SUBOPTIMAL_KHR, __ATOMIC_RELAXED);
    f->presenting = 1;
    sSwapLayout[sSwapIndex] = VK_IMAGE_LAYOUT_UNDEFINED;
    return 1;
}

static void swap_layout(VkImageLayout to) {
    if (sSwapLayout[sSwapIndex] != to) {
        swap_image_barrier(sSwapImg[sSwapIndex], sSwapLayout[sSwapIndex], to);
        sSwapLayout[sSwapIndex] = to;
    }
}

static void vk_present(GpuTex src, int sw, int sh, int ww, int wh, const int dst[4], int linear) {
    VkClearColorValue black;
    VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageBlit b;
    (void)ww;
    (void)wh;
    pass_end();
    if (!acquire()) {
        return;
    }
    swap_layout(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&black, 0, sizeof black);
    vkCmdClearColorImage(cmd(), sSwapImg[sSwapIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
    barrier(&sTex[src], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    memset(&b, 0, sizeof b);
    b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
    b.srcOffsets[1].x = sw;
    b.srcOffsets[1].y = sh;
    b.srcOffsets[1].z = 1;
    b.dstOffsets[0].x = dst[0];
    b.dstOffsets[0].y = dst[1];
    b.dstOffsets[1].x = dst[0] + dst[2];
    b.dstOffsets[1].y = dst[1] + dst[3];
    b.dstOffsets[1].z = 1;
    if (dst[2] > 0 && dst[3] > 0) {
        vkCmdBlitImage(cmd(), sTex[src].img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sSwapImg[sSwapIndex],
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
    }
}

/* readWindow: the swapchain image copied into the read back buffer at the swap, then into this. */
static uint8_t *sWindowOut;
static int sWindowW, sWindowH, sWindowStride;

static int vk_read_window(uint8_t *rgba, int w, int h) {
    size_t bytes = (size_t)w * h * 4;
    VkBufferImageCopy r;
    pass_end();
    if (!sFrame[sSlot].presenting) {
        return 0;
    }
    sWindowStride = w;
    memset(rgba, 0, bytes);
    w = w < (int)sSwapW ? w : (int)sSwapW; /* (the swapchain's size wins; the rest of rgba stays as it was) */
    h = h < (int)sSwapH ? h : (int)sSwapH;
    if (bytes > sReadBytes) {
        if (sReadBuf != VK_NULL_HANDLE) {
            device_idle();
            vkDestroyBuffer(sDev, sReadBuf, NULL);
            vkFreeMemory(sDev, sReadMem, NULL);
        }
        sReadBytes = bytes;
        if (!buffer(sReadBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, 1, &sReadBuf, &sReadMem, &sReadMap)) {
            sReadBytes = 0;
            return 0;
        }
    }
    memset(&r, 0, sizeof r);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.layerCount = 1;
    r.imageExtent.width = (uint32_t)w;
    r.imageExtent.height = (uint32_t)h;
    r.imageExtent.depth = 1;
    swap_layout(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    vkCmdCopyImageToBuffer(cmd(), sSwapImg[sSwapIndex], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sReadBuf, 1, &r);
    sWindowOut = rgba;
    sWindowW = w;
    sWindowH = h;
    return 1;
}

/* The picture present() recorded, on the screen (plat_window.c, after the overlay). */
static void cache_write(void);

/* The cache file again once no pipeline has been made for 3 s: a closed window ends the program at once (quit_now,
   plat_window.c) without the device's shutdown, so a file written only there was never written in play, and every
   session compiled its pipelines again while drawing. */
static void cache_save_when_quiet(void) {
    if (sPipeNew != 0 && now_ns() - sPipeNew > 3000000000ull) {
        sPipeNew = 0;
        cache_write();
    }
}

static void vk_swap(void) {
    VFrame *f = &sFrame[sSlot];
    int presenting = f->presenting;
    pass_end();
    if (presenting) {
        swap_layout(VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    }
    submit_present(sWindowOut != NULL, 1);
    if (sWindowOut != NULL) { /* readWindow: the swapchain's B G R A (or R G B A) as R G B A */
        int x, y, bgra = sSwapFmt == VK_FORMAT_B8G8R8A8_UNORM;
        for (y = 0; y < sWindowH; y++) {
            for (x = 0; x < sWindowW; x++) {
                const uint8_t *s = sReadMap + ((size_t)y * sWindowW + x) * 4;
                uint8_t *d = sWindowOut + ((size_t)y * sWindowStride + x) * 4;
                d[0] = bgra ? s[2] : s[0];
                d[1] = s[1];
                d[2] = bgra ? s[0] : s[2];
                d[3] = 255;
            }
        }
        sWindowOut = NULL;
    }
    f->presenting = 0;
    if (presenting) {
        cache_save_when_quiet(); /* (after the picture is queued) */
    }
}

/* ------------------------------------------------------------------------------------------------ start */

static const char *vk_describe(void) {
    return sDescribe;
}
static const char *vk_gpu_info(void) {
    return sGpuInfo;
}

static int vk_limit(int what) {
    switch (what) {
    case GPU_MAX_TEXTURE_SIZE: return (int)sProps.limits.maxImageDimension2D;
    case GPU_MAX_TEXEL_BUFFER: {
        /* Some drivers report UINT32_MAX. A negative limit would shrink the state ring and disable buffered CLUTs. */
        uint32_t n = sProps.limits.maxTexelBufferElements;
        return n > INT32_MAX ? INT32_MAX : (int)n;
    }
    case GPU_HAS_TIMER: return sProps.limits.timestampComputeAndGraphics != 0;
    case GPU_UPLOAD_ENDS_PASS: return 1; /* (vkCmdCopyBufferToImage: outside a render pass) */
    default: return 0;
    }
}

static void vk_stats(uint32_t uploads[3]) {
    uploads[0] = sUploads[0];
    uploads[1] = sUploads[1];
    uploads[2] = 1;
}

/* A physical device's score: -1 unusable (no queue that draws and presents, a missing feature), else higher is
   better (a discrete GPU before an integrated one). */
static int score(VkPhysicalDevice d, uint32_t *family) {
    VkPhysicalDeviceProperties p;
    VkPhysicalDeviceFeatures f;
    VkQueueFamilyProperties q[16];
    uint32_t n = 16, i;
    vkGetPhysicalDeviceProperties(d, &p);
    vkGetPhysicalDeviceFeatures(d, &f);
    if (VK_API_VERSION_MAJOR(p.apiVersion) < 1 ||
        (VK_API_VERSION_MAJOR(p.apiVersion) == 1 && VK_API_VERSION_MINOR(p.apiVersion) < 1) || !f.dualSrcBlend ||
        !f.logicOp) {
        return -1;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(d, &n, q);
    for (i = 0; i < n; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(d, i, sSurface, &present);
        if ((q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
            *family = i;
            return p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 3
                   : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                                                                            : 1;
        }
    }
    return -1;
}

static int pick_device(char *why, int whylen) {
    VkPhysicalDevice d[16];
    uint32_t n = 16, i, family = 0;
    int best = -1;
    const char *e = getenv("TTT_VK_DEVICE"), *g = getenv("TTT_GPU");
    int sys = g != NULL && strcmp(g, "system") == 0; /* the system's choice: its first device (plat_gpu.c's TTT_GPU) */
    if (vkEnumeratePhysicalDevices(sInstance, &n, d) < 0 || n == 0) {
        snprintf(why, (size_t)whylen, "no Vulkan device");
        return 0;
    }
    for (i = 0; i < n; i++) {
        int s = score(d[i], &family);
        if (sys && s >= 0) {
            s = 100 - (int)i; /* (the loader lists the system's preferred GPU first) */
        }
        if (e != NULL && *e != 0) {
            s = (uint32_t)atoi(e) == i && s >= 0 ? 100 : -1;
        }
        if (s > best) {
            best = s;
            sPhys = d[i];
            sFamily = family;
        }
    }
    if (best < 0) {
        snprintf(why, (size_t)whylen, "no Vulkan 1.1 device with dual-source blending, logic ops and a screen");
        return 0;
    }
    vkGetPhysicalDeviceProperties(sPhys, &sProps);
    vkGetPhysicalDeviceMemoryProperties(sPhys, &sMemProps);
    return 1;
}

static int has_device_ext(const char *name) {
    VkExtensionProperties e[256];
    uint32_t n = 256, i;
    if (vkEnumerateDeviceExtensionProperties(sPhys, NULL, &n, e) < 0) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (strcmp(e[i].extensionName, name) == 0) {
            return 1;
        }
    }
    return 0;
}

/* Whether to use VK_EXT_extended_dynamic_state: the device has it and TTT_VK_EDS is not 0. */
static int want_eds(void) {
    const char *e = getenv("TTT_VK_EDS");
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    if ((e != NULL && strcmp(e, "0") == 0) || !has_device_ext(VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
        return 0;
    }
    f2.pNext = &eds;
    vkGetPhysicalDeviceFeatures2(sPhys, &f2);
    return eds.extendedDynamicState == VK_TRUE;
}

static int make_device(char *why, int whylen) {
    static const char *const ext[2] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME};
    uint32_t prio;
    VkDeviceQueueCreateInfo qi = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    VkPhysicalDeviceFeatures f;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkDeviceCreateInfo di = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    VkResult r;
    sEds = want_eds();
    set_f32(&prio, 1);
    qi.queueFamilyIndex = sFamily;
    qi.queueCount = 1;
    qi.pQueuePriorities = (const float *)(const void *)&prio;
    memset(&f, 0, sizeof f);
    f.dualSrcBlend = VK_TRUE;
    f.logicOp = VK_TRUE;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = sEds ? 2 : 1;
    di.ppEnabledExtensionNames = ext;
    di.pEnabledFeatures = &f;
    if (sEds) {
        eds.extendedDynamicState = VK_TRUE;
        di.pNext = &eds;
    }
    if ((r = vkCreateDevice(sPhys, &di, NULL, &sDev)) != VK_SUCCESS) {
        return fail(why, whylen, "vkCreateDevice", r);
    }
#define X(fn)                                                                                                          \
    if ((fn = (PFN_##fn)vkGetDeviceProcAddr(sDev, #fn)) == NULL) {                                                     \
        snprintf(why, (size_t)whylen, "no %s", #fn);                                                                   \
        return 0;                                                                                                      \
    }
    VK_DEVICE(X)
#undef X
    if (sEds) {
        vkCmdSetDepthTestEnableEXT =
                (PFN_vkCmdSetDepthTestEnableEXT)vkGetDeviceProcAddr(sDev, "vkCmdSetDepthTestEnableEXT");
        vkCmdSetDepthWriteEnableEXT =
                (PFN_vkCmdSetDepthWriteEnableEXT)vkGetDeviceProcAddr(sDev, "vkCmdSetDepthWriteEnableEXT");
        vkCmdSetDepthCompareOpEXT =
                (PFN_vkCmdSetDepthCompareOpEXT)vkGetDeviceProcAddr(sDev, "vkCmdSetDepthCompareOpEXT");
        sEds = vkCmdSetDepthTestEnableEXT != NULL && vkCmdSetDepthWriteEnableEXT != NULL &&
               vkCmdSetDepthCompareOpEXT != NULL;
    }
    vkGetDeviceQueue(sDev, sFamily, 0, &sQueue);
    return 1;
}

static int make_layouts(const GpuInit *in) {
    VkDescriptorSetLayoutBinding b[MAX_SLOTS + 1];
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    VkPipelineLayoutCreateInfo pi = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    int k;
    memset(b, 0, sizeof b);
    b[0].binding = 0;
    b[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    b[0].descriptorCount = 1;
    b[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    for (k = 0; k < sNslots; k++) {
        b[k + 1].binding = (uint32_t)k + 1;
        b[k + 1].descriptorType = in->slotKinds[k] == 2 ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER
                                                        : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[k + 1].descriptorCount = 1;
        b[k + 1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    li.bindingCount = (uint32_t)sNslots + 1;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(sDev, &li, NULL, &sSetLayout) != VK_SUCCESS) {
        return 0;
    }
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &sSetLayout;
    return vkCreatePipelineLayout(sDev, &pi, NULL, &sPipeLayout) == VK_SUCCESS;
}

static int make_frames(void) {
    VkCommandPoolCreateInfo ci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    VkDescriptorPoolSize ps[3] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, DESC_SETS},
                                  {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, DESC_SETS * MAX_SLOTS},
                                  {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, DESC_SETS}};
    VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    int k;
    ci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    ci.queueFamilyIndex = sFamily;
    if (vkCreateCommandPool(sDev, &ci, NULL, &sPool) != VK_SUCCESS) {
        return 0;
    }
    pi.maxSets = DESC_SETS;
    pi.poolSizeCount = 3;
    pi.pPoolSizes = ps;
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (k = 0; k < FRAMES; k++) {
        VFrame *f = &sFrame[k];
        ai.commandPool = sPool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(sDev, &ai, &f->cmd) != VK_SUCCESS ||
            vkCreateFence(sDev, &fi, NULL, &f->fence) != VK_SUCCESS ||
            vkCreateDescriptorPool(sDev, &pi, NULL, &f->pool) != VK_SUCCESS ||
            vkCreateSemaphore(sDev, &si, NULL, &f->acquired) != VK_SUCCESS ||
            vkCreateSemaphore(sDev, &si, NULL, &f->done) != VK_SUCCESS ||
            !buffer(UBO_BYTES, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, 1, &f->ubo, &f->uboMem, &f->uboMap)) {
            return 0;
        }
    }
    return 1;
}

static int make_samplers(void) {
    int f, w;
    for (f = 0; f < 3; f++) {
        for (w = 0; w < 2; w++) {
            VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
            si.magFilter = f == GPU_NEAREST ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            si.minFilter = si.magFilter;
            si.mipmapMode = f == GPU_LINEAR_MIPMAP ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
            si.addressModeU = si.addressModeV = si.addressModeW =
                    w == GPU_REPEAT ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            set_f32(&si.maxLod, f == GPU_LINEAR_MIPMAP ? 16 : 0);
            set_f32(&si.maxAnisotropy, 1);
            if (vkCreateSampler(sDev, &si, NULL, &sSampler[f][w]) != VK_SUCCESS) {
                return 0;
            }
        }
    }
    return 1;
}

static int make_programs(const GpuInit *in, char *why, int whylen) {
    int k;
    for (k = 0; k < in->nprograms && k < MAX_PROG; k++) {
        const GpuProgram *d = &in->programs[k];
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = (size_t)d->spvVsWords * 4;
        mi.pCode = d->spvVs;
        if (vkCreateShaderModule(sDev, &mi, NULL, &sProg[k].vs) != VK_SUCCESS) {
            snprintf(why, (size_t)whylen, "shader %s", d->name);
            return 0;
        }
        mi.codeSize = (size_t)d->spvFsWords * 4;
        mi.pCode = d->spvFs;
        if (vkCreateShaderModule(sDev, &mi, NULL, &sProg[k].fs) != VK_SUCCESS) {
            snprintf(why, (size_t)whylen, "shader %s", d->name);
            return 0;
        }
        sProg[k].desc = d;
        sProg[k].last = calloc(1, d->paramBytes > 0 ? d->paramBytes : 1);
        if (sProg[k].last == NULL || d->paramBytes > 2048) {
            snprintf(why, (size_t)whylen, "out of memory");
            return 0;
        }
    }
    return 1;
}

static int has_mode(VkPresentModeKHR mode) {
    uint32_t i;
    for (i = 0; i < sNmodes; i++) {
        if (sModes[i] == mode) {
            return 1;
        }
    }
    return 0;
}

/* The present mode for v-sync `want` (0 off, 1 on, -1 adaptive); *exact: 1 when the surface has that behaviour.
   Off: IMMEDIATE (tears, no wait), else MAILBOX (no tearing, no wait). Adaptive: FIFO_RELAXED, as GL's swap
   interval -1 (a picture later than its refresh goes out at once). FIFO is always there. */
static VkPresentModeKHR pick_mode(int want, int *exact) {
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    if (want == 0 && has_mode(VK_PRESENT_MODE_IMMEDIATE_KHR)) {
        mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
    } else if (want == 0 && has_mode(VK_PRESENT_MODE_MAILBOX_KHR)) {
        mode = VK_PRESENT_MODE_MAILBOX_KHR;
    } else if (want < 0 && has_mode(VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
        mode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    }
    if (exact != NULL) {
        *exact = want == 1 || mode != VK_PRESENT_MODE_FIFO_KHR;
    }
    return mode;
}

/* A new v-sync: the swapchain is made again with its mode before the next picture. */
static int vk_vsync(int want) {
    int exact;
    VkPresentModeKHR mode = pick_mode(want, &exact);
    if (mode != sPresentMode) {
        sPresentMode = mode;
        __atomic_store_n(&sSwapStale, 1, __ATOMIC_RELAXED);
    }
    return exact;
}

static int pick_swap_format(void) {
    VkSurfaceFormatKHR f[32];
    uint32_t n = 32, i;
    vkGetPhysicalDeviceSurfaceFormatsKHR(sPhys, sSurface, &n, f);
    sSwapFmt = VK_FORMAT_UNDEFINED;
    for (i = 0; i < n; i++) {
        if (f[i].format == VK_FORMAT_B8G8R8A8_UNORM || f[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            sSwapFmt = f[i].format;
            break;
        }
    }
    if (sSwapFmt == VK_FORMAT_UNDEFINED) {
        return 0;
    }
    {
        VkAttachmentDescription a;
        VkAttachmentReference cr = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sp;
        VkRenderPassCreateInfo ri = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        memset(&a, 0, sizeof a);
        memset(&sp, 0, sizeof sp);
        a.format = sSwapFmt;
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sp.colorAttachmentCount = 1;
        sp.pColorAttachments = &cr;
        ri.attachmentCount = 1;
        ri.pAttachments = &a;
        ri.subpassCount = 1;
        ri.pSubpasses = &sp;
        { /* the attachments' writes of earlier passes before this one's use of them (layout changes have their own) */
            static const VkSubpassDependency kDep = {
                    VK_SUBPASS_EXTERNAL,
                    0,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                    0};
            ri.dependencyCount = 1;
            ri.pDependencies = &kDep;
        }
        if (vkCreateRenderPass(sDev, &ri, NULL, &sRpWindow) != VK_SUCCESS) {
            return 0;
        }
    }
    sNmodes = sizeof sModes / sizeof sModes[0];
    if (vkGetPhysicalDeviceSurfacePresentModesKHR(sPhys, sSurface, &sNmodes, sModes) < 0) {
        sNmodes = 0;
    }
    sPresentMode = pick_mode(sIn->vsync, NULL);
    return 1;
}

static void reset(void) {
    int k;
    for (k = 0; k < MAX_POOLS; k++) {
        free(sQp[k].stamp);
        free(sQp[k].dirty);
    }
    memset(sQp, 0, sizeof sQp);
    sNqp = 0;
    sPipeCache = VK_NULL_HANDLE;
    memset(&sPipeStat, 0, sizeof sPipeStat);
    sPipeNew = 0;
    memset(&sCount, 0, sizeof sCount);
    for (k = 0; k < MAX_PROG; k++) {
        free(sProg[k].last);
    }
    if (sTex != NULL) {
        memset(sTex, 0, MAX_TEX * sizeof *sTex);
    }
    memset(sBuf, 0, sizeof sBuf);
    memset(sProg, 0, sizeof sProg);
    memset(sPipe, 0, sizeof sPipe);
    memset(sFb, 0, sizeof sFb);
    memset(sRp, 0, sizeof sRp);
    memset(sVerts, 0, sizeof sVerts);
    memset(sSwapView, 0, sizeof sSwapView);
    memset(sSwapFb, 0, sizeof sSwapFb);
    sRpWindow = VK_NULL_HANDLE;
    memset(sFrame, 0, sizeof sFrame);
    memset(sBound, 0, sizeof sBound);
    memset(sBoundBuf, 0, sizeof sBoundBuf);
    memset(&sPass, 0, sizeof sPass);
    sInstance = VK_NULL_HANDLE;
    sSurface = VK_NULL_HANDLE;
    sDev = VK_NULL_HANDLE;
    sSwap = VK_NULL_HANDLE;
    sStage = sReadBuf = VK_NULL_HANDLE;
    sReadBytes = sStageAt = 0;
    sSlot = 0;
    sSerial = 1;
    sDone = 0;
    sNdefer = 0;
    sSetValid = 0;
    sProgId = -1;
    sWantC = sWantZ = 0;
}

static int vk_init(const GpuInit *in, char *why, int whylen) {
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
    VkInstanceCreateInfo ii = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    const char *layer = "VK_LAYER_KHRONOS_validation";
    uint32_t next = 0;
    VkResult r;
    int k;

    reset();
    if (sTex == NULL && (sTex = calloc(MAX_TEX, sizeof *sTex)) == NULL) {
        snprintf(why, (size_t)whylen, "out of memory");
        return 0;
    }
    sInit = *in;
    sNslots = in->nslots < 0 ? 0 : in->nslots < MAX_SLOTS ? in->nslots : MAX_SLOTS;
    for (k = 0; k < sNslots; k++) {
        sSlotKind[k] = in->slotKinds != NULL ? in->slotKinds[k] : 0;
    }
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)in->vkGetInstanceProcAddr();
    if (vkGetInstanceProcAddr == NULL) {
        snprintf(why, (size_t)whylen, "no Vulkan loader");
        return 0;
    }
#define X(fn)                                                                                                          \
    if ((fn = (PFN_##fn)vkGetInstanceProcAddr(NULL, #fn)) == NULL) {                                                   \
        snprintf(why, (size_t)whylen, "no %s", #fn);                                                                   \
        return 0;                                                                                                      \
    }
    VK_GLOBAL(X)
#undef X
    app.pApplicationName = "ttt";
    app.apiVersion = VK_API_VERSION_1_1;
    ii.pApplicationInfo = &app;
    ii.ppEnabledExtensionNames = in->vkInstanceExtensions(&next);
    ii.enabledExtensionCount = next;
    {
        const char *e = getenv("TTT_VK_VALIDATE"); /* the Khronos validation layer, when installed */
        if (e != NULL && atoi(e) > 0) {
            ii.enabledLayerCount = 1;
            ii.ppEnabledLayerNames = &layer;
        }
    }
    if ((r = vkCreateInstance(&ii, NULL, &sInstance)) != VK_SUCCESS) {
        return fail(why, whylen, "vkCreateInstance", r);
    }
#define X(fn)                                                                                                          \
    if ((fn = (PFN_##fn)vkGetInstanceProcAddr(sInstance, #fn)) == NULL) {                                              \
        snprintf(why, (size_t)whylen, "no %s", #fn);                                                                   \
        return 0;                                                                                                      \
    }
    VK_INSTANCE(X)
#undef X
    if (!in->vkCreateSurface(in->window, (void *)sInstance, &sSurface)) {
        snprintf(why, (size_t)whylen, "no Vulkan surface for the window");
        return 0;
    }
    if (!pick_device(why, whylen) || !make_device(why, whylen)) {
        return 0;
    }
    sub_start();
    tick_scale();
    sUboAlign = (uint32_t)sProps.limits.minUniformBufferOffsetAlignment;
    sUboAlign = sUboAlign < 16 ? 16 : sUboAlign;
    if (!make_layouts(in) || !make_frames() || !make_samplers()) {
        snprintf(why, (size_t)whylen, "Vulkan objects could not be made");
        return 0;
    }
    if (!make_programs(in, why, whylen)) {
        return 0;
    }
    if (!buffer(STAGING_BYTES, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, 1, &sStage, &sStageMem, &sStageMap)) {
        snprintf(why, (size_t)whylen, "no staging memory");
        return 0;
    }
    if (!pick_swap_format()) { /* (before the cache: its pipelines may draw into the window) */
        snprintf(why, (size_t)whylen, "no 8-bit swapchain format");
        return 0;
    }
    snprintf(sCacheFile, sizeof sCacheFile, "%s", in->cacheFile != NULL ? in->cacheFile : "");
    cache_start(in);
    sSlot = 0;
    frame_begin();
    {
        static const uint8_t z[8] = {0};
        sDummyU = vk_tex_create(GPU_RGBA8UI, 1, 1, z);
        sDummyF = vk_tex_create(GPU_RGBA8, 1, 1, NULL);
        sDummyBuf = vk_buf_create(64, GPU_BUF_TEXEL);
    }
    if (sDummyU == 0 || sDummyF == 0 || sDummyBuf == 0) {
        snprintf(why, (size_t)whylen, "Vulkan textures could not be made");
        return 0;
    }
    snprintf(sDescribe, sizeof sDescribe, "Vulkan %u.%u.%u, %s; dynamic depth %s; present modes:%s%s%s%s",
             VK_API_VERSION_MAJOR(sProps.apiVersion), VK_API_VERSION_MINOR(sProps.apiVersion),
             VK_API_VERSION_PATCH(sProps.apiVersion), sProps.deviceName, sEds ? "on" : "off", " fifo",
             has_mode(VK_PRESENT_MODE_FIFO_RELAXED_KHR) ? " fifo-relaxed" : "",
             has_mode(VK_PRESENT_MODE_MAILBOX_KHR) ? " mailbox" : "",
             has_mode(VK_PRESENT_MODE_IMMEDIATE_KHR) ? " immediate" : "");
    snprintf(sGpuInfo, sizeof sGpuInfo, "%s (Vulkan %u.%u.%u)", sProps.deviceName,
             VK_API_VERSION_MAJOR(sProps.apiVersion), VK_API_VERSION_MINOR(sProps.apiVersion),
             VK_API_VERSION_PATCH(sProps.apiVersion));
    return 1;
}

static void vk_shutdown(void) {
    if (sDev != VK_NULL_HANDLE) {
        device_idle();
        if (sPipeStat.made + sPipeStat.warm > 0) {
            printf("ttt: vk: %llu render passes, %llu layout changes, %llu submissions, %llu descriptor sets\n",
                   (unsigned long long)sCount.passes, (unsigned long long)sCount.barriers,
                   (unsigned long long)sCount.submits, (unsigned long long)sCount.sets);
            printf("ttt: vk: the window thread waited %u ms for frame slots (the GPU behind), %u ms for read backs, %u "
                   "ms for swapchain images; %u ms in presents, %u ms in submissions (%u ms in the window's), on %s\n",
                   (unsigned)(sCount.slotNs / 1000000), (unsigned)(sCount.readNs / 1000000),
                   (unsigned)(sCount.acquireNs / 1000000), (unsigned)(sCount.presentNs / 1000000),
                   (unsigned)((sCount.submitNs + sCount.submitWinNs) / 1000000),
                   (unsigned)(sCount.submitWinNs / 1000000), sSubOn ? "the submission thread" : "the window thread");
            printf("ttt: vk: pipelines: %u made at start from %s (%u ms), %u made while drawing (%u ms)\n",
                   sPipeStat.warm, sPipeStat.seeded ? "built-in states" : "the cache file",
                   (unsigned)(sPipeStat.warmNs / 1000000), sPipeStat.made, (unsigned)(sPipeStat.ns / 1000000));
        }
        cache_write();
    }
    sub_stop();
    swap_destroy();
    if (sDev != VK_NULL_HANDLE) {
        vkDestroyDevice(sDev, NULL); /* (the driver frees what is left with it) */
    }
    if (sInstance != VK_NULL_HANDLE) {
        if (sSurface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(sInstance, sSurface, NULL);
        }
        vkDestroyInstance(sInstance, NULL);
    }
    reset();
}

const GpuOps gGpuVk = {
        .name = "vk",
        .init = vk_init,
        .shutdown = vk_shutdown,
        .describe = vk_describe,
        .gpuInfo = vk_gpu_info,
        .limit = vk_limit,
        .stats = vk_stats,
        .texCreate = vk_tex_create,
        .texDestroy = vk_tex_destroy,
        .texSampling = vk_tex_sampling,
        .texUpload = vk_tex_upload,
        .texMipmaps = vk_tex_mipmaps,
        .bufCreate = vk_buf_create,
        .bufMap = vk_buf_map,
        .bufUnmap = vk_buf_unmap,
        .bindTex = vk_bind_tex,
        .bindTexelBuf = vk_bind_texel_buf,
        .bindVertices = vk_bind_vertices,
        .target = vk_target,
        .viewport = vk_viewport,
        .scissor = vk_scissor,
        .program = vk_program,
        .params = vk_params,
        .state = vk_state,
        .draw = vk_draw,
        .clear = vk_clear,
        .copy = vk_copy,
        .read = vk_read,
        .finish = vk_finish,
        .queryPool = vk_query_pool,
        .queryBegin = vk_query_begin,
        .queryEnd = vk_query_end,
        .queryStamp = vk_query_stamp,
        .queryResult = vk_query_result,
        .samplesBegin = vk_samples_begin,
        .samplesEnd = vk_samples_end,
        .present = vk_present,
        .swap = vk_swap,
        .readWindow = vk_read_window,
        .vsync = vk_vsync,
};
