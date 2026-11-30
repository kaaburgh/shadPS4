// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "common/types.h"
#include "core/memory/address_space.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
}

namespace Core {
class MemoryManager;
}

namespace VideoCore {

struct Buffer;

/**
 * UMA E3: the guest physical backing imported into Vulkan, so that a buffer bound to it is the
 * guest memory itself instead of a device-local mirror.
 *
 * Fixed-size chunks of the canonical backing mapping (AddressSpace::BackingBase) are imported
 * on first use and exposed as plain buffers (E0b Plan B). Indexing by physical address
 * keeps an import valid across guest remaps, and two guest
 * aliases of the same physical page resolve to the same bytes.
 *
 * Opt-in with SHADPS4_UMA_SHARED_BACKING=1. Used from the CP thread only, except IsEnabled,
 * which any thread may call.
 *
 * UMA E3V (SHADPS4_UMA_E3V=local|export, Linux RADV): the inverse ownership. A chunk that no
 * guest mapping has used yet becomes ordinary Vulkan memory when the guest first maps it, and
 * the CPU views of the chunk are views of that memory (Core::GpuBackingProvider). "local"
 * allocations are not exportable, so RADV gives them VM_ALWAYS_VALID and keeps them out of the
 * per-submit BO list; extra CPU views use RADV's own DRM file, found through a placed map.
 * "export" allocations are exported as dma-buf and the CPU maps the dma-buf. Chunks that were
 * mapped before, or beyond the E3V budget, keep the E3 path. Promote and MapPiece run on guest
 * threads under the AddressSpace lock; Lookup reads published chunks with acquire loads.
 */
class SharedBacking
#ifdef __linux__
    : public Core::GpuBackingProvider
#endif
{
public:
    explicit SharedBacking(const Vulkan::Instance& instance, Core::MemoryManager& memory);
    ~SharedBacking();

    // Requires the CP to be stopped and all submitted GPU work to be retired.
    void Release();

    SharedBacking(const SharedBacking&) = delete;
    SharedBacking& operator=(const SharedBacking&) = delete;

    /// True when the opt-in is set and the device can import the backing. Turns false if the
    /// first import fails.
    [[nodiscard]] bool IsEnabled() const noexcept {
        return enabled.load(std::memory_order_relaxed);
    }

    /// Returns the buffer over physical range [phys_addr, phys_addr + size) and the offset of
    /// phys_addr in it, or nullopt when the range crosses a chunk or cannot be imported.
    std::optional<std::pair<Buffer*, u64>> Lookup(PAddr phys_addr, u64 size);

    // Inspect existing imports without triggering one.
    [[nodiscard]] bool OverlapsImported(PAddr phys_addr, u64 size) const;

    /// Moves the physical-arena binds made by Lookup into a bindSparse submission. CP thread.
    void TakePendingBinds(std::vector<vk::SparseBufferMemoryBindInfo>& infos,
                          std::vector<vk::SparseMemoryBind>& storage);

#ifdef __linux__
    // Core::GpuBackingProvider (UMA E3V).
    [[nodiscard]] u64 ChunkSize() const noexcept override {
        return chunk_size;
    }
    bool Promote(u64 index, u8* canonical, int memfd) override;
    bool MapPiece(u64 index, u64 offset, u64 size, void* address, int prot) override;
#endif

private:
    static constexpr u64 PhysicalArenaStride = 256ULL << 20;
    static constexpr u64 PhysicalArenaSpan = 2 * PhysicalArenaStride;
    struct PhysicalArena {
        std::unique_ptr<Buffer> buffer;
        std::vector<bool> bound;
    };
    struct PendingBind {
        vk::Buffer buffer;
        vk::SparseMemoryBind bind;
    };
    std::optional<std::pair<Buffer*, vk::DeviceMemory>> ChunkMemory(u64 index);
    std::optional<std::pair<Buffer*, u64>> LookupCrossing(PAddr phys_addr, u64 size);
    std::vector<PhysicalArena> physical_arenas;
    std::vector<PendingBind> pending_physical_binds;
    bool physical_arenas_enabled{true};
    u64 crossing_lookups{};

#ifdef __linux__
    struct GpuChunk {
        vk::UniqueDeviceMemory memory;
        std::unique_ptr<Buffer> buffer;
        int dmabuf_fd{-1}; // export: the dma-buf the CPU maps
        u64 drm_offset{};  // local: mmap offset of the BO in RADV's DRM file
        u64 size{};
    };
    bool InitE3v(Core::AddressSpace& address_space, u64 direct_size);
    bool MapChunkPiece(const GpuChunk& chunk, u64 offset, u64 size, void* address, int prot);
    bool FindDrmMapping(void* address, u64* offset);
    void ReleaseE3v();
    Core::UmaE3vMode e3v_mode{Core::UmaE3vMode::Off};
    Core::AddressSpace* e3v_address_space{};
    std::unique_ptr<std::atomic<GpuChunk*>[]> gpu_chunks;
    std::vector<std::unique_ptr<GpuChunk>> gpu_chunk_storage;
    int drm_fd{-1}; // local: our duplicate of RADV's DRM file descriptor
    u32 e3v_memory_type{};
    u64 e3v_budget{};
    u64 e3v_phys_limit{};
    u64 e3v_bytes{};
    u64 e3v_promotions{};
    u64 e3v_refusals{};
    std::atomic<u64> e3v_lookups{};
#endif
    struct Chunk {
        vk::UniqueDeviceMemory memory;
        std::unique_ptr<Buffer> buffer;
        bool failed{};
    };

    Chunk* GetChunk(u64 index);
    bool ImportChunk(u64 index, Chunk& chunk);

    enum class Backend { Mirror, HostPointer, DmaBuf };
    const char* BackendName() const;
#ifdef __linux__
    bool InitDmaBuf(int fd, u64 size);
    int backing_fd{-1};
    int udmabuf_fd{-1};
#endif

    const Vulkan::Instance& instance;
    Backend backend{Backend::Mirror};
    u8* backing_base{};
    u64 chunk_size{};
    u64 budget_bytes{};
    u64 imported_bytes{};
    u64 import_attempts{};
    u64 live_chunks{};
    u64 backing_size{};
    std::atomic<bool> enabled{};
    bool requested{};
    bool dma_buf_dedicated_only{};
    std::vector<Chunk> chunks;
};

} // namespace VideoCore
