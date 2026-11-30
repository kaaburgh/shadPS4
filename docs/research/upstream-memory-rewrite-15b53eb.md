<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

# Upstream memory manager rewrite (`15b53eb8`, #5781, 2026-11-28) and what it means for UMA

A reading of the rewrite at `8317cf44` (upstream `main`, 2026-11-29), written to port the UMA
research branches onto it. It describes structure and behaviour, not every function.

## In one paragraph

Before, `src/core/memory.cpp` had one class, `MemoryManager`, that kept a `std::map` of
"VMAs" (virtual ranges with a type: Direct, Flexible, Pooled, Stack, Code, File…), each VMA holding
the list of physical pieces it maps (`phys_areas`), plus two more maps for physical memory
(`dmem_map` for direct memory and `fmem_map` for flexible memory). Every operation (map, unmap,
protect, pools) was written against those maps with one `std::shared_mutex`. The rewrite replaces
this with a model copied from the FreeBSD/PS4 kernel: a **VM map of entries that point to VM
objects**, a separate **direct-memory allocator with a reverse map**, a **block pool** for
`sceKernelMemoryPool*`, a **flexible-memory page allocator** and a **budget**. `memory.cpp/.h` are
gone; the code lives in `src/core/memory/`.

## The pieces

| File | What it is | Replaces |
| --- | --- | --- |
| `kernel.h/.cpp` — `MemoryManager` | Thin facade the HLE kernel calls (`MapMemory`, `MapDirectMemory`, `UnmapMemory`, `Protect`, `PoolMap`…). Owns everything below. Still `Core::Memory` singleton. | the old `MemoryManager` |
| `vm_map.h/.cpp` — `VmMap`, `VmMapEntry` | The virtual address space of the guest: a splay tree of entries `[start, end)` with `prot`, `max_prot`, flags (stack, wired, GPU mapping, no-coalesce…), and a pointer to a `VmObject` plus an offset into it. Map/delete/protect/wire/inherit/name work on entries, clipping and coalescing them like the BSD `vm_map`. Locked by `VmMapLock` (an `SxLock`: shared/exclusive with upgrade/downgrade). | `vma_map` + its functions |
| `vm_object.h` — `VmObject` | What an entry maps: `Device` (direct memory; offset = physical address), `Default` (anonymous: a list of physical ranges from the flexible pool), `Blockpool`, `Vnode` (a file), `Self` (code), … Several entries can share one object. | `VMAType` + `phys_areas` |
| `dmem_map.h/.cpp` — `DmemManager` | Physical direct memory: allocation (`sceKernelAllocateDirectMemory`), free, query, memory types, and a **reverse map** physical → virtual (`RmapInsert/RmapDelete`), used for aliasing checks (`sceKernelEnableDmemAliasing`, `/dev/dmem1`). | `dmem_map` |
| `flexible_pool.h` — `FlexibleMemoryPool` | Page allocator (bitmap) for flexible memory, at physical `[ORBIS_KERNEL_TOTAL_MEM, 8 GiB)` of the backing. | `fmem_map` |
| `blockpool.h/.cpp` — `Blockpool` | `sceKernelMemoryPool*`: 64 KiB blocks committed/decommitted inside a reserved pool range, with their own protections and names. | `PoolExpand/PoolCommit/…` |
| `budget.h` — `BudgetState` | Per-process-type wired/mlock budget: how much flexible memory a title may use. | `total_flexible_size` checks |
| `address_space.h/.cpp` | Unchanged role: reserves the host VA ranges, creates the backing memfd, maps views. Moved to `src/core/memory/`; `Map` takes explicit mmap flags; Windows file views fixed. | `src/core/address_space.*` |
| `splay_tree.h`, `rmap_splay_tree.h`, `common/sx_lock.*` | Data structures and the lock. | — |
| `file_sys/devices/dmem_device.*`, `blockpool_device.*` | `/dev/dmem*` and block pool as devices that can be opened and mmapped. | — |

## What happens on a map now

`sceKernelMapDirectMemory` → `DmemManager::MapDirectMemory` → `VmMap::MapMemory` with the shared
direct-memory `VmObject` (type `Device`) and offset = physical address. `VmMap::MapMemory` finds or
checks the address, deletes what was there unless `NoOverwrite`, inserts an entry, and then makes
the host mapping:

- `Device` (direct memory): `AddressSpace::Map(addr, size, phys)`, one view of the backing memfd.
- `Default` (flexible): for each physical range of the object, `AddressSpace::Map` of that piece,
  then the range is zeroed.
- `Vnode`: the file's own mmap; `Self`: anonymous; `Blockpool`: nothing until blocks are committed.

Then it tells the GPU side: `rasterizer->RegisterMemory(addr, size)` (page tracking) for all but
block-pool memory, `rasterizer->MapMemory(addr, size)` (adds to `mapped_ranges`) for GPU-visible
entries, and `DmemManager::RmapInsert` for direct memory. Unmap (`VmMap::Delete`) first calls
`rasterizer->UnmapMemory` for GPU mappings with the map lock **downgraded to shared** (the CP may
need it), then removes the host views, frees flexible pages back to the pool and drops reverse-map
entries.

## Behaviour changes worth knowing

- **Backing access goes through the 16 KiB page table.** `TryWriteBacking` and `CopySparseMemory`
  walk `AddressSpace::BackingPages()` page by page. The cross-VMA bug that fork issue #14 / commit
  `83584ce7` fixed cannot happen any more.
- **Locking.** One `SxLock` (`vm_map.lock`) instead of `mutex` + `unmap_mutex`. Mutators take it
  exclusively and downgrade it around GPU unmaps; readers take it shared.
- **Flexible memory** is a page pool at a fixed physical range with a budget, instead of a map sized
  at start-up. Fork PR #43 / `upstream-pr/26` (raise the flexible pool with the configured size)
  has no counterpart any more.
- **New guest-visible behaviour:** freshly mapped anonymous memory is zeroed; dmem aliasing checks
  (`sceKernelEnableDmemAliasing`, `/dev/dmem1` export); hardware-accurate thread stack sizes;
  `sceKernelMapNamedSystemFlexibleMemory`; protections inside block pools; reads of mapped files
  through the backing.
- **What did not change:** the physical backing is still one memfd mapped at `BackingBase()` and
  every guest view is a `MAP_SHARED|MAP_FIXED` view of it at the physical offset; `BackingPages()`
  still maps guest 16 KiB pages to backing pointers. This is what UMA E3/E3V build on, so their
  mechanism survives the rewrite unchanged.

## How the UMA code was ported (branch `research/uma-stack-up8317`)

| Old hook (in `memory.cpp`) | New place |
| --- | --- |
| E0 census `CensusMap/CensusVma`, `Unmap`, `Protect`, `UnmapCall`, `BackingWrite` | `VmMap::MapMemory` (after the host mapping), `VmMap::Delete`, `VmMap::Protect`, `MemoryManager::UnmapMemory`, `MemoryManager::TryWriteBacking`. The `type` field keeps the old `VMAType` numbers (derived from the `VmObject` type) so `tools/uma_e0` reads captures unchanged. Pool commit/decommit events have no counterpart yet. |
| E1B `TryWriteCompletion` (CP publication of EOP/EOS labels) | `MemoryManager::TryWriteCompletion`: `try_lock_shared` on `vm_map.lock` (returns `Busy` instead of blocking, so the CP keeps pumping while a mutator waits for it), checks every byte is mapped and CPU-writable, then writes through the guest VA (direct) or the backing page table. |
| E3 `GetContiguousBacking` | `MemoryManager::GetContiguousBacking`, same algorithm on `BackingPages()`. |
| `TryWriteBacking` cross-VMA fix (`83584ce7`) | dropped: superseded by the page-table walk. |
| E3/E3V `AddressSpace` changes (sealed memfd, backing fd, E3V chunk tracking) | `src/core/memory/address_space.*`; the E3V split applies to `MAP_SHARED` backing views only. E3V's "do not promote flexible memory" limit uses `FlexibleMemoryPool::GetBaseOffset()`. |
