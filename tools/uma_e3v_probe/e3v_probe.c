// SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
//
// UMA E3V probe: compares canonical guest-memory backings on Linux AMDGPU + RADV.
//
// A "region" is a piece of guest physical memory that the CPU and the GPU must both access
// without copies. Backends (--backend):
//   udmabuf  E3 control: sealed memfd -> UDMABUF_CREATE -> dma-buf -> vkAllocateMemory import.
//            CPU uses the memfd mapping (ordinary shmem pages).
//   local    Vulkan-owned, not exportable (RADV: VM_ALWAYS_VALID, no BO list entry).
//            CPU: vkMapMemory2 + VK_EXT_map_memory_placed at a chosen address. Extra CPU
//            aliases at any offset: mmap of RADV's own DRM file at the BO's mmap offset
//            (whole BO, from its start: the only form drm_gem_mmap accepts) + mremap of the
//            piece. The DRM file and offset are found in /proc/self/{maps,fd}.
//   export   Vulkan-owned, exportable as dma-buf (RADV: not VM_ALWAYS_VALID, global BO list).
//            CPU: mmap of the dma-buf fd at any offset.
//   gem      GEM BO created by this program on its own render-node file (own GPU VM),
//            exported as dma-buf and imported into Vulkan. CPU: mmap of the dma-buf.
// Memory kind for local/export/gem (--mem): cached (GTT, snooped), wc (GTT USWC), vram.
//
// Modes (--mode):
//   correct   correctness matrix (C1..C12), prints RESULT lines
//   perf      allocation/mapping/CPU/GPU bandwidth/latency measurements, prints PERF lines
//   submit    submission overhead with N extra allocations of this backend (--bos N)
//
// Build: see Makefile. Run: ./e3v_probe --backend local --mem cached --mode correct
// Exit:  0 all run tests passed, 1 a test failed, 2 setup error.

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/udmabuf.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>
#include <drm/amdgpu_drm.h>
#include <drm/drm.h>

#define KIB (1024ull)
#define MIB (1024ull * 1024ull)
#define GUEST_PAGE (16 * KIB)

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        VkResult r_ = (x);                                                                         \
        if (r_ != VK_SUCCESS) {                                                                    \
            fprintf(stderr, "%s:%d %s -> %d\n", __FILE__, __LINE__, #x, r_);                       \
            exit(2);                                                                               \
        }                                                                                          \
    } while (0)

static const uint32_t spv_copy[] =
#include "shaders/copy.inc"
    ;
static const uint32_t spv_fill[] =
#include "shaders/fill.inc"
    ;
static const uint32_t spv_reduce[] =
#include "shaders/reduce.inc"
    ;
static const uint32_t spv_atomic[] =
#include "shaders/atomic.inc"
    ;
static const uint32_t spv_pingpong[] =
#include "shaders/pingpong.inc"
    ;
static const uint32_t spv_spin[] =
#include "shaders/spin.inc"
    ;

enum { K_UDMABUF, K_LOCAL, K_EXPORT, K_GEM };
enum { M_CACHED, M_WC, M_VRAM };
static const char* kind_names[] = {"udmabuf", "local", "export", "gem"};
static const char* mem_names[] = {"cached", "wc", "vram"};

static int g_kind = K_LOCAL, g_mem = M_CACHED, g_failed = 0, g_device = 0;
static const char* g_mode = "correct";
static size_t g_region_mib = 64;
static int g_bos = 0, g_iters = 2000;
static size_t g_bo_kib = 64;

static double now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static void result(const char* test, int ok, const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    const char* s = ok > 0 ? "PASS" : ok == 0 ? "FAIL" : ok == -1 ? "SKIP" : "INFO";
    printf("RESULT backend=%s mem=%s test=%s status=%s %s\n", kind_names[g_kind], mem_names[g_mem],
           test, s, buf);
    fflush(stdout);
    if (ok == 0)
        g_failed = 1;
}

static void perf(const char* metric, double value, const char* unit, const char* fmt, ...) {
    char buf[256] = "";
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
    }
    printf("PERF backend=%s mem=%s metric=%s value=%.4f unit=%s %s\n", kind_names[g_kind],
           mem_names[g_mem], metric, value, unit, buf);
    fflush(stdout);
}

static int cmp_d(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return x < y ? -1 : x > y;
}
static double pct(double* v, int n, double p) {
    qsort(v, n, sizeof *v, cmp_d);
    int i = (int)(p * (n - 1) + 0.5);
    return v[i];
}

// ------------------------------------------------------------------------------------------
// Vulkan context

static VkInstance inst;
static VkPhysicalDevice phys;
static VkDevice dev;
static VkQueue queue;
static uint32_t qfam;
static VkPhysicalDeviceMemoryProperties memprops;
static VkCommandPool pool;
static VkCommandBuffer cmd;
static VkFence fence;
static VkQueryPool qpool;
static double ts_period_ns;
static VkPipelineLayout playout;
static VkPipeline pipe_copy, pipe_fill, pipe_reduce, pipe_atomic, pipe_pingpong, pipe_spin;
static PFN_vkGetMemoryFdKHR pGetMemoryFd;
static PFN_vkGetMemoryFdPropertiesKHR pGetMemoryFdProps;
static PFN_vkMapMemory2KHR pMapMemory2;
static PFN_vkUnmapMemory2KHR pUnmapMemory2;
static VkDeviceSize placed_align;

static VkPipeline make_pipe(const uint32_t* code, size_t size) {
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, 0, 0, size, code};
    VkShaderModule m;
    CHECK(vkCreateShaderModule(dev, &mi, 0, &m));
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = (VkPipelineShaderStageCreateInfo){VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                 0, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main"};
    ci.layout = playout;
    VkPipeline p;
    CHECK(vkCreateComputePipelines(dev, 0, 1, &ci, 0, &p));
    vkDestroyShaderModule(dev, m, 0);
    return p;
}

static void vk_init(void) {
    VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, 0, "e3v_probe", 1, 0, 0,
                            VK_API_VERSION_1_3};
    VkInstanceCreateInfo ici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, 0, 0, &ai};
    CHECK(vkCreateInstance(&ici, 0, &inst));
    uint32_t n = 8;
    VkPhysicalDevice pds[8];
    CHECK(vkEnumeratePhysicalDevices(inst, &n, pds));
    if ((uint32_t)g_device >= n) {
        fprintf(stderr, "no device %d\n", g_device);
        exit(2);
    }
    phys = pds[g_device];
    VkPhysicalDeviceMapMemoryPlacedPropertiesEXT mpp = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 pp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &mpp};
    vkGetPhysicalDeviceProperties2(phys, &pp);
    placed_align = mpp.minPlacedMemoryMapAlignment;
    ts_period_ns = pp.properties.limits.timestampPeriod;
    vkGetPhysicalDeviceMemoryProperties(phys, &memprops);
    printf("INFO device=\"%s\" driver=%u.%u.%u placed_align=%llu\n", pp.properties.deviceName,
           VK_VERSION_MAJOR(pp.properties.driverVersion), VK_VERSION_MINOR(pp.properties.driverVersion),
           VK_VERSION_PATCH(pp.properties.driverVersion), (unsigned long long)placed_align);

    uint32_t nq = 8;
    VkQueueFamilyProperties qf[8];
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
    qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; ++i)
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qf[i].queueFlags & VK_QUEUE_COMPUTE_BIT)) {
            qfam = i;
            break;
        }
    if (qfam == UINT32_MAX) {
        fprintf(stderr, "no graphics+compute queue\n");
        exit(2);
    }

    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT mpf = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
    mpf.memoryMapPlaced = VK_TRUE;
    mpf.memoryUnmapReserve = VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &mpf};
    // shadPS4 enables BDA; on RADV this switches the device to a global BO list.
    f12.bufferDeviceAddress = VK_TRUE;
    f12.timelineSemaphore = VK_TRUE;
    VkPhysicalDeviceVulkan13Features f13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &f12};
    f13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceFeatures2 f2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    f2.features.shaderInt64 = VK_TRUE;
    const char* exts[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
                          "VK_KHR_map_memory2", "VK_EXT_map_memory_placed"};
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, 0, 0, qfam, 1, &prio};
    VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &f2, 0, 1, &qci, 0, 0, 4, exts};
    CHECK(vkCreateDevice(phys, &dci, 0, &dev));
    vkGetDeviceQueue(dev, qfam, 0, &queue);
    pGetMemoryFd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdKHR");
    pGetMemoryFdProps = (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(dev, "vkGetMemoryFdPropertiesKHR");
    pMapMemory2 = (PFN_vkMapMemory2KHR)vkGetDeviceProcAddr(dev, "vkMapMemory2KHR");
    pUnmapMemory2 = (PFN_vkUnmapMemory2KHR)vkGetDeviceProcAddr(dev, "vkUnmapMemory2KHR");

    VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0,
                                   VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, qfam};
    CHECK(vkCreateCommandPool(dev, &pci, 0, &pool));
    VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CHECK(vkCreateFence(dev, &fci, 0, &fence));
    VkQueryPoolCreateInfo qpi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, 0, 0, VK_QUERY_TYPE_TIMESTAMP, 2};
    CHECK(vkCreateQueryPool(dev, &qpi, 0, &qpool));
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, 0, 0, 0, 0, 1, &pcr};
    CHECK(vkCreatePipelineLayout(dev, &pli, 0, &playout));
    pipe_copy = make_pipe(spv_copy, sizeof spv_copy);
    pipe_fill = make_pipe(spv_fill, sizeof spv_fill);
    pipe_reduce = make_pipe(spv_reduce, sizeof spv_reduce);
    pipe_atomic = make_pipe(spv_atomic, sizeof spv_atomic);
    pipe_pingpong = make_pipe(spv_pingpong, sizeof spv_pingpong);
    pipe_spin = make_pipe(spv_spin, sizeof spv_spin);
}

static void cmd_begin(void) {
    CHECK(vkResetCommandBuffer(cmd, 0));
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0,
                                   VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    CHECK(vkBeginCommandBuffer(cmd, &bi));
}

// Full memory barrier between commands in one command buffer.
static void cmd_barrier(void) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0,
                          VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                          VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
                         &mb, 0, 0, 0, 0);
}

// Ends the command buffer with a device -> host barrier (as E3 does on every submit).
static void cmd_end_host(void) {
    VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, 0, VK_ACCESS_MEMORY_WRITE_BIT,
                          VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, 0,
                         0, 0);
    CHECK(vkEndCommandBuffer(cmd));
}

static void submit_nowait(void) {
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO, 0, 0, 0, 0, 1, &cmd};
    CHECK(vkQueueSubmit(queue, 1, &si, fence));
}
static void wait_fence(void) {
    CHECK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 20ull * 1000 * 1000 * 1000));
    CHECK(vkResetFences(dev, 1, &fence));
}
static void submit_wait(void) {
    submit_nowait();
    wait_fence();
}

static void push(VkPipeline p, const void* pc, uint32_t size, uint32_t groups) {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
    vkCmdPushConstants(cmd, playout, VK_SHADER_STAGE_COMPUTE_BIT, 0, size, pc);
    vkCmdDispatch(cmd, groups, 1, 1);
}
static void gpu_copy(uint64_t src, uint64_t dst, uint64_t bytes, uint32_t groups) {
    struct { uint64_t s, d; uint32_t n, pad; } pc = {src, dst, (uint32_t)(bytes / 16), 0};
    push(pipe_copy, &pc, sizeof pc, groups);
}
static void gpu_fill(uint64_t dst, uint64_t bytes, uint32_t seed, uint32_t groups) {
    struct { uint64_t d; uint32_t n, seed; } pc = {dst, (uint32_t)(bytes / 4), seed};
    push(pipe_fill, &pc, sizeof pc, groups);
}
static uint32_t fill_word(uint32_t seed, uint32_t i) { return seed ^ (i * 0x9E3779B1u); }

// ------------------------------------------------------------------------------------------
// Regions

typedef struct {
    int kind;
    size_t size;
    VkDeviceMemory mem;
    VkBuffer buf;
    uint64_t gpu;
    uint8_t* cpu;      // primary CPU view
    int memfd;         // udmabuf: the guest backing memfd
    int dmabuf;        // udmabuf/export/gem: dma-buf fd (owned here unless passed to Vulkan)
    int drm_fd;        // local: RADV's DRM file; gem: our own DRM file
    off_t drm_off;     // local: mmap offset of the BO in RADV's file
    uint32_t gem_handle;
    uint32_t type;
    int placed;        // local: cpu is a placed vkMapMemory2 mapping
} Region;

static uint32_t pick_type(uint32_t bits, int mem) {
    for (uint32_t i = 0; i < memprops.memoryTypeCount; ++i) {
        if (!(bits & (1u << i)))
            continue;
        VkMemoryPropertyFlags f = memprops.memoryTypes[i].propertyFlags;
        if (f & VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD)
            continue;
        const VkMemoryPropertyFlags hv = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if ((f & hv) != hv)
            continue;
        int cached = !!(f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        int local = !!(f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mem == M_CACHED && cached && !local)
            return i;
        if (mem == M_WC && !cached && !local)
            return i;
        if (mem == M_VRAM && local && !cached)
            return i;
    }
    return UINT32_MAX;
}

static VkBuffer make_buffer(size_t size, int external) {
    VkExternalMemoryBufferCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, 0,
                                            VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, external ? &ext : 0, 0, size,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                  VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer b;
    CHECK(vkCreateBuffer(dev, &bci, 0, &b));
    return b;
}

static uint64_t buffer_addr(VkBuffer b) {
    VkBufferDeviceAddressInfo ai = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, 0, b};
    return vkGetBufferDeviceAddress(dev, &ai);
}

static int import_dmabuf(Region* r, int fd, size_t size, VkBuffer buf, int mem) {
    VkMemoryFdPropertiesKHR fp = {VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
    if (pGetMemoryFdProps(dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) != VK_SUCCESS)
        return -1;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(dev, buf, &req);
    uint32_t t = pick_type(fp.memoryTypeBits & req.memoryTypeBits, mem);
    if (t == UINT32_MAX)
        t = pick_type(fp.memoryTypeBits & req.memoryTypeBits, M_CACHED);
    if (t == UINT32_MAX)
        return -1;
    VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, 0,
                                   VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd};
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp,
                                    VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, size, t};
    if (vkAllocateMemory(dev, &mai, 0, &r->mem) != VK_SUCCESS)
        return -1; // fd still ours
    r->type = t;
    return 0;
}

// Finds which open file of this process is RADV's DRM file, and the BO's mmap offset in it,
// from the placed mapping at `addr` (a mapping of that file at that offset).
static int find_drm_mapping(void* addr, int* out_fd, off_t* out_off) {
    FILE* f = fopen("/proc/self/maps", "r");
    char line[512], path[256] = "";
    unsigned long long off = 0;
    int found = 0;
    while (f && fgets(line, sizeof line, f)) {
        unsigned long long s, e;
        char perm[8];
        if (sscanf(line, "%llx-%llx %7s %llx %*s %*s %255s", &s, &e, perm, &off, path) >= 4 &&
            s == (unsigned long long)(uintptr_t)addr) {
            found = 1;
            break;
        }
    }
    if (f)
        fclose(f);
    if (!found || strncmp(path, "/dev/dri/", 9) != 0)
        return -1;
    DIR* d = opendir("/proc/self/fd");
    struct dirent* de;
    int res = -1;
    while (d && (de = readdir(d))) {
        int fd = atoi(de->d_name);
        char lp[64], target[256];
        snprintf(lp, sizeof lp, "/proc/self/fd/%d", fd);
        ssize_t n = readlink(lp, target, sizeof target - 1);
        if (n <= 0)
            continue;
        target[n] = 0;
        if (strcmp(target, path) != 0)
            continue;
        // Only the DRM file that owns the BO may map its offset (drm_vma_node_is_allowed).
        void* p = mmap(0, 4096, PROT_READ, MAP_SHARED, fd, (off_t)off);
        if (p != MAP_FAILED) {
            munmap(p, 4096);
            *out_fd = fd;
            *out_off = (off_t)off;
            res = 0;
            break;
        }
    }
    if (d)
        closedir(d);
    return res;
}

static void* reserve_va(size_t size, size_t align) {
    uint8_t* p = mmap(0, size + align, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED)
        return 0;
    uintptr_t a = ((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1);
    if (a > (uintptr_t)p)
        munmap(p, a - (uintptr_t)p);
    munmap((void*)(a + size), (uintptr_t)p + size + align - (a + size));
    return (void*)a;
}

static int gem_create(int fd, size_t size, int mem, uint32_t* handle) {
    union drm_amdgpu_gem_create c;
    memset(&c, 0, sizeof c);
    c.in.bo_size = size;
    c.in.alignment = 4096;
    c.in.domains = mem == M_VRAM ? AMDGPU_GEM_DOMAIN_VRAM : AMDGPU_GEM_DOMAIN_GTT;
    c.in.domain_flags = AMDGPU_GEM_CREATE_CPU_ACCESS_REQUIRED | AMDGPU_GEM_CREATE_EXPLICIT_SYNC;
    if (mem == M_WC)
        c.in.domain_flags |= AMDGPU_GEM_CREATE_CPU_GTT_USWC;
    if (ioctl(fd, DRM_IOCTL_AMDGPU_GEM_CREATE, &c))
        return -1;
    *handle = c.out.handle;
    return 0;
}

// Creates a region of `size` bytes. Returns 0 on success; on failure prints why.
static int region_create(Region* r, int kind, int mem, size_t size, int want_cpu) {
    memset(r, 0, sizeof *r);
    r->kind = kind;
    r->size = size;
    r->memfd = r->dmabuf = r->drm_fd = -1;
    if (kind == K_UDMABUF) {
        r->memfd = memfd_create("e3v-backing", MFD_ALLOW_SEALING);
        if (r->memfd < 0 || ftruncate(r->memfd, size) || fcntl(r->memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
            perror("memfd");
            return -1;
        }
        int ud = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
        if (ud < 0) {
            perror("/dev/udmabuf");
            return -1;
        }
        struct udmabuf_create c = {.memfd = r->memfd, .flags = UDMABUF_FLAGS_CLOEXEC, .offset = 0, .size = size};
        int fd = ioctl(ud, UDMABUF_CREATE, &c);
        close(ud);
        if (fd < 0) {
            perror("UDMABUF_CREATE");
            return -1;
        }
        r->buf = make_buffer(size, 1);
        if (import_dmabuf(r, fd, size, r->buf, M_CACHED)) {
            fprintf(stderr, "udmabuf import failed\n");
            close(fd);
            return -1;
        }
        if (want_cpu) {
            r->cpu = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, r->memfd, 0);
            if (r->cpu == MAP_FAILED)
                return -1;
        }
    } else if (kind == K_LOCAL || kind == K_EXPORT) {
        r->buf = make_buffer(size, kind == K_EXPORT);
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, r->buf, &req);
        uint32_t bits = req.memoryTypeBits;
        r->type = pick_type(bits, mem);
        if (r->type == UINT32_MAX) {
            fprintf(stderr, "no memory type for %s\n", mem_names[mem]);
            return -1;
        }
        VkExportMemoryAllocateInfo exp = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, 0,
                                          VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
        VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                        kind == K_EXPORT ? &exp : 0, VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
        VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, size, r->type};
        VkResult vr = vkAllocateMemory(dev, &mai, 0, &r->mem);
        if (vr != VK_SUCCESS) {
            fprintf(stderr, "vkAllocateMemory(%zu MiB) -> %d\n", size / MIB, vr);
            return -1;
        }
        if (kind == K_EXPORT) {
            VkMemoryGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, 0, r->mem,
                                       VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT};
            CHECK(pGetMemoryFd(dev, &gi, &r->dmabuf));
            if (want_cpu) {
                r->cpu = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, r->dmabuf, 0);
                if (r->cpu == MAP_FAILED) {
                    perror("mmap dma-buf");
                    return -1;
                }
            }
        } else if (want_cpu) {
            void* va = reserve_va(size, 2 * MIB);
            VkMemoryMapPlacedInfoEXT pl = {VK_STRUCTURE_TYPE_MEMORY_MAP_PLACED_INFO_EXT, 0, va};
            VkMemoryMapInfoKHR mi = {VK_STRUCTURE_TYPE_MEMORY_MAP_INFO_KHR, &pl, VK_MEMORY_MAP_PLACED_BIT_EXT,
                                     r->mem, 0, VK_WHOLE_SIZE};
            void* out = 0;
            vr = pMapMemory2(dev, &mi, &out);
            if (vr != VK_SUCCESS || out != va) {
                fprintf(stderr, "placed map -> %d (%p vs %p)\n", vr, out, va);
                return -1;
            }
            r->cpu = out;
            r->placed = 1;
            if (find_drm_mapping(va, &r->drm_fd, &r->drm_off))
                fprintf(stderr, "note: RADV DRM file of the placed map not found; no extra aliases\n");
        }
    } else { // K_GEM
        r->drm_fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
        if (r->drm_fd < 0 || gem_create(r->drm_fd, size, mem, &r->gem_handle)) {
            perror("GEM_CREATE");
            return -1;
        }
        struct drm_prime_handle ph = {.handle = r->gem_handle, .flags = DRM_CLOEXEC | DRM_RDWR};
        if (ioctl(r->drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) {
            perror("PRIME_HANDLE_TO_FD");
            return -1;
        }
        r->dmabuf = ph.fd;
        int vkfd = dup(r->dmabuf);
        r->buf = make_buffer(size, 1);
        if (import_dmabuf(r, vkfd, size, r->buf, mem)) {
            fprintf(stderr, "gem import failed\n");
            close(vkfd);
            return -1;
        }
        if (want_cpu) {
            r->cpu = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, r->dmabuf, 0);
            if (r->cpu == MAP_FAILED) {
                perror("mmap gem dma-buf");
                return -1;
            }
        }
    }
    CHECK(vkBindBufferMemory(dev, r->buf, r->mem, 0));
    r->gpu = buffer_addr(r->buf);
    return 0;
}

static void region_destroy(Region* r) {
    if (r->cpu) {
        if (r->placed) {
            VkMemoryUnmapInfoKHR ui = {VK_STRUCTURE_TYPE_MEMORY_UNMAP_INFO_KHR, 0, 0, r->mem};
            pUnmapMemory2(dev, &ui);
        } else {
            munmap(r->cpu, r->size);
        }
    }
    vkDestroyBuffer(dev, r->buf, 0);
    vkFreeMemory(dev, r->mem, 0);
    if (r->kind != K_LOCAL && r->drm_fd >= 0) {
        if (r->gem_handle) {
            struct drm_gem_close gc = {.handle = r->gem_handle};
            ioctl(r->drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
        }
        close(r->drm_fd);
    }
    if (r->dmabuf >= 0)
        close(r->dmabuf);
    if (r->memfd >= 0)
        close(r->memfd);
    memset(r, 0, sizeof *r);
}

// Maps [off, off+len) of the region's physical memory at CPU address dst (MAP_FIXED).
static int alias_map(Region* r, size_t off, size_t len, void* dst) {
    if (r->kind == K_UDMABUF)
        return mmap(dst, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, r->memfd, off) == dst ? 0 : -1;
    if (r->kind == K_EXPORT || r->kind == K_GEM)
        return mmap(dst, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, r->dmabuf, off) == dst ? 0 : -1;
    if (r->drm_fd < 0)
        return -1;
    uint8_t* whole = mmap(0, r->size, PROT_READ | PROT_WRITE, MAP_SHARED, r->drm_fd, r->drm_off);
    if (whole == MAP_FAILED)
        return -1;
    void* moved = mremap(whole + off, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
    if (off)
        munmap(whole, off);
    if (off + len < r->size)
        munmap(whole + off + len, r->size - off - len);
    if (moved != dst) {
        munmap(whole + off, len);
        return -1;
    }
    return 0;
}

// ------------------------------------------------------------------------------------------
// Fault capture for mprotect / unmap checks

static sigjmp_buf jb;
static volatile sig_atomic_t in_probe;
static void on_segv(int sig, siginfo_t* si, void* uc) {
    (void)sig; (void)si; (void)uc;
    if (in_probe)
        siglongjmp(jb, 1);
    _exit(3);
}
static int try_write(volatile uint32_t* p, uint32_t v) {
    in_probe = 1;
    if (sigsetjmp(jb, 1)) {
        in_probe = 0;
        return -1;
    }
    *p = v;
    in_probe = 0;
    return 0;
}
static int try_read(volatile uint32_t* p, uint32_t* v) {
    in_probe = 1;
    if (sigsetjmp(jb, 1)) {
        in_probe = 0;
        return -1;
    }
    *v = *p;
    in_probe = 0;
    return 0;
}

#include "e3v_tests.inc"

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : "";
        if (!strcmp(a, "--backend")) {
            for (int k = 0; k < 4; ++k)
                if (!strcmp(v, kind_names[k]))
                    g_kind = k;
            ++i;
        } else if (!strcmp(a, "--mem")) {
            for (int k = 0; k < 3; ++k)
                if (!strcmp(v, mem_names[k]))
                    g_mem = k;
            ++i;
        } else if (!strcmp(a, "--mode")) {
            g_mode = v;
            ++i;
        } else if (!strcmp(a, "--mib")) {
            g_region_mib = strtoull(v, 0, 0);
            ++i;
        } else if (!strcmp(a, "--bos")) {
            g_bos = atoi(v);
            ++i;
        } else if (!strcmp(a, "--bo-kib")) {
            g_bo_kib = strtoull(v, 0, 0);
            ++i;
        } else if (!strcmp(a, "--iters")) {
            g_iters = atoi(v);
            ++i;
        } else if (!strcmp(a, "--device")) {
            g_device = atoi(v);
            ++i;
        } else {
            fprintf(stderr, "unknown argument %s\n", a);
            return 2;
        }
    }
    if (g_kind == K_UDMABUF)
        g_mem = M_CACHED;
    struct sigaction sa = {0};
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, 0);
    sigaction(SIGBUS, &sa, 0);
    vk_init();
    if (!strcmp(g_mode, "correct"))
        run_correct();
    else if (!strcmp(g_mode, "perf"))
        run_perf();
    else if (!strcmp(g_mode, "submit"))
        run_submit();
    else {
        fprintf(stderr, "unknown mode %s\n", g_mode);
        return 2;
    }
    vkDeviceWaitIdle(dev);
    return g_failed;
}
