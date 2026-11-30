// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <boost/icl/separate_interval_set.hpp>
#include "common/arch.h"
#include "common/enum.h"
#include "common/multi_level_page_table.h"
#include "common/types.h"

namespace Core {

bool IsUmaSharedBackingRequested();

/// UMA E3V: SHADPS4_UMA_SHARED_BACKING=1 plus SHADPS4_UMA_E3V=local|export (Linux RADV only).
/// Chunks of guest physical memory become driver-owned GPU memory when first mapped.
enum class UmaE3vMode { Off, Local, Export };
UmaE3vMode UmaE3vRequested();

#ifdef __linux__
/**
 * UMA E3V: owner of driver-allocated chunks of the guest physical backing.
 *
 * A chunk that no guest mapping has used yet can be promoted: the provider allocates GPU memory
 * for it, maps that memory over the canonical view (BackingBase() + chunk offset) and copies the
 * memfd contents in. From then on every CPU view of the chunk is a view of the GPU memory, and
 * the memfd range is no longer used. Chunks are never demoted. Called with the AddressSpace
 * mapping lock held.
 */
class GpuBackingProvider {
public:
    virtual ~GpuBackingProvider() = default;
    [[nodiscard]] virtual u64 ChunkSize() const noexcept = 0;
    /// Returns false to keep the chunk on the memfd.
    virtual bool Promote(u64 index, u8* canonical, int memfd) = 0;
    /// Maps [offset, offset + size) of promoted chunk `index` at `address` with PROT_* `prot`.
    virtual bool MapPiece(u64 index, u64 offset, u64 size, void* address, int prot) = 0;
};
#endif

enum class MemoryPermission : u32 {
    None = 0,
    Read = 1 << 0,
    Write = 1 << 1,
    ReadWrite = Read | Write,
    Execute = 1 << 2,
    ReadWriteExecute = Read | Write | Execute,
};
DECLARE_ENUM_FLAG_OPERATORS(MemoryPermission)

/**
 * Represents the user virtual address space backed by a dmem memory block
 */
class AddressSpace {
public:
    explicit AddressSpace();
    ~AddressSpace();

    struct Traits {
        using Entry = u8*;
        static constexpr size_t ADDRESS_SPACE_BITS = 40;
        static constexpr size_t L1_BITS = 16;
        static constexpr size_t PAGE_BITS = 14;
        static constexpr bool NULL_CHECK = true;
    };
    using BackingPageTable = Common::MultiLevelPageTable<Traits>;

    [[nodiscard]] u8* BackingBase() const noexcept {
        return backing_base;
    }
    [[nodiscard]] const BackingPageTable& BackingPages() const noexcept {
        return backing_pages;
    }
    [[nodiscard]] u64 GetBackingSize() const noexcept {
        return backing_size;
    }

#ifdef __linux__
    // Borrowed descriptor for the canonical memfd. AddressSpace owns its lifetime.
    [[nodiscard]] int GetBackingFd() const noexcept;

    /// UMA E3V: attach (or detach with nullptr) the owner of driver-allocated chunks. Chunks
    /// that guest mappings used before attachment stay on the memfd.
    void SetGpuBackingProvider(GpuBackingProvider* provider);
#endif

    [[nodiscard]] VAddr SystemManagedVirtualBase() noexcept {
        return reinterpret_cast<VAddr>(system_managed_base);
    }
    [[nodiscard]] const u8* SystemManagedVirtualBase() const noexcept {
        return system_managed_base;
    }
    [[nodiscard]] u64 SystemManagedVirtualSize() const noexcept {
        return system_managed_size;
    }

    [[nodiscard]] VAddr SystemReservedVirtualBase() noexcept {
        return reinterpret_cast<VAddr>(system_reserved_base);
    }
    [[nodiscard]] const u8* SystemReservedVirtualBase() const noexcept {
        return system_reserved_base;
    }
    [[nodiscard]] u64 SystemReservedVirtualSize() const noexcept {
        return system_reserved_size;
    }

    [[nodiscard]] VAddr UserVirtualBase() noexcept {
        return reinterpret_cast<VAddr>(user_base);
    }
    [[nodiscard]] const u8* UserVirtualBase() const noexcept {
        return user_base;
    }
    [[nodiscard]] u64 UserVirtualSize() const noexcept {
        return user_size;
    }

    /**
     * @brief Maps memory to the specified virtual address.
     * @param virtual_addr The base address to place the mapping.
     *        If zero is provided an address in system managed area is picked.
     * @param size The size of the area to map.
     * @param phys_addr The offset of the backing file handle to map.
     *                  The same backing region may be aliased into different virtual regions.
     *                  If zero is provided the mapping is considered as private.
     * @return A pointer to the mapped memory.
     */
    void* Map(VAddr virtual_addr, u64 size, PAddr phys_addr = -1, bool exec = false);

    /// Memory maps a specified file descriptor.
    void* MapFile(VAddr virtual_addr, u64 size, u64 offset, u32 prot, uintptr_t fd);

    /// Unmaps specified virtual memory area.
    /// Due to coalescing unmapped areas (implemented to save on VMAs), the real replaced area
    /// might be different to what has been passed to Unmap. Therefore, a new address is returned
    /// and size is updated to properly represent the mmapped area.
    VAddr Unmap(VAddr virtual_addr, u64* size);

    /// Protects requested region.
    void Protect(VAddr virtual_addr, u64 size, MemoryPermission perms);

    // Returns an interval set containing all usable regions.
    boost::icl::interval_set<VAddr> GetUsableRegions();

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
    u8* backing_base{};
    u64 backing_size{};
    u8* system_managed_base{};
    u64 system_managed_size{};
    u8* system_reserved_base{};
    u64 system_reserved_size{};
    u8* user_base{};
    u64 user_size{};
    BackingPageTable backing_pages;
};

} // namespace Core
