<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

# E3V: driver-owned guest memory as an alternative to the E3 udmabuf backing (AMD APU, Linux)

Branch `research/uma-e3v-driver-backing`, fork kaaburgh/shadPS4. This note compares ways to give
the CPU and the GPU the same guest physical memory without copies on an AMD APU under Linux. The
control is the existing E3 backing (memfd → udmabuf → dma-buf → Vulkan import). The candidates
come mainly from KytyPS5-Native, which backs guest memory with AMDGPU GEM buffers.

**Name.** The research order in the original review
(`documents/Research/uma-shared-buffer-backend-review.md`, branch
`claude/shadps4-uma-shared-buffer-review-5a1q8y`, line 625) already defines E4 ("turn off
upload/download for shared blocks; hazard tracker as a diagnostic"). To avoid a clash, this stage
is called **E3V**: a second backend of the E3 `SharedBacking`, with the ownership reversed (Vulkan
owns the memory and the CPU maps it).

**Scope.** Every measurement comes from one machine: Lenovo ThinkCentre M75n, Ryzen 3 PRO 3300U,
Radeon Vega 6 (gfx902, RADV RAVEN), 5.73 GiB RAM visible to Linux, BIOS carve-out of 2 GiB VRAM,
GTT 2.86 GiB, Debian 13, Linux 6.12.117, Mesa 25.0.7-2+deb13u1, libdrm 2.4.124, Vulkan
loader 1.4.309, device API 1.4.305. Nothing was run on RDNA, on a Steam Deck, on NVIDIA or on any
other kernel or Mesa. Section 9 separates what the hardware showed from what was only read in
source code.

## 0. Sources and revisions

| Repository | Revision | Use |
| --- | --- | --- |
| kaaburgh/shadPS4 `research/uma-e3-radv-dmabuf` | `c364436e` (2026-11-15) | E3 RADV DMA-BUF tip (PR #54) |
| kaaburgh/shadPS4 `claude/project-thread-e00v7o-gpuvm-hw` | `c0728fd6` (2026-11-17) | base of this branch: `c364436e` plus GPUVM tools and notes, no `src/` change |
| kaaburgh/shadPS4 `claude/project-thread-e00v7o-write-data-order` | `91140c24` | E1C WRITE_DATA fix (PR #59), not included |
| shadps4-emu/shadPS4 `main` | `8317cf44` (2026-11-29) | upstream, for conflicts only |
| superkeka/KytyPS5-Native | `b4520f43` (2026-11-28) | GEM backing under study |
| DenizSAHIN570/AnyPS5-RDNA | `49c27caf` (2026-10-09) | second source of ideas |
| kaaburgh/shadps4-open-test | `eb1f2fef` (2026-10-28) | guest tests |
| Mesa | `mesa-25.0.7` (`742a20f4`) | RADV source, matches the installed driver |
| Linux | `v6.12` (`adc21867`) | amdgpu, TTM, drm_gem, dma-buf source |

## 1. State of E0–E3 (recovered)

Lineage, every branch linear on top of the previous one: `main` → E0 census → E1 design → E1B
scalar completion → E3 shared backing (`66da8f1c`, Gate A) → E3 RADV DMA-BUF (`c364436e`, Gate B,
PR #54) → GPUVM probe (`3243b37c`, PR #56) → GPUVM model (PR #57), GPUVM hardware (PR #58),
E1C WRITE_DATA (PR #59). Issues #4 and #14 are closed; #5, #7–#13 and #15 are open.

What E3 is, as of `c364436e` (from `docs/research/uma-e3-shared-backing.md` and the code):

- **Canonical backing.** One memfd (`BackingDmem`) mapped `MAP_SHARED` at `BackingBase()`; every
  guest VA of direct (and flexible) memory is a `MAP_FIXED` view of it at the physical offset. The
  16 KiB `backing_pages` table maps guest pages to backing pointers.
- **Import.** `SharedBacking` imports the memfd in 16 MiB chunks on first use: `UDMABUF_CREATE`
  (memfd sealed with `F_SEAL_SHRINK`) → `vkAllocateMemory` dma-buf import, memory type 5
  (host-visible, coherent, cached). A 64 MiB default pin budget; past it, chunks use the mirror.
  Chunks are indexed by physical address, so aliases of the same physical page share bytes.
- **BDA page table.** Shared blocks (the sparse alignment, at least 16 KiB) get BDA entries that
  point into the chunk buffer; unmap posts a CP command that zeroes them; table rewrites are
  ordered against readers (`d6619284`).
- **Guest-visible completion.** E1B publishes EOP/EOS/RELEASE_MEM labels only after the host GPU
  finished. Without it the guest would read results before they exist (negative control in the
  E3 notes: 10/11 tests fail).
- **Visibility.** Every submit ends with an ALL_COMMANDS → HOST memory barrier.
- **Fallback.** Requests that cross a chunk, are not physically contiguous, exceed the budget or
  touch a block that once had arena memory use the mirror. A failed first import turns sharing off.

Open, and *specific to E3 rather than to UMA*:

| Problem | Issue | Cause | Fundamental to UMA? |
| --- | --- | --- | --- |
| CP packets (`WRITE_DATA`, `COND_EXEC`, …) access guest memory at parse time, out of GPU order | #11 | CP parser runs on the CPU ahead of the GPU | no: E1C (PR #59 fixes WRITE_DATA) |
| Demotion runs `Finish` inside `ObtainBuffer` (re-entry, lost draw state) | #7 | per-request sharing decision | no: decide per physical chunk, never demote |
| Physical aliases can be mirrored and shared at the same time | #5, #8 | sharing state per VA block | no |
| Non-contiguous and chunk-crossing ranges fall back to the mirror | #12 | one plain buffer per chunk | no: sparse binding (PR #58) |
| Pin budget 64 MiB | — | udmabuf pins memfd pages and is charged to GTT | partly: any GPU-visible memory is non-swappable here |
| Images stay in the TextureCache mirror | — | tiling | yes for tiled images (GCN tiling ≠ host tiling) |

## 2. KytyPS5-Native (`b4520f43`)

Read in `src/graphics/native_gpu/gemBacking.h` (all), `gpuMappingIndex.h`, `nativeKfd.h`,
`nativeDefaults.cpp`, `nativeSubmit.h`, `memory.cpp`, `tools/bc250-native-probe/*` and
`tools/bc250-amdgpu/*`. Line numbers refer to that revision.

**Architecture.** Kyty does not use Vulkan for guest work on the native path: it writes PM4 into
amdgpu IBs (CS ioctl) and KFD user queues (`nativeSubmit.h`, `nativeKfd.h`). Guest direct memory
starts as a memfd, split into 16 MiB blocks (`gemBacking.h:126-139`). A block is promoted to a
GTT GEM BO created on Kyty's own render-node file with `AMDGPU_GEM_CREATE_VM_ALWAYS_VALID`
(`:1849-1887`), at allocation time (`ResidencyAtAlloc`), at map time, or when the PM4 translator
references it (`PromoteGuestRange`). Promotion write-protects every CPU view of the block, copies
the memfd data (`pread` of data extents), moves every view onto the BO (`mremap`), rebinds the GPU
VA (GPU VA = guest VA, `GEM_VA` REPLACE) and punches the memfd (`:2438-2542`). Blocks are never
demoted. Non-resident blocks are bound to a shared dummy BO, because a GPU page fault hangs the
BC-250 ring.

Answers to the questions of the task:

1. **BO creation:** `DRM_IOCTL_AMDGPU_GEM_CREATE`, domain GTT, 2 MiB alignment,
   `VM_ALWAYS_VALID`, optional `CPU_GTT_USWC` (off by default, commit `76ed0fd0`).
2. **GTT, not VRAM:** the BC-250 has 512 MiB VRAM and games map 12–13.5 GiB; GTT is raised with
   `ttm.pages_limit=3670016` (14 GiB). VRAM only for scan-out carves (160 MiB).
3. **Mappings:** CPU: mmap of the DRM file at the BO's `GEM_MMAP` offset, whole BO, then `mremap`
   of the piece to the guest VA (`MapBoPiece`, `:1982-2002`); the comment states that the DRM file
   maps a BO only whole and from its start. GPU: `GEM_VA` map/replace at the guest VA.
4. **Aliases / partial remap:** views keyed by guest VA with a backing offset; partial remap trims
   views then `MAP_FIXED`/REPLACE. No dedicated alias test found.
5. **memfd → GEM:** described above; mremap is used on the GEM side only.
6. **Residency:** always-valid BOs are in no CS BO list; only non-always-valid ones are
   (`CreatedHandles`, `:1116-1148`). Commit `cc2127fd`: CS time on ASTRO BOT 19.4 → 0.5 ms per
   frame once blocks left the lists.
7. **VM_ALWAYS_VALID and dma-buf:** the kernel refuses the export; Kyty moves blocks under display
   buffers to exportable BOs (`ExportGuestRange`, after a GPU idle) or carves VRAM.
8. **Coherency:** cached GTT is snooped; MTYPE choices (NC/CC/UC, patched `bc250_mtype_rw`);
   ACQUIRE_MEM write-back/invalidate on KFD IBs; TLB flush by mapping a 4 KiB KFD BO; page-table
   updates fenced through a timeline syncobj.
9. **RAM pressure:** memfd pages swap, GTT blocks do not; promotion requires
   `MemAvailable + SwapFree ≥ bytes + 512 MiB` (`MapBudgetAllows`).
10. **Syscalls:** resident blocks are TTM mappings (`VM_PFNMAP | VM_IO`), so GUP fails; Kyty keeps
    an alias slot for its own guest reads and uses `process_vm_readv` only for crash reports.
11. **Rejected earlier designs (git log, probe READMEs):** userptr over the memfd (≈31 ms of
    page-table walk per submit for 13.5 GiB); **udmabuf imports of the memfd, because on the
    BC-250 the GPU did not snoop CPU caches on them** (`udmabuf_probe.c` header, stock 7.2.7
    kernel too); all memory in GTT (runs out of RAM); 256 → 64 → 16 MiB blocks; PRT on unmapped
    blocks (hung the board); a kernel-side BO list (reverted); KFD SVM (GPU writes fault where the
    CPU write-protects a page, `svm_probe`).

Classification:

| Idea | Category |
| --- | --- |
| Canonical memory owned by the GPU driver, CPU views mapped from it; never demote | universal |
| Chunked lazy promotion with a RAM-aware budget; copy-in + punch of the memfd | universal |
| VM_ALWAYS_VALID to remove per-submit residency cost | most AMD APUs (amdgpu, any GFX) |
| CPU views by mmap whole BO + mremap; dma-buf mmap at any offset for exportable BOs | amdgpu/TTM, any generation |
| Cached (snooped) GTT as default; USWC as an experiment | AMD APUs; the snoop cost depends on the generation (see section 6: none measurable on gfx902) |
| udmabuf is not snooped | **BC-250 (gfx1013) result; not reproduced on gfx902 (section 6, C1)** |
| MTYPE patches (`bc250_mtype_rw`), KFD VMID flush patch, `sched_policy`, PRT hazards, 512 MiB VRAM | BC-250 specific |
| GPU VA = guest VA, dummy BO for unmapped blocks, PM4 translator references → residency, KFD queues | native PM4 backend only; not applicable to Vulkan |

**Can the same backing be had with RADV and Vulkan?** Partly, and without kernel or Mesa changes
(section 5): a Vulkan allocation that is neither exported nor imported is a GTT BO with
`VM_ALWAYS_VALID` on RADV, and its CPU views can be made exactly as Kyty makes them, through RADV's
own DRM file. What Vulkan cannot give is GPU VA = guest VA; shadPS4 does not need it, because its
recompiler addresses guest memory through descriptors and the BDA page table.

Kyty's published performance numbers (ASTRO BOT, GT7, Demon's Souls on a BC-250 with patched
amdgpu) are not used as evidence here: different GPU generation, different driver path, PM4
instead of Vulkan, a 14 GiB GTT.

## 3. AnyPS5-RDNA (`49c27caf`)

Vulkan only. Guest RAM is a sealed memfd with `MAP_SHARED|MAP_FIXED` views; GPU access by
`VK_EXT_external_memory_host` import, else udmabuf dma-buf import (64 MiB chunks, budget
`APS5_HOST_IMPORT_MIB` = 6 GiB), else copies; BDA range tables for address-based shaders; write
tracking by userfaultfd write-protect + `PAGEMAP_SCAN`. No GEM, no placed maps, no APU-specific
path. It is the same family as E3; nothing in it changes the comparison below. Its GTT exhaustion
report (≈7.3 GiB of imports, AnyPS5 discussion #2021, cited in issue #15) is a reminder that an
import succeeding says nothing about the budget.

## 4. Source facts that shape the options (Mesa 25.0.7, Linux 6.12)

| Fact | Where |
| --- | --- |
| With `bufferDeviceAddress` enabled, RADV uses a global BO list | `radv_device.c:1179` |
| A memory allocation that is neither exported nor imported gets `RADEON_FLAG_NO_INTERPROCESS_SHARING` and, with the global list, `PREFER_LOCAL_BO` | `radv_device_memory.c:205-211` |
| Such a BO is created with `AMDGPU_GEM_CREATE_VM_ALWAYS_VALID` and `is_local`, and is never added to the global list | `winsys/amdgpu/radv_amdgpu_bo.c:493-500, 1084` |
| Imported and exported memory is not local and goes into every submit's BO list | same |
| Confirmed on the M75n through `amdgpu_gem_info`: local → `GTT VM_ALWAYS_VALID EXPLICIT_SYNC`; export → `GTT exported … EXPLICIT_SYNC`; udmabuf import → `GTT imported` (no `EXPLICIT_SYNC`) | `e3v-results/m75n-20261130T021841Z/bo-flags.txt` |
| `VK_EXT_map_memory_placed`: `memoryMapPlaced = true`, `memoryMapRangePlaced = false` (whole allocation only), `memoryUnmapReserve = true`; implemented as `mmap(MAP_SHARED | MAP_FIXED)` of RADV's DRM file at the `GEM_MMAP` offset | `radv_physical_device.c:1016-1018`, `radv_amdgpu_bo.c:589-627` |
| RADV memory types on this APU: 0/1 VRAM; 2 GTT USWC; 3/4 VRAM host-visible; 5/6 GTT cached; 7+ AMD device-coherent | `radv_physical_device.c:360-446`, vulkaninfo |
| amdgpu refuses to export `VM_ALWAYS_VALID` BOs (`-EPERM`) and userptr BOs | `amdgpu_dma_buf.c:257-265` |
| `drm_gem_mmap` looks the offset up *exactly*: a BO maps only from its start (length ≤ BO); only the DRM file that owns the handle may map it. Confirmed by probe C15: inner offset → `EINVAL`, another render-node file → `EACCES` | `drm_gem.c:1108`, `drm_vma_manager.h:96` |
| TTM mappings are `VM_PFNMAP | VM_IO | VM_DONTEXPAND | VM_DONTDUMP` | `ttm_bo_vm.c:481` |
| A foreign dma-buf (udmabuf) is imported with no caching flags, so its TTM caching is `ttm_cached` and its PTEs get `SNOOPED` | `amdgpu_dma_buf.c:287-309`, `amdgpu_ttm.c:1114-1117, 1342-1360` |

## 5. Options

**A — E3 (control).** CPU-owned memfd, imported per 16 MiB chunk through udmabuf.

**B — Vulkan-owned, placed map ("local").** `vkAllocateMemory` without export: RADV makes a
`VM_ALWAYS_VALID` GTT BO. `vkMapMemory2` with `VK_MEMORY_MAP_PLACED_BIT_EXT` puts one CPU view
at a chosen address. Pure Vulkan allows one view per allocation (range placement is not
supported), which cannot express guest aliases. Extra views are possible because RADV's placed map
is an mmap of its own DRM file: the file and the offset are read from the placed mapping
(`PROCMAP_QUERY` / `/proc/self/maps`, then an mmap probe over `/proc/self/fd`), and each further
view is an mmap of the whole BO plus `mremap` of the piece, as Kyty does. This relies on how Mesa
implements placed maps, not on any API contract.

**C — GEM-owned with Vulkan import ("gem").** A GTT BO created with `GEM_CREATE` on a render-node
file the emulator opens itself (its own GPU VM), exported as dma-buf, imported into Vulkan. The
import makes it non-local in RADV, so it costs exactly what an E3 chunk costs per submit, and
`VM_ALWAYS_VALID` cannot be used because such a BO cannot be exported. **The import requirement
removes the main advantage of GEM ownership.** It only adds control over the BO flags (USWC,
explicit sync).

**D — Vulkan-owned, exported ("export").** Exportable `vkAllocateMemory`, `vkGetMemoryFdKHR`,
CPU views by mmap of the dma-buf at any offset. Official API only; not local, so in the BO list.

**E — others, assessed without building them.**

| Option | Assessment |
| --- | --- |
| USERPTR / `VK_EXT_external_memory_host` | RADV refuses the `MAP_SHARED` memfd (E0b); per-submit validation of userptr BOs walks their pages (Kyty: ≈31 ms per submit for 13.5 GiB). Rejected. |
| KFD allocations / SVM (HMM) | KFD memory lives in the KFD process VM, used by compute queues, not by Vulkan; SVM loses GPU write access where the CPU write-protects pages (Kyty `svm_probe`), which shadPS4's page tracking does all the time. Rejected for a Vulkan renderer. |
| Sparse Vulkan buffers over imports | complementary, not a backing: verified on this machine for aliasing, shifted and stitched imports (PR #58). Keeps the BO-list cost of imports. |
| GEM BOs in RADV's own VM via libdrm device sharing | `amdgpu_device_initialize` returns the existing device for the same GPU, so a process can create `VM_ALWAYS_VALID` BOs in RADV's VM; but Vulkan cannot bind a `VkBuffer` to them, only raw BDA. Not pursued. |
| USWC or VRAM-carve-out memory as guest memory | GPU bandwidth equal to cached GTT here, CPU reads 0.11 GiB/s (section 6). Rejected as general guest memory; possible only for GPU-only, CPU-write-only data. |
| Split backings (GPU-accessible direct memory vs the rest) | adopted inside E3V: chunks that were never mapped are promoted, others stay on the memfd/E3 path; flexible memory should be excluded (open item). |

## 6. Hardware experiments (M75n)

Probe: `tools/uma_e3v_probe` (C, Vulkan + DRM uAPI, compute shaders through BDA). One binary
implements all four backings with the same region abstraction (GPU address + CPU views), so every
test runs the same code on every backing. Memory kinds for local/export/gem: `cached` (type 5),
`wc` (type 2), `vram` (type 3). Raw logs, environment and summaries:
`docs/research/e3v-results/m75n-20261130T021841Z/`.

### 6.1 Correctness (14 synchronized tests, 8 configurations, 2 full runs): all PASS

| Test | What is checked |
| --- | --- |
| C1 | CPU writes 4 KiB, immediate submit of a GPU copy, no flush; 2000 rounds; the GPU read the same page in the previous round |
| C2 | CPU reads (warms its cache), GPU fills, CPU checks; 2000 rounds |
| C3 | CPU and GPU update the same words alternately, 1000 rounds, no copies |
| C4 | GPU atomics → CPU check; CPU atomics → GPU read |
| C6 | CPU byte writes and GPU word writes into one 64-byte line, alternating |
| C7 | three CPU views at offsets 0, 64 KiB, 16 KiB of one physical range; CPU↔CPU and GPU↔CPU through them |
| C8 | two VkBuffers on one allocation at different offsets, write/read through both in one command buffer |
| C9 | 16 KiB granularity: replace one page of a view with another physical page, unmap one page (must fault), remap, reuse the whole VA for other memory; a GPU write through the replaced page |
| C10 | `mprotect` read-only (write faults; GPU write still visible), `PROT_NONE` (read faults), back to RW; on a view and on the primary mapping |
| C11a,b,d | `read`/`write` through a pipe, `pread`/`pwrite` on a file, private futex wait/wake |
| C12 | the guest unmaps the view while a GPU job that writes the memory runs (0.6–0.7 s); a new view sees the write |

Configurations: udmabuf; local cached/wc/vram; export cached/wc; gem cached/wc. 112/112 PASS in
the first run, 98/98 in the matrix run, 56/56 in the repeat.

**C1 on udmabuf passes**: on gfx902 + Linux 6.12 the GPU sees CPU stores that may still be in
the CPU cache (2000 × 1024 words, 0 stale). Kyty's BC-250 finding (udmabuf not snooped) does not
reproduce here, consistent with the kernel source (section 4). It is a per-platform fact and must
be re-checked on RDNA APUs.

### 6.2 Properties that differ (information, not pass/fail)

| Check | udmabuf (memfd views) | local / export / gem (TTM views) |
| --- | --- | --- |
| VMA flags | `sh mr mw me ms sd` | `pf io de dd` added (PFNMAP, IO) |
| `O_DIRECT` read into the view | works | `EFAULT` (needs GUP) |
| shared (non-private) futex | works | `EFAULT` |
| `process_vm_readv` | works | `EFAULT` |
| `/proc/self/mem` | works | works (TTM implements `access`) |
| private futex, `read`/`write`, `pread`/`pwrite` | works | works |
| execute (`mprotect` RX / RWX, call into it) | works | works (`/dev` is not `noexec` here) |
| userfaultfd registration | works | not possible on `VM_PFNMAP` (source; not run) |
| RSS accounting | counted | not counted; only MemAvailable/GTT show it |
| C5: a running shader polls a word the CPU writes and answers through memory | GPU sees the CPU store; the CPU never sees the GPU's answer until the dispatch ends (GPU L2 write-back) | same |
| C4b: concurrent CPU and GPU atomics on one word | ≈3000 of ≈3200 CPU increments lost | same (not guaranteed by Vulkan) |

shadPS4 uses none of the GUP-dependent calls on guest memory (`grep`: no `process_vm_*`, shared
futex, `O_DIRECT`, io_uring; libstdc++ `atomic::wait` uses private futexes). The optional
`--userfaultfd` tracking mode is incompatible with TTM views.

**Commit accounting (C14).** A 256 MiB local/export/gem allocation lowers MemAvailable by 256 MiB
and raises GTT use by 256 MiB at `vkAllocateMemory` time, before any touch. A 64 MiB udmabuf
lowers MemAvailable when `UDMABUF_CREATE` pins the memfd pages, and is charged to GTT at the first
submit that uses it. **Neither backing is lazily committed once it is GPU-visible.** After the WC
runs the TTM page pool kept 444 × 4 MiB (1.78 GiB) of freed write-combined pages, invisible to
MemAvailable until `drop_caches=2` ran the shrinker.

### 6.3 Performance, same workload (64 MiB region, 3 runs, build paused)

Medians; CPU in GiB/s over 32 MiB, GPU by timestamps (copy counts read + write bytes).

| Metric | udmabuf | local cached | export cached | gem cached | local wc | local vram |
| --- | --- | --- | --- | --- | --- | --- |
| CPU read | 17.7 | 14.5 | 15.5 | 16.8 | 0.11 | 0.11 |
| CPU write | 26.0 | 26.3 | 25.5 | 28.4 | 26.2 | 26.2 |
| CPU memcpy | 11.0 | 10.3 | 10.5 | 10.6 | 0.11 | 0.11 |
| CPU load latency, random 64 MiB (ns) | 122 | 128 | 127 | 125 | 149 (16 MiB) | 149 (16 MiB) |
| GPU copy | 15.0 | 15.0 | 15.0 | 15.0 | 15.0 | 15.1 |
| GPU read | 24.3 | 24.8 | 24.6 | 24.6 | 24.8 | 24.4 |
| GPU write | 17.0 | 17.2 | 17.1 | 17.3 | 17.2 | 17.1 |
| new 16 KiB CPU view (µs) | 2.3 | 17.6 | 4.4 | 3.8 | 17.1 | 13.6 |
| first access per 4 KiB page of a new view (µs) | 0.17 | 0.46 | 0.51 | 0.46 | 0.57 | 0.51 |
| tiny dispatch, `vkQueueSubmit` call (µs) | 11.9 | 11.4 | 11.7 | 11.7 | 11.4 | 11.2 |
| tiny dispatch, submit → fence → CPU sees result (µs) | 89.9 | 82.8 | 81.9 | 82.4 | 74.5 | 74.2 |

- The GPU reaches every kind of memory at the same speed on this APU, including the VRAM
  carve-out; snooping costs nothing measurable here. **There is no GPU bandwidth argument for
  driver-owned memory on gfx902.**
- Uncached kinds (USWC GTT, host-visible VRAM) read 150× slower on the CPU.
- memfd views are slightly faster for the CPU than TTM views (read +5–20 %, latency −4 %, new
  views 2–8× cheaper, first touch ≈3× cheaper).
- Allocation (256 MiB runs, `summary-perf256.txt`): driver-owned 16 MiB ≈ 2.2 ms, 256 MiB ≈ 37–40
  ms (cached; the pages are allocated and cleared up front), USWC 16 MiB 0.06–0.26 ms (TTM pool);
  udmabuf 16 MiB ≈ 6 ms including import, and its first submit costs ≈ 4 ms (pinning/GTT bind)
  against ≈ 0.6 ms for driver-owned memory.

### 6.4 Submission cost versus the number of buffer objects

N extra allocations of the backing (64 KiB, and 4 MiB for N ≤ 128), then 2000 submits of a tiny
dispatch; medians, two runs (`summary-submit.txt`, `summary-submit-fit.txt`).

| N | local | udmabuf | export | gem |
| --- | --- | --- | --- | --- |
| 0 | 11.9 | 17.7 | 24.7 | 13.8 |
| 16 | 18.1 | 30.9 | 21.4 | 21.7 |
| 64 | 13.3 | 81.3 | 93.6 | 72.2 |
| 256 | 12.1 | 147.1 | 144.1 | 150.8 |
| 512 | 11.8 | 361.4 | 336.1 | 357.9 |
| slope (least squares) | ≈0 | 0.64 µs/BO | 0.59 µs/BO | 0.65 µs/BO |

`vkQueueSubmit` CPU time in µs. The submit-to-completion latency rises by the same amount; GPU
execution time (timestamps) is flat at 7 µs. The cost depends on the number of BOs, not their size
(64 × 4 MiB: 51–95 µs, like 64 × 64 KiB). It is spent synchronously on the submitting thread.

What this means for E3: with 16 MiB chunks, a guest that has 1 GiB imported carries 64 chunks,
≈40 µs on every submit; 2 GiB, ≈80 µs. With E3's default 64 MiB budget (4 chunks) the cost is
≈2.5 µs and irrelevant. With 64 MiB chunks (the udmabuf limit) it is 4× lower. The VM_ALWAYS_VALID
path removes it completely.

## 7. Evaluation

| Criterion | A: E3 udmabuf | B: local (VM_ALWAYS_VALID) | C: gem | D: export |
| --- | --- | --- | --- | --- |
| Correctness, synchronized (probe) | pass | pass | pass | pass |
| PS4 memory model: aliases, 16 KiB remap, mprotect, exec | yes | yes | yes | yes |
| Syscalls on guest memory | all | no GUP (O_DIRECT, shared futex, process_vm_*), no userfaultfd | as B | as B |
| Vulkan renderer unchanged | yes | yes | yes | yes |
| CPU bandwidth / latency | best | −5–20 % read | −0–5 % | −5–12 % |
| GPU bandwidth | equal | equal | equal | equal |
| Copies | none | one copy-in per chunk at promotion | as B | as B |
| Physical memory | pinned when imported, charged to GTT at first use | committed at allocation, charged to GTT | as B | as B |
| Per-submit cost | 0.64 µs × chunks | **none** | 0.65 µs × chunks | 0.59 µs × chunks |
| Residency control | budget of imports | budget of promotions | as B | as B |
| Needs `/dev/udmabuf` (kvm group on Debian) | yes | no | no | no |
| Depends on Mesa internals | no | **yes** (placed map = DRM-file mmap; DRM file found in `/proc`) | no | no |
| Kernel or Mesa changes | none | none | none | none |
| Portability across AMD APUs | any amdgpu + udmabuf | any RADV that exposes `VK_EXT_map_memory_placed` (first Mesa version not checked) | any amdgpu | any RADV |
| Risk | low | medium: breaks silently if Mesa changes the placed-map implementation (falls back, see 8) | low | low |

Conclusions on this hardware:

1. **E3 stays the better default backing on gfx902** for small and medium shared footprints: equal
   GPU bandwidth, better CPU behaviour, full syscall compatibility, no dependence on Mesa
   internals. The only measured weakness is the BO-list cost, which grows with the number of
   imported chunks.
2. **B (local) is the only alternative with a measurable advantage**: no per-submit residency cost
   at any footprint, no udmabuf device. It is worth keeping as an independent hypothesis for large
   footprints and for RDNA APUs, where the BO count of a real title (hundreds of chunks) would
   cost hundreds of µs per submit with E3.
3. **C (gem) brings nothing over D on Vulkan**, because the import makes the BO non-local; the
   GEM-specific benefits of Kyty (VM_ALWAYS_VALID, GPU VA = guest VA) need a native PM4 backend.
4. **D (export)** is a clean, API-only alternative to udmabuf (no kvm group, no pinning of memfd
   pages), with E3's per-submit cost. Its value is deployment, not performance.

## 8. E3V prototype in shadPS4

Opt-in, on top of E3: `SHADPS4_UMA_SHARED_BACKING=1 SHADPS4_UMA_E3V=local|export`. Optional:
`SHADPS4_UMA_E3V_ONLY=1` (no udmabuf importer: chunks that are not promoted use the mirror, so a
guest test cannot pass through the E3 importer unnoticed), `SHADPS4_UMA_E3V_BUDGET_MB` (default
1024), `SHADPS4_UMA_DMABUF_CHUNK_MB` (chunk size, shared with E3, default 16).

- `Core::AddressSpace` (Linux) records which 1 MiB granules of the backing were ever mapped through
  the memfd, from process start, and splits backing maps at chunk boundaries. A chunk that no guest
  mapping ever used is offered to a `GpuBackingProvider` when it is first mapped; once promoted,
  every view of it is made by the provider. Chunks are never demoted. Unchanged when E3V is off.
- `SharedBacking` is the provider. `Promote`: `vkAllocateMemory` (type 5, `DEVICE_ADDRESS`; local
  without export, or exportable dma-buf), one `VkBuffer` over the chunk, then the CPU side: for
  local, a placed map at scratch addresses reveals RADV's DRM file and the BO offset
  (`PROCMAP_QUERY`), unmapped with `VK_MEMORY_UNMAP_RESERVE_BIT_EXT`; the canonical view at
  `BackingBase() + chunk offset` is replaced by a view of the new memory, the memfd data extents
  are copied in and the memfd range is punched. `MapPiece` maps whole BO + `mremap` (local) or
  mmaps the dma-buf (export). `Lookup` returns promoted chunks before the E3 importer is asked.
- `Vulkan::Instance` enables `VK_KHR_map_memory2` and `VK_EXT_map_memory_placed` (features
  `memoryMapPlaced`, `memoryUnmapReserve`) only for E3V local on RADV.
- Fallbacks: missing extension/feature, no suitable memory type, budget, or any failure in
  `Promote` → the chunk stays on the memfd and E3 (or the mirror) serves it. At renderer teardown
  the provider is detached; views keep their BOs alive (an mmap holds a GEM reference).

Not done in the prototype: excluding flexible memory from promotion (it is backed by the same
memfd, so it consumes the E3V budget although the PS4 GPU does not use it); refusing E3V when
`--userfaultfd` tracking is on (must be added before wider use); a promotion trigger later than the
first map (Kyty's reference-time residency).

## 9. shadps4-open-test on RADV

Guest suite `eb1f2fef`, built from source on the M75n (OpenOrbis v0.5.4, opengnm `fbb16e2`,
opengnm-psbc `365a223`; ELF hashes in `e3v-results/opentest-m75n-20261130/guest-elf-sha256.txt`).
Runner `scripts/run-test.py` inside a private headless Weston on RADV (`radv.sh`), timeout 30 s.
Two emulator builds, clang 19.1.7, C++ `-O0`: **base** = `c0728fd6` (E3 RADV tip, no `src/`
change after `c364436e`) and **E3V** = `94cd4dd3`. 21 UMA-related tests, readbacks Precise (P)
and Disabled (D). 294 runs, 0 infrastructure failures, 0 `<Critical>` lines.

Configurations: mirror (no opt-in); e3 (`SHADPS4_UMA_SHARED_BACKING=1`, udmabuf); e3v-local;
e3v-export; e3v-only (local, `SHADPS4_UMA_E3V_ONLY=1`: no udmabuf importer, so a chunk that is not
promoted uses the mirror). Every e3/e3v run was checked in its log for actual use: e3 runs log a
dma-buf import and a shared BufferCache request; e3v runs log a promotion and a lookup served by
a promoted chunk; e3v-only runs log zero dma-buf imports. The one test without a lookup is the
CPU-only `pm4_controls` (marked `no-e3v`/`no-import`).

| test | mirror P | mirror D | e3 P | e3 D | e3v-local P/D | e3v-export P/D | e3v-only P/D |
| --- | --- | --- | --- | --- | --- | --- | --- |
| gpu_solid_rt | PASS | PASS | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| buffer_compute_roundtrip, buffer_cpu_rewrite, buffer_pingpong, buffer_page_false_sharing, buffer_granularity_matrix | PASS | FAIL (R) | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| physical_alias | FAIL #5 | FAIL | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| image_buffer_alias | FAIL (#4, fix #48 not in this base) | FAIL | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| image_source_same_submit | FAIL (#48 not in base) | PASS | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| rt_buffer_order, tiled_rt_buffer_read | FAIL | FAIL | FAIL | FAIL | FAIL / FAIL | FAIL / FAIL | FAIL / FAIL |
| ordered_async_handoff, map_unmap_reuse, uma_churn, dma_order | PASS | FAIL (R) | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| dma_mixed_endpoints | PASS | PASS | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |
| dma_alias_order | FAIL #5 | FAIL | FAIL #8 | FAIL #8 | FAIL / FAIL | FAIL / FAIL | FAIL / FAIL |
| fallback_in_shared | PASS | FAIL (R) | PASS | FAIL (R) | PASS / FAIL | PASS / FAIL | PASS / FAIL |
| write_data_order, cond_exec_gpu_predicate | PASS | FAIL (R) | FAIL #11 | FAIL #11 | FAIL / FAIL | FAIL / FAIL | FAIL / FAIL |
| pm4_controls | PASS | PASS | PASS | PASS | PASS / PASS | PASS / PASS | PASS / PASS |

R: mirror readback disabled, not diagnostic. Full table with both binaries:
`e3v-results/opentest-m75n-20261130/table.md`; per-run summaries and logs next to it.

- **No regression and no improvement against E3.** Every marker of every E3V run, including the
  failure details (`case=`, offsets, values), is byte-identical to the E3 run of the same test and
  mode. Every marker of the E3V binary with the opt-in off is identical to the base binary.
- The `rt_buffer_order` / `tiled_rt_buffer_read` / mirror image failures are baseline failures
  of the E3 base, which predates kaaburgh/shadPS4#48 (merged into `main` only). `dma_alias_order`
  (#5/#8) and `write_data_order` / `cond_exec_gpu_predicate` (#11) are the known E3 failures; they
  come from per-VA sharing state and parse-time CP access, not from the backing, and E3V inherits
  them unchanged. PR #59 (E1C WRITE_DATA) is not in this base.
- **Negative control** (`neg-budget/`): e3v-only with `SHADPS4_UMA_E3V_BUDGET_MB=1` refuses every
  promotion; the same tests then behave as the mirror (`buffer_compute_roundtrip`, `uma_churn`,
  `map_unmap_reuse` FAIL in Disabled, `physical_alias` FAIL in both modes). So the e3v-only passes
  come from the promoted chunks.
- The suite fits in one 16 MiB chunk per process. It exercises aliases, remaps and the E1B
  completion contract on driver-owned memory, but not budget exhaustion, many chunks, or a
  real title's submit rate. It cannot show the BO-list advantage of e3v-local.

## 10. What is proven, what is read, what is hypothesis

**Shown by hardware experiments on the M75n (gfx902, RADV 25.0.7, Linux 6.12):**

- Non-exportable RADV allocations are `VM_ALWAYS_VALID`; exported ones and udmabuf imports are not
  (debugfs). The CPU cost of `vkQueueSubmit` grows by ≈0.6 µs per non-local BO and not at all for
  local ones; GPU time is unaffected (section 6.4).
- Driver-owned GTT memory (local, export, gem) and udmabuf imports are equally correct for every
  synchronized CPU/GPU pattern tested, including 16 KiB aliases and remaps, `mprotect`, exec and
  unmap during GPU writes (section 6.1). udmabuf is snooped on this platform.
- GPU bandwidth is the same for every memory kind; CPU access is slightly better through memfd
  views; uncached kinds are unusable for CPU reads (section 6.3).
- TTM views fail every GUP-based operation tested (`O_DIRECT`, shared futex, `process_vm_readv`)
  and work for copy-based ones; the DRM file maps a BO only from its start and only for its owner.
- Driver-owned memory is committed at allocation; udmabuf at import; freed USWC pages stay in the
  TTM pool until a shrinker runs.
- In shadPS4, E3V (local and export) serves guest buffers from driver-owned memory with the same
  open-test results as E3, and with the opt-in off it changes nothing (section 9).

**Read in source only (not run):** userfaultfd refuses `VM_PFNMAP`; the KFD/SVM limitations
(from Kyty's probes); the userptr per-submit page walk (Kyty); RADV's placed-map implementation
details beyond what the probe exercised; Mesa 26.2's 64 KiB sparse alignment (PR #58).

**Hypotheses for RDNA APUs (Steam Deck, Z1/Z2, Strix Point/Halo) and real titles:**

1. On RDNA APUs udmabuf imports may not be snooped (as Kyty found on gfx1013); then E3 would need
   cache maintenance and driver-owned memory would be the correct default. C1 must be run there
   first.
2. A real title with a GPU-visible footprint of 1–3 GiB in 16 MiB chunks would pay 40–120 µs per
   submit with E3 and nothing with E3V-local. Whether that is visible depends on the submit rate
   (unmeasured; an E2 measurement).
3. The snoop cost may be measurable on RDNA (Kyty: CC on all memory cost ≈25 % GPU time on the
   BC-250); then the memory type of guest memory becomes a per-chunk decision.
4. The RADV placed-map mechanism stays an mmap of the DRM file in later Mesa versions.

## 11. Next step

The most informative next step is not more work on gfx902 but **the same probe on an RDNA APU**
(Steam Deck or a Ryzen Z1/Strix machine): `tools/uma_e3v_probe/run_matrix.sh OUT correct perf
submit`. C1 decides whether E3 is even correct there without cache maintenance, and 6.3/6.4 decide
whether snooping or the BO list cost anything. On gfx902 the decision is made: keep E3 as the
default and E3V-local as an opt-in, and spend the next effort on the E3 issues that the
open-test suite shows (#11 via PR #59, #5/#8 via per-physical-chunk sharing state) — they are the
same for both backings. Before E3V is used on a real title: measure submits per frame and the
chunk count in an E2 run, and port E3/E3V onto upstream's memory-manager rewrite (`15b53eb8`,
2026-11-28, which moves `address_space.cpp` to `src/core/memory/` and deletes `memory.cpp`).

## 12. Reproduction

```sh
# Probe (about 30 min for the full matrix; PAUSE_MATCH stops a parallel build meanwhile)
make -C tools/uma_e3v_probe
tools/uma_e3v_probe/run_matrix.sh OUT correct perf submit
tools/uma_e3v_probe/run_perf64.sh OUT
# Emulator: build this branch (opt-in off = E3 base behaviour), then for each config
SHADPS4_UMA_SHARED_BACKING=1 SHADPS4_UMA_E3V=local [SHADPS4_UMA_E3V_ONLY=1] shadps4 ...
# Guest matrix (scripts copied to e3v-results/opentest-m75n-20261130/)
OUT=... SHADPS4=... TESTS="..." CONFIGS="mirror e3 e3v-local e3v-export e3v-only" \
    ./run-opentest-matrix.sh
```

Access needed: the render node (`render` group) and, for E3 and the udmabuf probe, `/dev/udmabuf`
(`kvm` group on Debian). No system setting was changed for these runs. Once, between runs, the TTM
page pool was released with `echo 2 > /proc/sys/vm/drop_caches`.
