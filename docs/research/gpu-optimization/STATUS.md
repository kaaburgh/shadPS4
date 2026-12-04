# Cross-emulator GPU optimization census — initial architecture pass

Date: 2026-12-04. Status: PARTIAL / static evidence only. No emulator code changed, no build or runtime measurement in this pass.

## Frozen revisions

| Repository | Ref | Commit |
|---|---|---|
| shadps4-emu/shadPS4 | main | e771049b94e75517dbb8504ed159b0dce81f33b6 |
| kaaburgh/shadPS4 | main | 473fa844026a6159bd6625789981b0eaba504acf |
| kaaburgh/shadPS4 | research/uma-stack-up8317 (also research/uma-e3v-driver-backing-up8317) | ddc3d4b3b87973053685ed260eb108d36344bbe3 |
| kaaburgh/shadPS4 | research/uma-e0-census-up8317 | 8a8d1fb72ec19b8cdaae1b9d1427244c1aede364 |
| kaaburgh/shadps4-open-test | main | eb1f2fefb1afc01baa2e2fa15265c81135b1c8e9 |
| kaaburgh/opengnm-psbc | main | 685eace00c196b919e7983aa254385bc41ee26fb |
| tomasmosca/shadPS4-sotc | sotc | f7ceb8d07aeda3e0dbc6b19d3d0d278d8dbdc066 |

All refs checked via GitHub API. Research target is frozen upstream, not the older fork main or UMA stack. The documentation branch is based on fork main for storage only. Fork main BufferCache::ReadMemory lacks the upstream async parameter (fork lines 146–215 versus upstream 134–213); do not treat these as identical controls.

## Evidence and provenance

- Primary implementation comparison: [sotc README](https://github.com/tomasmosca/shadPS4-sotc/blob/f7ceb8d07aeda3e0dbc6b19d3d0d278d8dbdc066/README.md), [coherency notes](https://github.com/tomasmosca/shadPS4-sotc/blob/f7ceb8d07aeda3e0dbc6b19d3d0d278d8dbdc066/documents/sotc-fork-notes.md), source files inspected below. Fork starts from 94e2177; GPL-2.0-or-later per notes and README. Reported tests Windows/NVIDIA, not proof on Linux/RADV. Known limitations include one zero read after DMA eviction, potential deferred EOP overwrite of newer shader stores, untracked data sharing stack pages. These are blockers for direct broad port.
- [Upstream RFC #4316](https://github.com/shadps4-emu/shadPS4/issues/4316), 2026-04-24: author reports 106 Finish/frame and 7.23 ms cumulative CPU wait/frame on RTX 5090 Bloodborne Precise, frame capped at 33.33 ms. Historical evidence, not current baseline.
- [AnyPS5 #6890](https://github.com/boykopovar/AnyPS5/issues/6890), [#17533](https://github.com/boykopovar/AnyPS5/issues/17533), [discussion #1612](https://github.com/boykopovar/AnyPS5/discussions/1612): public reports of resource-table expansion/churn, repeated per-draw content-key/descriptor resolution and proposal for GPU-side descriptors. Different guest API and resource-table shape; cannot extrapolate magnitudes to PS4.
- [KytyPS5 fork experimental notes](https://github.com/Jetsku/KytyPS5/blob/main/docs/EXPERIMENTAL.md), [release notes](https://github.com/Jetsku/KytyPS5/releases): public descriptions of eager readback, descriptor memoization, recorder thread; some experiments reduce VRAM without FPS gain. No source-level port or license audit in this pass.
- XCL campaign #3011 public technical discussion was referenced previously; full page https://greemsc.github.io/xcl-campaigns/campaign-3011.html could not be opened in this pass. No individual XCL/VIctory change has been authenticated against its original commit here. Do not fetch blocked source or use leaked game data; keep XCL/VIctory evidence secondary. No claim that every candidate originates in that project. Independently implement general techniques or reuse verified compatible licensed upstream/sotc code with attribution.
- Existing project: [E0 validation](https://github.com/kaaburgh/shadPS4/blob/ddc3d4b3b87973053685ed260eb108d36344bbe3/docs/research/uma-e0-validation.md), [E0 capture protocol](https://github.com/kaaburgh/shadPS4/blob/ddc3d4b3b87973053685ed260eb108d36344bbe3/tools/uma_e0/README.md), [E3V](https://github.com/kaaburgh/shadPS4/blob/ddc3d4b3b87973053685ed260eb108d36344bbe3/docs/research/uma-e3v-driver-backing.md), [E1C/E3 scenario plan](https://github.com/kaaburgh/shadps4-open-test/blob/eb1f2fefb1afc01baa2e2fa15265c81135b1c8e9/docs/uma-e1c-e3-scenario-plan.md), [open-test README](https://github.com/kaaburgh/shadps4-open-test/blob/eb1f2fefb1afc01baa2e2fa15265c81135b1c8e9/README.md). E3V already compares KytyPS5-Native GEM backing on M75n; do not duplicate that campaign.

## Architecture map (line numbers at frozen upstream)

All paths relative to src/video_core unless noted.

| Component | Observed implementation | Consequence |
|---|---|---|
| buffer_cache/buffer_cache.cpp:123–213 | InvalidateMemory invokes ReadMemory; 512 KiB aligned window, exact GPU-modified intervals, packed staging copy, asynchronous DeferOperation or synchronous Finish and backing write | Dirty range tracking and batching already present. Remaining hypotheses: window amplification, wait attribution, overlap/early readback. |
| buffer_cache/memory_tracker.h:28–112 | CPU/GPU modification bits, upload and download range walking, region invalidation | Generic dirty tracking already present; do not replace indiscriminately. |
| buffer_cache/buffer_cache.cpp:215–240, header:55 | Read-only non-GPU-dirty buffers <=16 KiB stream via CopySparseMemory; otherwise sparse arena EnsureResident and SynchronizeMemory | Repeated unchanged stream snapshots plausible; measure and evaluate #5575, not a duplicate implementation. |
| buffer_cache/buffer_cache.cpp:330–449,450–473 | GetArena, EnsureResident allocate missing sparse ranges, BDA table upload; SynchronizeMemory packs changed CPU ranges into one staging allocation and copy | Persistent sparse residency and batched uploads present. No resident_ranges removal found in this cpp; open #5727/#5432 address this. Need full lifetime audit before asserting no release anywhere. |
| renderer_vulkan/vk_scheduler.cpp:94–143 | Upload command buffer; Flush submits without waiting; Finish submits and waits presubmit tick; Wait may Flush; PopPendingOperations checks work semaphore | Avoid treating all waits as removable. Record cause and actual timeline; deferred work already supported. |
| texture_cache/texture_cache.cpp:110–177 | DownloadImageMemory supports Sync, Priority, deferred completion | Async image download already present. |
| texture_cache/texture_cache.cpp:1091–1194 | LRU, memory pressure thresholds, GPU-valid images need preservation; batches downloads but two Finish sites (hash check and final visibility) | Pressure-driven stalls possible; not a new LRU design. Pending-visibility correctness needed before removing waits. |
| renderer_vulkan/vk_rasterizer.cpp:431–467,788–878,1002+ | BindResources rebuilds write vectors, binds buffers, prepares and binds textures; resource validity and barrier tracking intertwined | Measure per-draw work; memoization must not skip hazards, dirty uploads or image layout transitions. |
| renderer_vulkan/vk_pipeline_common.cpp:22–46 | pushDescriptorSetKHR or descriptor heap/updateDescriptorSets/bindDescriptorSets | Distinguish resource resolve, descriptor writing, and Vulkan call overhead. |
| src/shader_recompiler/ir/passes/srt.h:16–28 | SRT walker representation | Need trace call sites and actual walker working set; no claim it dominates current shadPS4. |
| page_manager.cpp:425–468 | Signal handler routes read/write faults via Rasterizer; GPU-thread assumption; Linux UFFD fallback | Separate handler type, access type and fault cause. No allocation, logging or new ordinary locks in signal hooks. |

### Closest comparison: sotc
At f7ceb8d: buffer_cache.cpp lines 297–325 write shadows, 339+ stream dedup, 367–392 synced-range generation cache, 581+ eager ring, 1049+ arena allocations; buffer_cache.h lines 118–122 MemEpoch, 261–308 state; vk_rasterizer.cpp 563–593 last_draw reuse; vk_scheduler.cpp 21–24 CommandRecorder. Notes explicitly describe invalidation boundaries and limitations. These are mechanisms to study, not safe drop-in patches. Additional exact commit attribution and diff against current upstream remain open.

## Candidate register v0

| ID | Candidate | Status | Priority |
|---|---|---|---|
| GPUOPT-001 | Readback wait attribution/window tuning, then bounded prefetch or generation-aware deferred reads | MEASURE FIRST | P0 |
| GPUOPT-002 | Repeated small read-only snapshots, direct stable-buffer binding or same-session upload dedup | EVALUATE EXISTING PR #5575 | P1 |
| GPUOPT-003 | Resource resolve/SRT walker and binding memoization, no-op transitions | MEASURE FIRST; EVALUATE #5411/#5652 | P1 |
| GPUOPT-004 | Sparse arena residency lifetime / pressure GC | EVALUATE #5727/#5432; dependency #5816 | P1 |
| GPUOPT-005 | Texture GC readback/visibility stalls | MEASURE FIRST; coordinate #5434/#5628 | P2 |
| GPUOPT-006 | Separate command recording thread | DEFER until CPU attribution and ownership model | P3 |
| GPUOPT-007 | Persistent buffer arenas, CPU/GPU dirty tracking, batched uploads, async image downloads | ALREADY PRESENT at least in part | No new implementation |
| GPUOPT-008 | DirectStorage/BCPack, RDNA2 mesh/RT | NOT APPLICABLE as direct PS4 port | None |
| GPUOPT-009 | Canonical shared guest backing / driver-owned memory | ALREADY IN UMA research; E3V | Separate campaign |
| GPUOPT-010 | Guest completion label timing | E1B/E1C dependency; correctness rather than new perf port | Separate campaign |
| GPUOPT-011 | Shader pipeline warmup/journal and compile-ahead | DEFER pending separate cold/warm profile | P3 |

No candidate is marked IMPLEMENT based solely on static source inspection.

## Existing upstream work (open at check)
Checked bodies and head SHAs through GitHub API. These are author claims, not reproduced findings.
- #5575 821c4c0dce269a6819d2d4a90f0b379158e6b580: unchanged small read-only buffers use arena, fall back on writes, no texel path; AMD RX 7800 XT.
- #5727 4d5093b6ada1902ebbe05578bc67bd95da22c20b: release fully covered sparse blocks after guest unmap, skip remapped ranges; reported Linux/NVIDIA.
- #5432 31bec1529d8362a803b19dcabb20b357febc7f36: multilevel page table/dynamic EnsureResident, GC groundwork.
- #5434 b3cdcdee3814681b80c925fb565ae33505a2d042: demand image readback on CPU read fault.
- #5628 bf2fd667a4bb8252195bd606e2821df526236d5e: explicit ACQUIRE_MEM/RELEASE_MEM visibility, separate dirty requests, synthetic OpenOrbis results reported.
- #5649 4abf6bf552fe58a4f265381a4dc2c73946cc6391: GPU-written shader backing coherency, depends on #5628.
- #5816 dec8040655e73ac53f5a96bac8e1e69d4fd47949: avoid watchers reinstalled after unmap, mapped DMA sync.
- #5411 9a45515d004da6e8dcd172e6c760196f5a85728a: no-op partial texture transition memo, author reported median 70.6 -> 56.3 ms on RX 5700 XT single scene and 3.7M offline randomized calls without difference.
- #5652 41480015032cba07fdd1e6c055f79171beb184a6: coalesce identical subresource pending transitions, source/destination dependency semantics.
Other open PRs discovered by search, not yet inspected in detail: #5280, #5467, #5650, #5159, #5624, #5678, #5773, #5503, #5218. Check updated state before any implementation.

## Shortlist: experiments and gates

### 001: readback/waits
Start with telemetry only. Attribute Finish/Wait/submit to buffer faults (read vs write vs CP), image readbacks, GC, presenter, explicit guest sync. Count requested bytes, window span, actual dirty bytes copied, range count, staging footprint, completion delay, CPU block ns and critical path vs accumulated thread time. Existing E0 already emits Readback, Finish, Fault, SubmitSession, Submit, Complete, BackingWrite and observer bounds; reuse schema where compatible rather than introduce new ordering or observer waits. Need upstream async signature adaptation.
Workloads: buffer_compute_roundtrip, buffer_pingpong, buffer_cpu_rewrite, buffer_page_false_sharing, buffer_granularity_matrix, ordered_async_handoff, write_data_order; add repeated sparse small-result readback and partial CPU overwrite (same page different words) with explicit guest ordering. Test hot/cold windows and controlled sparse GPU writes. Oracle exact guest markers; negative control omit or stale synchronization. Compare 512 KiB vs page/request-sized policies first, only if wait or amplification material. Do not arbitrarily delay a demanded CPU read or use only PM4 as a safe flush boundary. Any speculative readback must retain generation, producer tick, alias epoch and exact byte ownership; cannot overwrite a later CPU or GPU write.
UMA: distinguish mirror/shared backing; shared paths can avoid mirror copies but still require visibility/completion. No new E1B/E1C implementation here.

### 002: stable small-buffer uploads
Measure ObtainBuffer stream path requests/bytes, same-address reuse across draws/dispatches, CPU mutations between uses, GPU modifications, actual copy time. Use existing buffer_compute_roundtrip and buffer_cpu_rewrite; add many dispatches reading constant UBO/SSBO with unchanged data, then rewrite, same-VA remap, physical alias mutation. Compare frozen baseline with #5575 first (isolated pinned PR build; audit diff/rebase). If PR sufficient, classify as existing and report rather than port. Compare within-session dedup vs stable arena only if need remains. Do not skip access barriers or assume same guest address implies identical bytes. Stream snapshots intentionally preserve record-time values; direct reuse changes this lifetime and requires protection against CPU/GPU writes before execution. Distinguish texel/aliased images, flags and alignment. Test on hardware with differing sparse block sizes.

### 003: resource resolve/descriptor and transitions
Separate timings: SRT traversal/flattened data, FindImage/RefreshImage, BindBuffers/PrepareTextures/BindTextures, Pipeline::BindResources, runtime transitions. Record repeated key opportunities, not raw guest bytes. Add repeated stable descriptor bindings and mutation/remap; different image layouts, feedback and image-buffer aliasing. Existing image_buffer_alias, image_source_same_submit, rt_buffer_order and tiled_rt_buffer_read are correctness controls; image/sampler workloads may need PSBC extensions (current documented set-0 UBO/SSBO ABI does not suffice for all cases). For no-op transition tests use native Runtime/Image harness with sync validation and differential model; evaluate #5411/#5652 first. Cache keys must include mapping/generation, pipeline layout, relevant ranges and resource lifetime; do not cache away uploads/barriers. SRT walker cache invalidation includes GPU writes and unmaps; shared physical aliases matter. GPU-side descriptor resolution is a separate high-risk architecture change, not first candidate.

### 004: residency
Run uma_churn, map_unmap_reuse, physical_alias, fallback_in_shared, plus bounded repeated allocate/use/unmap and low budget remap/alias test; measure allocated/resident/released bytes, allocation count, Vk memory budget, peak and slope, sparse binds, waits. Start with #5727; #5432 is a broader alternative, #5816 affects watcher lifecycle. Use synthetic low-budget controls, not deliberate host OOM. Any reclamation must wait for actual consumers, preserve newest GPU bytes or prove dead, avoid remapped ranges, ensure sparse timeline and BDA table publication ordered. No zero-read-on-first-use behavior accepted. Separate image GC and buffer arena resident-set changes. UMA E3/E3V budget/pinned-memory path has its own policy.

### 005: texture GC stalls
Instrument hash-probe readback and final download visibility waits separately, image age, memory-pressure threshold, bytes, upload on subsequent re-use. Synthetic pressure workload needs valid guest image/alias semantics; reuse existing image tests first. Evaluate #5434/#5628 and #5280/#5650 for ordering prerequisites. Do not remove final wait until pending image version can be correctly resolved by every possible consumer, including raw buffer alias and CPU accesses. Correctness is more important than latency. Defer implementation until 001/003 telemetry exists.

## Next run (P0) — instrumentation plan
1. Freeze actual base SHA and baseline settings, confirm upstream PR status. Compare the E0 hook locations and schema to current upstream; recover only compatible telemetry, no semantic UMA changes. Keep this research separate from UMA branch.
2. Build small opt-in counters/timers and deterministic runner. Counters only by default or explicitly enabled; no per-draw log by default; bounded event transport if needed. Record source SHA, GPU/driver, readbacks mode, tracking method, warm/cold cache, repetitions, result hash/markers, dropped events. Run instrumentation-off/on control and negative controls; reject incomplete captures for exact conclusions.
3. Execute existing synthetic suite on lavapipe for correctness (existing fork README documents lavapipe EOP/sparse-arena prerequisites; verify current upstream before applying any fixes). lavapipe is not the hardware performance baseline.
4. RTX 5070 Ti baseline for hardware; 7945HX3D iGPU for second backend/UMA comparison if available. M75n currently not assumed operational. No claims of actual GPU access from this chat. A/B/A interleaved, same binary/settings/workload and warmup; report median and p95/p99, GPU work vs CPU blocking, uncertainty and regressions. Confirm actual guest completion; capped FPS not a sufficient performance oracle.
5. Candidate gates: semantics/negative controls first; demonstrate current cost with a bounded measurement; compare against existing PRs rather than duplicate; require reproducible reduction exceeding run-to-run noise and no significant adverse copy/VRAM/wait shift. Do not set FPS target before baseline.

## Outstanding limitations
Initial static pass, not exhaustive census; no complete XCL #3011, no VIctory source, no game-specific implementation audit, no runtime, no formal cross-repo license verification apart from observed shadPS4/sotc file headers and notes. No full upstream PR patch or review-comment audit; bodies and heads only. No complete source-level comparison of UMA stack versus new upstream, nor opengnm-psbc implementation audit. Open-test existing plans document some raw PM4 semantics not validated on physical PS4, and limited image compiler support; preserve those caveats. Full candidate-by-candidate SOTC diff and measurement hook implementation remain next work. No upstream PR or emulator modifications in this stage.
