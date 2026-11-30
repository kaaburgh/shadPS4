// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string_view>

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <linux/fs.h>
// linux/fs.h defines BLOCK_SIZE, which Core::Blockpool also names.
#undef BLOCK_SIZE
#undef BLOCK_SIZE_BITS
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <boost/container/small_vector.hpp>
#include "common/alignment.h"
#include "common/div_ceil.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "core/emulator_settings.h"
#include "core/memory/kernel.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/shared_backing.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"

namespace VideoCore {

namespace {

constexpr auto HostHandleType = vk::ExternalMemoryHandleTypeFlagBits::eHostAllocationEXT;
constexpr auto DmaBufHandleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
constexpr u64 HostChunkBytes = 256_MB;
constexpr u64 DmaBufChunkBytes = 16_MB;
constexpr u64 DmaBufBudgetBytes = 64_MB;

#ifdef __linux__
u64 DmaBufSizeOption(const char* name, u64 fallback) {
    const char* value = std::getenv(name);
    if (!value) {
        return fallback;
    }
    const std::string_view text{value};
    const auto* end = value + text.size();
    u64 mib{};
    const auto [ptr, error] = std::from_chars(value, end, mib);
    if (error != std::errc{} || ptr != end || mib == 0 ||
        mib > std::numeric_limits<u64>::max() / 1_MB) {
        LOG_WARNING(Render_Vulkan, "UMA shared backing: invalid {}='{}'; using {} MiB", name, text,
                    fallback / 1_MB);
        return fallback;
    }
    return mib * 1_MB;
}
#endif

} // Anonymous namespace

SharedBacking::SharedBacking(const Vulkan::Instance& instance_, Core::MemoryManager& memory)
    : instance{instance_}, requested{Core::IsUmaSharedBackingRequested()} {
    if (!requested) {
        return;
    }
    if (!instance.IsBufferDeviceAddressSupported()) {
        LOG_WARNING(Render_Vulkan, "UMA shared backing: BDA unavailable; backend=mirror");
        return;
    }

    auto& address_space = memory.GetAddressSpace();
    backing_base = address_space.BackingBase();
#ifdef __linux__
    if (instance.GetDriverID() == vk::DriverId::eMesaRadv) {
        const bool e3v = Core::UmaE3vRequested() != Core::UmaE3vMode::Off;
        const char* e3v_only_env = std::getenv("SHADPS4_UMA_E3V_ONLY");
        const bool e3v_only = e3v && e3v_only_env && std::string_view{e3v_only_env} == "1";
        const bool dma_buf =
            !e3v_only && InitDmaBuf(address_space.GetBackingFd(), address_space.GetBackingSize());
        if (!dma_buf) {
            if (!e3v) {
                return;
            }
            // E3V without the E3 importer: chunks that are not promoted use the mirror.
            backend = Backend::Mirror;
            chunk_size = DmaBufSizeOption("SHADPS4_UMA_DMABUF_CHUNK_MB", DmaBufChunkBytes);
            backing_size = Common::AlignDown(address_space.GetBackingSize(), 1_MB);
        }
        if (e3v && !InitE3v(address_space, memory.GetFlexiblePool().GetBaseOffset()) && !dma_buf) {
            return;
        }
    } else
#endif
    {
        if (!instance.IsExternalMemoryHostSupported()) {
            LOG_WARNING(
                Render_Vulkan,
                "UMA shared backing: VK_EXT_external_memory_host unavailable; backend=mirror");
            return;
        }
        const auto alignment = instance.MinImportedHostPointerAlignment();
        if (alignment == 0 || HostChunkBytes % alignment != 0 ||
            reinterpret_cast<uintptr_t>(backing_base) % alignment != 0) {
            LOG_WARNING(Render_Vulkan,
                        "UMA shared backing: invalid host alignment {:#x}; backend=mirror",
                        alignment);
            return;
        }
        backend = Backend::HostPointer;
        chunk_size = HostChunkBytes;
        backing_size = Common::AlignDown(address_space.GetBackingSize(), alignment);
        budget_bytes = backing_size;
    }
    chunks.resize(Common::DivCeil(backing_size, chunk_size));
    enabled.store(true, std::memory_order_relaxed);
    LOG_INFO(Render_Vulkan,
             "UMA shared backing enabled: backend={}, chunk_bytes={}, budget_bytes={}",
             BackendName(), chunk_size, budget_bytes);
}

#ifdef __linux__
bool SharedBacking::InitDmaBuf(int fd, u64 size) {
    if (!instance.IsExternalMemoryDmaBufSupported()) {
        LOG_WARNING(Render_Vulkan,
                    "UMA shared backing: RADV DMA-BUF fd extensions unavailable; backend=mirror");
        return false;
    }
    const auto external = instance.GetPhysicalDevice()
                              .getExternalBufferProperties(vk::PhysicalDeviceExternalBufferInfo{
                                  .usage = AllFlags,
                                  .handleType = DmaBufHandleType,
                              })
                              .externalMemoryProperties;
    if (!(external.externalMemoryFeatures & vk::ExternalMemoryFeatureFlagBits::eImportable) ||
        !(external.compatibleHandleTypes & DmaBufHandleType)) {
        LOG_WARNING(Render_Vulkan,
                    "UMA shared backing: DMA-BUF buffer usage is not importable; backend=mirror");
        return false;
    }
    const int seals = fcntl(fd, F_GET_SEALS);
    if (seals < 0 || (seals & F_SEAL_SHRINK) == 0) {
        LOG_WARNING(Render_Vulkan, "UMA shared backing: memfd lacks F_SEAL_SHRINK; backend=mirror");
        return false;
    }
    s64 limit_mib{};
    std::ifstream limit{"/sys/module/udmabuf/parameters/size_limit_mb"};
    const long page_size = sysconf(_SC_PAGESIZE);
    if (!(limit >> limit_mib) || limit_mib <= 0 || page_size <= 0) {
        LOG_WARNING(Render_Vulkan,
                    "UMA shared backing: udmabuf limit or page size unavailable; backend=mirror");
        return false;
    }
    const u64 requested_chunk = DmaBufSizeOption("SHADPS4_UMA_DMABUF_CHUNK_MB", DmaBufChunkBytes);
    const u64 kernel_limit = std::min<u64>(limit_mib, requested_chunk / 1_MB) * 1_MB;
    const u64 runtime_limit =
        std::min({kernel_limit, instance.MaxBufferSize(), instance.MaxMemoryAllocationSize()});
    chunk_size = Common::AlignDown(runtime_limit, static_cast<u64>(page_size));
    if (chunk_size == 0) {
        LOG_WARNING(Render_Vulkan,
                    "UMA shared backing: udmabuf limit below a page; backend=mirror");
        return false;
    }
    budget_bytes = DmaBufSizeOption("SHADPS4_UMA_DMABUF_BUDGET_MB", DmaBufBudgetBytes);
    if (budget_bytes < chunk_size) {
        budget_bytes = std::max(DmaBufBudgetBytes, chunk_size);
        LOG_WARNING(Render_Vulkan,
                    "UMA shared backing: DMA-BUF budget below one chunk; using {} bytes",
                    budget_bytes);
    }
    backing_size = Common::AlignDown(size, static_cast<u64>(page_size));
    udmabuf_fd = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
    if (udmabuf_fd < 0) {
        LOG_WARNING(Render_Vulkan, "UMA shared backing: open /dev/udmabuf: {}; backend=mirror",
                    strerror(errno));
        return false;
    }
    backing_fd = fd;
    dma_buf_dedicated_only =
        bool(external.externalMemoryFeatures & vk::ExternalMemoryFeatureFlagBits::eDedicatedOnly);
    backend = Backend::DmaBuf;
    return true;
}
#endif

SharedBacking::~SharedBacking() {
    Release();
}

void SharedBacking::Release() {
    // Arenas go first: their binds reference chunk memory.
    if (!physical_arenas.empty() || crossing_lookups != 0) {
        LOG_INFO(Render_Vulkan, "UMA physical arenas: arenas={}, crossing_lookups={}",
                 physical_arenas.size(), crossing_lookups);
    }
    physical_arenas.clear();
    pending_physical_binds.clear();
#ifdef __linux__
    ReleaseE3v();
#endif
    // Each Chunk destroys its buffer before freeing the imported memory.
    const bool was_enabled = enabled.exchange(false, std::memory_order_relaxed);
    if (requested && (was_enabled || !chunks.empty())) {
        LOG_INFO(Render_Vulkan,
                 "UMA shared backing summary: backend={}, import_attempts={}, import_successes={}, "
                 "import_failures={}, live_chunks={}, live_bytes={}",
                 was_enabled ? BackendName() : "mirror", import_attempts, live_chunks,
                 import_attempts - live_chunks, live_chunks, imported_bytes);
    }
    chunks.clear();
    live_chunks = 0;
    imported_bytes = 0;
#ifdef __linux__
    if (udmabuf_fd >= 0) {
        close(std::exchange(udmabuf_fd, -1));
    }
#endif
    if (was_enabled) {
        LOG_INFO(Render_Vulkan, "UMA shared backing: imported buffers, memory and fd released");
    }
}

const char* SharedBacking::BackendName() const {
    switch (backend) {
    case Backend::HostPointer:
        return "host-pointer";
    case Backend::DmaBuf:
        return "dma-buf";
    case Backend::Mirror:
        return "mirror";
    }
    return "mirror";
}

std::optional<std::pair<Buffer*, u64>> SharedBacking::Lookup(PAddr phys_addr, u64 size) {
    if (!IsEnabled() || size == 0 || phys_addr >= backing_size || size > backing_size - phys_addr) {
        return std::nullopt;
    }
    const u64 index = phys_addr / chunk_size;
    if ((phys_addr + size - 1) / chunk_size != index) {
        return LookupCrossing(phys_addr, size);
    }
    const auto chunk = ChunkMemory(index);
    if (!chunk) {
        return std::nullopt;
    }
    return std::make_pair(chunk->first, phys_addr % chunk_size);
}

std::optional<std::pair<Buffer*, vk::DeviceMemory>> SharedBacking::ChunkMemory(u64 index) {
#ifdef __linux__
    if (gpu_chunks) {
        if (const GpuChunk* gpu = gpu_chunks[index].load(std::memory_order_acquire)) {
            if (e3v_lookups.fetch_add(1, std::memory_order_relaxed) == 0) {
                LOG_INFO(Render_Vulkan, "UMA E3V: first lookup served by chunk {} ({:#x})", index,
                         index * chunk_size);
            }
            return std::make_pair(gpu->buffer.get(), *gpu->memory);
        }
    }
#endif
    if (backend == Backend::Mirror) {
        return std::nullopt;
    }
    Chunk* chunk = GetChunk(index);
    if (!chunk) {
        return std::nullopt;
    }
    return std::make_pair(chunk->buffer.get(), *chunk->memory);
}

// A range across chunks is served from a physical arena: a sparse buffer over physical
// [k * stride, k * stride + span) into which the chunks it covers are bound. Arenas overlap by
// half, so every range of at most `stride` bytes lies inside one. Arenas and binds are made on
// first use; the binds are submitted with the BufferCache's arena binds, ahead of the work.
std::optional<std::pair<Buffer*, u64>> SharedBacking::LookupCrossing(PAddr phys_addr, u64 size) {
    if (!physical_arenas_enabled || size > PhysicalArenaStride) {
        return std::nullopt;
    }
    const u64 k = phys_addr / PhysicalArenaStride;
    const u64 arena_base = k * PhysicalArenaStride;
    const u64 arena_size = std::min(PhysicalArenaSpan, backing_size - arena_base);
    if (phys_addr + size > arena_base + arena_size) {
        return std::nullopt;
    }
    const u64 first = phys_addr / chunk_size;
    const u64 last = (phys_addr + size - 1) / chunk_size;
    // Every chunk must be available before anything is bound.
    boost::container::small_vector<vk::DeviceMemory, 8> memories;
    for (u64 index = first; index <= last; ++index) {
        const auto chunk = ChunkMemory(index);
        if (!chunk) {
            return std::nullopt;
        }
        memories.push_back(chunk->second);
    }
    if (physical_arenas.size() <= k) {
        physical_arenas.resize(k + 1);
    }
    auto& arena = physical_arenas[k];
    if (!arena.buffer) {
        arena.buffer =
            std::make_unique<Buffer>(instance, arena_base, arena_size, MemoryType::Sparse,
                                     fmt::format("UMA physical arena {:#x}", arena_base));
        const auto reqs = instance.GetDevice().getBufferMemoryRequirements(arena.buffer->Handle());
        if (reqs.alignment > chunk_size || chunk_size % reqs.alignment != 0 ||
            arena_base % reqs.alignment != 0) {
            LOG_WARNING(Render_Vulkan,
                        "UMA physical arenas disabled: sparse alignment {:#x}, chunk {:#x}",
                        reqs.alignment, chunk_size);
            physical_arenas_enabled = false;
            arena.buffer.reset();
            return std::nullopt;
        }
        arena.bound.assign(Common::DivCeil(arena_size, chunk_size), false);
        LOG_INFO(Render_Vulkan, "UMA physical arena {} at {:#x}, size {:#x}", k, arena_base,
                 arena_size);
    }
    for (u64 index = first; index <= last; ++index) {
        const u64 slot = index - arena_base / chunk_size;
        if (arena.bound[slot]) {
            continue;
        }
        const u64 chunk_base = index * chunk_size;
        pending_physical_binds.push_back(PendingBind{
            .buffer = arena.buffer->Handle(),
            .bind =
                vk::SparseMemoryBind{
                    .resourceOffset = chunk_base - arena_base,
                    .size = std::min(chunk_size, backing_size - chunk_base),
                    .memory = memories[index - first],
                    .memoryOffset = 0,
                },
        });
        arena.bound[slot] = true;
    }
    if (++crossing_lookups == 1) {
        LOG_INFO(Render_Vulkan, "UMA: first chunk-crossing range {:#x}+{:#x} served by arena {}",
                 phys_addr, size, k);
    }
    return std::make_pair(arena.buffer.get(), phys_addr - arena_base);
}

void SharedBacking::TakePendingBinds(std::vector<vk::SparseBufferMemoryBindInfo>& infos,
                                     std::vector<vk::SparseMemoryBind>& storage) {
    if (pending_physical_binds.empty()) {
        return;
    }
    // One bind info per bind keeps the storage simple; there are few.
    storage.reserve(storage.size() + pending_physical_binds.size());
    const size_t first = storage.size();
    for (const auto& pending : pending_physical_binds) {
        storage.push_back(pending.bind);
    }
    for (size_t i = 0; i < pending_physical_binds.size(); ++i) {
        infos.push_back(vk::SparseBufferMemoryBindInfo{
            .buffer = pending_physical_binds[i].buffer,
            .bindCount = 1,
            .pBinds = &storage[first + i],
        });
    }
    pending_physical_binds.clear();
}

bool SharedBacking::OverlapsImported(PAddr phys_addr, u64 size) const {
    bool any_gpu = false;
#ifdef __linux__
    any_gpu = gpu_chunks != nullptr;
#endif
    if ((live_chunks == 0 && !any_gpu) || size == 0 || phys_addr >= backing_size) {
        return false;
    }
    const u64 end = phys_addr + std::min(size, backing_size - phys_addr);
    for (u64 index = phys_addr / chunk_size; index <= (end - 1) / chunk_size; ++index) {
        if (chunks[index].buffer) {
            return true;
        }
#ifdef __linux__
        if (gpu_chunks && gpu_chunks[index].load(std::memory_order_acquire)) {
            return true;
        }
#endif
    }
    return false;
}

#ifdef __linux__
bool SharedBacking::InitE3v(Core::AddressSpace& address_space, u64 direct_size) {
    e3v_mode = Core::UmaE3vRequested();
    e3v_phys_limit = direct_size;
    const bool local = e3v_mode == Core::UmaE3vMode::Local;
    const auto fail = [&](std::string_view reason) {
        LOG_WARNING(Render_Vulkan, "UMA E3V ({}): {}; E3V disabled", local ? "local" : "export",
                    reason);
        e3v_mode = Core::UmaE3vMode::Off;
        return false;
    };
    if (local && !instance.IsMapMemoryPlacedSupported()) {
        return fail("VK_EXT_map_memory_placed with memoryMapPlaced/memoryUnmapReserve unavailable");
    }
    if (!local && !instance.IsExternalMemoryDmaBufSupported()) {
        return fail("DMA-BUF export unavailable");
    }
    if (chunk_size == 0 || chunk_size % 1_MB != 0) {
        return fail(fmt::format("chunk size {:#x} is not a multiple of 1 MiB", chunk_size));
    }
    if (EmulatorSettings.IsUserfaultfdTracking()) {
        // userfaultfd cannot register the VM_PFNMAP views of driver-owned memory.
        return fail("userfaultfd memory tracking is enabled");
    }
    // The memory type: host-visible, coherent and cached system memory. On APUs the GPU reads
    // it as fast as the other types, while uncached types make CPU reads ~100x slower.
    const vk::ExternalMemoryBufferCreateInfo external_ci = {.handleTypes = DmaBufHandleType};
    const vk::BufferCreateInfo buffer_ci = {
        .pNext = local ? nullptr : &external_ci,
        .size = chunk_size,
        .usage = AllFlags,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    const auto device = instance.GetDevice();
    auto [create_result, probe] = device.createBufferUnique(buffer_ci);
    if (create_result != vk::Result::eSuccess) {
        return fail(fmt::format("vkCreateBuffer: {}", vk::to_string(create_result)));
    }
    const auto reqs = device.getBufferMemoryRequirements(*probe);
    constexpr auto Wanted = vk::MemoryPropertyFlagBits::eHostVisible |
                            vk::MemoryPropertyFlagBits::eHostCoherent |
                            vk::MemoryPropertyFlagBits::eHostCached;
    const auto& types = instance.GetMemoryProperties().memoryTypes;
    std::optional<u32> type;
    for (u32 bits = reqs.memoryTypeBits; bits != 0; bits &= bits - 1) {
        const u32 i = std::countr_zero(bits);
        const auto flags = types[i].propertyFlags;
        if ((flags & Wanted) == Wanted && !(flags & vk::MemoryPropertyFlagBits::eDeviceLocal) &&
            !(flags & vk::MemoryPropertyFlagBits::eDeviceCoherentAMD)) {
            type = i;
            break;
        }
    }
    if (!type) {
        return fail(fmt::format("no cached host-visible type in {:#x}", reqs.memoryTypeBits));
    }
    e3v_memory_type = *type;
    e3v_budget = DmaBufSizeOption("SHADPS4_UMA_E3V_BUDGET_MB", 1024_MB);
    const u64 count = Common::DivCeil(backing_size, chunk_size);
    gpu_chunks = std::make_unique<std::atomic<GpuChunk*>[]>(count);
    e3v_address_space = &address_space;
    address_space.SetGpuBackingProvider(this);
    LOG_INFO(Render_Vulkan,
             "UMA E3V enabled: mode={}, chunk_bytes={}, budget_bytes={}, memory_type={}, "
             "e3_importer={}",
             local ? "local" : "export", chunk_size, e3v_budget, e3v_memory_type, BackendName());
    return true;
}

// Finds the DRM file and mmap offset of the placed mapping at `address` (RADV maps a BO by
// mmap of its own DRM file at the BO's offset). Only that file may map the offset again, so
// the descriptor is the one an mmap of the offset succeeds on.
bool SharedBacking::FindDrmMapping(void* address, u64* offset) {
    const int maps = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (maps < 0) {
        return false;
    }
    char name[256] = {};
    procmap_query query = {};
    query.size = sizeof(query);
    query.query_addr = reinterpret_cast<u64>(address);
    query.vma_name_addr = reinterpret_cast<u64>(name);
    query.vma_name_size = sizeof(name);
    const int r = ioctl(maps, PROCMAP_QUERY, &query);
    close(maps);
    if (r != 0 || query.vma_start != reinterpret_cast<u64>(address) ||
        std::string_view{name}.substr(0, 9) != "/dev/dri/") {
        LOG_WARNING(Render_Vulkan, "UMA E3V: PROCMAP_QUERY at {}: r={} name='{}'",
                    fmt::ptr(address), r, name);
        return false;
    }
    *offset = query.vma_offset;
    if (drm_fd >= 0) {
        return true;
    }
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) {
        return false;
    }
    while (const dirent* entry = readdir(dir)) {
        const int fd = std::atoi(entry->d_name);
        char target[256] = {};
        const auto link = fmt::format("/proc/self/fd/{}", fd);
        const ssize_t n = readlink(link.c_str(), target, sizeof(target) - 1);
        if (n <= 0 || std::string_view{target, static_cast<size_t>(n)} != name) {
            continue;
        }
        void* test = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, static_cast<off_t>(*offset));
        if (test != MAP_FAILED) {
            munmap(test, 4096);
            drm_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
            break;
        }
    }
    closedir(dir);
    return drm_fd >= 0;
}

bool SharedBacking::Promote(u64 index, u8* canonical, int memfd) {
    const u64 base = index * chunk_size;
    if (e3v_mode == Core::UmaE3vMode::Off || base >= backing_size) {
        return false;
    }
    const u64 size = std::min(chunk_size, backing_size - base);
    if (base + size > e3v_phys_limit) {
        // Flexible memory follows direct memory in the backing; the PS4 GPU does not use it.
        return false;
    }
    const bool local = e3v_mode == Core::UmaE3vMode::Local;
    const auto fail = [&](std::string_view operation, std::string_view reason) {
        ++e3v_refusals;
        LOG_WARNING(Render_Vulkan, "UMA E3V: chunk {} ({:#x}) stays on the memfd: {}: {}", index,
                    base, operation, reason);
        return false;
    };
    if (size > e3v_budget - std::min(e3v_budget, e3v_bytes)) {
        if (e3v_refusals == 0) {
            LOG_WARNING(Render_Vulkan, "UMA E3V: budget of {} bytes exhausted", e3v_budget);
        }
        ++e3v_refusals;
        return false;
    }
    const auto device = instance.GetDevice();
    const vk::ExternalMemoryBufferCreateInfo external_ci = {.handleTypes = DmaBufHandleType};
    const vk::BufferCreateInfo buffer_ci = {
        .pNext = local ? nullptr : &external_ci,
        .size = size,
        .usage = AllFlags,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    auto [create_result, buffer] = device.createBufferUnique(buffer_ci);
    if (create_result != vk::Result::eSuccess) {
        return fail("vkCreateBuffer", vk::to_string(create_result));
    }
    const vk::ExportMemoryAllocateInfo export_info = {.handleTypes = DmaBufHandleType};
    const vk::MemoryAllocateFlagsInfo flags_info = {
        .pNext = local ? nullptr : &export_info,
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    auto [alloc_result, memory] = device.allocateMemoryUnique(vk::MemoryAllocateInfo{
        .pNext = &flags_info,
        .allocationSize = size,
        .memoryTypeIndex = e3v_memory_type,
    });
    if (alloc_result != vk::Result::eSuccess) {
        return fail("vkAllocateMemory", vk::to_string(alloc_result));
    }
    if (const auto r = device.bindBufferMemory(*buffer, *memory, 0); r != vk::Result::eSuccess) {
        return fail("vkBindBufferMemory", vk::to_string(r));
    }
    const auto address = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = *buffer});
    auto chunk = std::make_unique<GpuChunk>();
    chunk->size = size;
    if (local) {
        // A placed map at scratch addresses reveals RADV's DRM file and the BO's offset. The
        // unmap keeps the range reserved, so no other mapping can appear there before munmap.
        void* scratch =
            mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (scratch == MAP_FAILED) {
            return fail("scratch reservation", strerror(errno));
        }
        const vk::MemoryMapPlacedInfoEXT placed = {.pPlacedAddress = scratch};
        auto [map_result, data] = device.mapMemory2KHR(vk::MemoryMapInfo{
            .pNext = &placed,
            .flags = vk::MemoryMapFlagBits::ePlacedEXT,
            .memory = *memory,
            .offset = 0,
            .size = VK_WHOLE_SIZE,
        });
        const bool found = map_result == vk::Result::eSuccess && data == scratch &&
                           FindDrmMapping(scratch, &chunk->drm_offset);
        if (map_result == vk::Result::eSuccess) {
            (void)device.unmapMemory2KHR(vk::MemoryUnmapInfo{
                .flags = vk::MemoryUnmapFlagBits::eReserveEXT,
                .memory = *memory,
            });
        }
        munmap(scratch, size);
        if (!found) {
            return fail("placed map", map_result == vk::Result::eSuccess
                                          ? "DRM file or offset not found"
                                          : vk::to_string(map_result));
        }
    } else {
        auto [fd_result, fd] = device.getMemoryFdKHR(vk::MemoryGetFdInfoKHR{
            .memory = *memory,
            .handleType = DmaBufHandleType,
        });
        if (fd_result != vk::Result::eSuccess) {
            return fail("vkGetMemoryFdKHR", vk::to_string(fd_result));
        }
        chunk->dmabuf_fd = fd;
    }
    chunk->memory = std::move(memory);
    chunk->buffer = std::make_unique<Buffer>(instance, base, size, std::move(buffer), address,
                                             fmt::format("UMA E3V chunk {:#x}", base));
    const auto drop = [&](std::string_view operation, std::string_view reason) {
        if (chunk->dmabuf_fd >= 0) {
            close(chunk->dmabuf_fd);
        }
        return fail(operation, reason);
    };
    // Copy what the memfd holds into a scratch view of the new memory first, so that any failure
    // leaves the canonical view and the memfd untouched.
    auto* scratch = static_cast<u8*>(
        mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0));
    if (scratch == MAP_FAILED) {
        return drop("scratch view", strerror(errno));
    }
    if (!MapChunkPiece(*chunk, 0, size, scratch, PROT_READ | PROT_WRITE)) {
        munmap(scratch, size);
        return drop("scratch view", strerror(errno));
    }
    u64 copied = 0;
    const char* copy_error = nullptr;
    const auto seek = [&](u64 pos, int whence, u64* out) {
        const off_t r = lseek(memfd, static_cast<off_t>(base + pos), whence);
        if (r < 0) {
            if (errno != ENXIO) {
                copy_error = "lseek";
                return false;
            }
            *out = size; // ENXIO: no data after pos (SEEK_DATA)
            return true;
        }
        *out = std::min<u64>(size, static_cast<u64>(r) - base);
        return true;
    };
    for (u64 pos = 0; pos < size && !copy_error;) {
        u64 data_pos{}, hole_pos{};
        if (!seek(pos, SEEK_DATA, &data_pos)) {
            break;
        }
        if (data_pos > pos) {
            std::memset(scratch + pos, 0, data_pos - pos);
        }
        if (data_pos >= size || !seek(data_pos, SEEK_HOLE, &hole_pos)) {
            break;
        }
        for (u64 at = data_pos; at < hole_pos;) {
            const ssize_t n =
                pread(memfd, scratch + at, hole_pos - at, static_cast<off_t>(base + at));
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0) {
                copy_error = "pread";
                break;
            }
            at += static_cast<u64>(n);
        }
        copied += hole_pos - data_pos;
        pos = hole_pos;
    }
    if (copy_error) {
        const int error = errno;
        munmap(scratch, size);
        return drop(copy_error, strerror(error));
    }
    // Move the canonical view onto the new memory: mremap of the scratch view replaces the
    // memfd view atomically for other threads.
    if (mremap(scratch, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, canonical) != canonical) {
        const int error = errno;
        munmap(scratch, size);
        return drop("canonical view", strerror(error));
    }
    if (fallocate(memfd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(base),
                  static_cast<off_t>(size)) != 0) {
        LOG_WARNING(Render_Vulkan, "UMA E3V: punching chunk {} out of the memfd: {}", index,
                    strerror(errno));
    }
    gpu_chunk_storage.push_back(std::move(chunk));
    GpuChunk* gpu = gpu_chunk_storage.back().get();
    // Publish last: Lookup and MapPiece see the chunk only once its contents are in place.
    gpu_chunks[index].store(gpu, std::memory_order_release);
    e3v_bytes += size;
    ++e3v_promotions;
    LOG_INFO(Render_Vulkan,
             "UMA E3V: promoted chunk {} physical={:#x} size={} copied={} mode={} "
             "drm_offset={:#x} live_bytes={}",
             index, base, size, copied, local ? "local" : "export", gpu->drm_offset, e3v_bytes);
    return true;
}

bool SharedBacking::MapPiece(u64 index, u64 offset, u64 size, void* address, int prot) {
    const GpuChunk* chunk =
        gpu_chunks ? gpu_chunks[index].load(std::memory_order_acquire) : nullptr;
    return chunk && MapChunkPiece(*chunk, offset, size, address, prot);
}

bool SharedBacking::MapChunkPiece(const GpuChunk& chunk, u64 offset, u64 size, void* address,
                                  int prot) {
    if (offset + size > chunk.size) {
        return false;
    }
    if (chunk.dmabuf_fd >= 0) {
        return mmap(address, size, prot, MAP_SHARED | MAP_FIXED, chunk.dmabuf_fd,
                    static_cast<off_t>(offset)) == address;
    }
    // drm_gem_mmap maps a BO only from its start: map it whole, keep the piece, drop the rest.
    auto* whole = static_cast<u8*>(
        mmap(nullptr, chunk.size, prot, MAP_SHARED, drm_fd, static_cast<off_t>(chunk.drm_offset)));
    if (whole == MAP_FAILED) {
        return false;
    }
    void* moved = mremap(whole + offset, size, size, MREMAP_MAYMOVE | MREMAP_FIXED, address);
    if (offset != 0) {
        munmap(whole, offset);
    }
    if (offset + size < chunk.size) {
        munmap(whole + offset + size, chunk.size - offset - size);
    }
    if (moved != address) {
        munmap(whole + offset, size);
        return false;
    }
    return true;
}

void SharedBacking::ReleaseE3v() {
    if (!e3v_address_space) {
        return;
    }
    // Detach first: later guest maps of promoted chunks cannot be served after this.
    e3v_address_space->SetGpuBackingProvider(nullptr);
    e3v_address_space = nullptr;
    LOG_INFO(Render_Vulkan,
             "UMA E3V summary: mode={}, promotions={}, refusals={}, live_bytes={}, lookups={}",
             e3v_mode == Core::UmaE3vMode::Local ? "local" : "export", e3v_promotions, e3v_refusals,
             e3v_bytes, e3v_lookups.load());
    // CPU views keep their BOs alive (an mmap holds a reference), so guest memory stays
    // readable; only the Vulkan objects go away.
    const u64 count = Common::DivCeil(backing_size, chunk_size);
    for (u64 i = 0; i < count; ++i) {
        gpu_chunks[i].store(nullptr, std::memory_order_relaxed);
    }
    for (auto& chunk : gpu_chunk_storage) {
        chunk->buffer.reset();
        chunk->memory.reset();
        if (chunk->dmabuf_fd >= 0) {
            close(chunk->dmabuf_fd);
        }
    }
    gpu_chunk_storage.clear();
    gpu_chunks.reset();
    if (drm_fd >= 0) {
        close(std::exchange(drm_fd, -1));
    }
}
#endif

SharedBacking::Chunk* SharedBacking::GetChunk(u64 index) {
    auto& chunk = chunks[index];
    if (chunk.buffer) {
        return &chunk;
    }
    if (chunk.failed) {
        return nullptr;
    }
    ++import_attempts;
    if (!ImportChunk(index, chunk)) {
        chunk.failed = true;
        if (live_chunks == 0) {
            enabled.store(false, std::memory_order_relaxed);
            LOG_WARNING(Render_Vulkan, "UMA shared backing: first {} import failed; backend=mirror",
                        BackendName());
        }
        return nullptr;
    }
    return &chunk;
}

bool SharedBacking::ImportChunk(u64 index, Chunk& chunk) {
    const u64 base = index * chunk_size;
    const u64 size = std::min(chunk_size, backing_size - base);
    const auto fail = [&](std::string_view operation, std::string_view reason) {
        LOG_WARNING(Render_Vulkan, "UMA shared backing: backend={} physical={:#x} size={} {}: {}",
                    BackendName(), base, size, operation, reason);
        return false;
    };
    const bool dma_buf = backend == Backend::DmaBuf;
    if (dma_buf && size > budget_bytes - imported_bytes) {
        return fail("budget", "DMA-BUF pin budget exhausted");
    }
    const auto handle_type = dma_buf ? DmaBufHandleType : HostHandleType;
    const auto device = instance.GetDevice();
    const vk::ExternalMemoryBufferCreateInfo external_ci = {
        .handleTypes = handle_type,
    };
    const vk::BufferCreateInfo buffer_ci = {
        .pNext = &external_ci,
        .size = size,
        .usage = AllFlags,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    // Keep the buffer alive until it is transferred to Chunk. On failure it must be destroyed
    // before the bound allocation.
    vk::UniqueDeviceMemory memory;
    auto [create_result, buffer] = device.createBufferUnique(buffer_ci);
    if (create_result != vk::Result::eSuccess) {
        return fail("vkCreateBuffer", vk::to_string(create_result));
    }
    const auto requirements =
        device
            .getBufferMemoryRequirements2<vk::MemoryRequirements2, vk::MemoryDedicatedRequirements>(
                vk::BufferMemoryRequirementsInfo2{.buffer = *buffer});
    const auto reqs = requirements.get<vk::MemoryRequirements2>().memoryRequirements;
    const bool dedicated_required =
        requirements.get<vk::MemoryDedicatedRequirements>().requiresDedicatedAllocation;
    if (!dma_buf && dedicated_required) {
        return fail("buffer requirements", "host-pointer imports cannot be dedicated");
    }
    const bool dedicated_only = dma_buf && dma_buf_dedicated_only;
    if (reqs.size > size || ((dedicated_required || dedicated_only) && reqs.size != size)) {
        return fail("buffer requirements", fmt::format("required {} bytes", reqs.size));
    }

    int fd{-1};
#ifdef __linux__
    SCOPE_EXIT {
        if (fd >= 0) {
            close(fd);
        }
    };
#endif
    u32 external_type_bits{};
    if (dma_buf) {
#ifdef __linux__
        const udmabuf_create create = {
            .memfd = static_cast<u32>(backing_fd),
            .flags = UDMABUF_FLAGS_CLOEXEC,
            .offset = base,
            .size = size,
        };
        fd = ioctl(udmabuf_fd, UDMABUF_CREATE, &create);
        if (fd < 0) {
            return fail("UDMABUF_CREATE", strerror(errno));
        }
        const auto [result, props] = device.getMemoryFdPropertiesKHR(handle_type, fd);
        if (result != vk::Result::eSuccess) {
            return fail("vkGetMemoryFdPropertiesKHR", vk::to_string(result));
        }
        external_type_bits = props.memoryTypeBits;
#endif
    } else {
        const auto [result, props] =
            device.getMemoryHostPointerPropertiesEXT(handle_type, backing_base + base);
        if (result != vk::Result::eSuccess) {
            return fail("vkGetMemoryHostPointerPropertiesEXT", vk::to_string(result));
        }
        external_type_bits = props.memoryTypeBits;
    }
    // The CPU uses the canonical memfd or host mapping. Require coherent memory and leave
    // visibility and completion ordering to the existing E3 submit barriers and timeline.
    constexpr auto RequiredFlags =
        vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;
    const auto& memory_types = instance.GetMemoryProperties().memoryTypes;
    u32 type_bits = external_type_bits & reqs.memoryTypeBits;
    for (u32 bits = type_bits; bits != 0; bits &= bits - 1) {
        const u32 type = std::countr_zero(bits);
        if ((memory_types[type].propertyFlags & RequiredFlags) != RequiredFlags) {
            type_bits &= ~(1U << type);
        }
    }
    if (type_bits == 0) {
        return fail("memory type",
                    fmt::format("no coherent intersection (external={:#x}, buffer={:#x})",
                                external_type_bits, reqs.memoryTypeBits));
    }
    const u32 memory_type = std::countr_zero(type_bits);

    const vk::MemoryDedicatedAllocateInfo dedicated = {
        .buffer = *buffer,
    };
    const vk::ImportMemoryFdInfoKHR fd_info = {
        .pNext = dedicated_required || dedicated_only ? &dedicated : nullptr,
        .handleType = DmaBufHandleType,
        .fd = fd,
    };
    const vk::ImportMemoryHostPointerInfoEXT host_info = {
        .handleType = HostHandleType,
        .pHostPointer = backing_base + base,
    };
    const vk::MemoryAllocateFlagsInfo flags_info = {
        .pNext =
            dma_buf ? static_cast<const void*>(&fd_info) : static_cast<const void*>(&host_info),
        .flags = vk::MemoryAllocateFlagBits::eDeviceAddress,
    };
    const vk::MemoryAllocateInfo alloc_info = {
        .pNext = &flags_info,
        .allocationSize = size,
        .memoryTypeIndex = memory_type,
    };
    auto [alloc_result, allocation] = device.allocateMemoryUnique(alloc_info);
    if (alloc_result != vk::Result::eSuccess) {
        return fail("vkAllocateMemory", vk::to_string(alloc_result));
    }
    fd = -1; // Successful Vulkan import consumed the DMA-BUF descriptor.
    memory = std::move(allocation);

    // Every buffer covers its entire chunk, so binding at offset zero meets any alignment.
    const auto bind_result = device.bindBufferMemory(*buffer, *memory, 0);
    if (bind_result != vk::Result::eSuccess) {
        return fail("vkBindBufferMemory", vk::to_string(bind_result));
    }
    const auto address = device.getBufferAddress(vk::BufferDeviceAddressInfo{.buffer = *buffer});
    if (address == 0) {
        return fail("vkGetBufferDeviceAddress", "zero device address");
    }

    chunk.buffer = std::make_unique<Buffer>(instance, base, size, std::move(buffer), address,
                                            fmt::format("Shared backing {:#x}", base));
    chunk.memory = std::move(memory);
    ++live_chunks;
    imported_bytes += size;
    LOG_INFO(Render_Vulkan,
             "UMA shared backing: imported backend={} physical={:#x} size={} memory_type={} "
             "external_types={:#x} buffer_types={:#x} live_chunks={} live_bytes={}",
             BackendName(), base, size, memory_type, external_type_bits, reqs.memoryTypeBits,
             live_chunks, imported_bytes);
    return true;
}

} // namespace VideoCore
