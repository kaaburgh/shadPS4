<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

# Fork fixes prepared for upstream, rebased onto `8317cf44` (2026-11-29)

Nothing here has been sent upstream. Each branch `upstream-pr-8317cf4/NN-name` is
`base/upstream-8317cf4` (= `shadps4-emu/shadPS4` `main` at `8317cf44`) plus the commits of one
pull request. They replace the `upstream-pr/NN-name` branches, which were written against
upstream `23c41333` (Oct 2026) and are kept unchanged.

## How they were checked (M75n, Ryzen 3 3300U, Radeon Vega 6, RADV Mesa 25.0.7, Linux 6.12)

- Every branch was cherry-picked or ported, then all 27 were merged together
  (`test/upstream-pr-8317cf4-all`, merges clean) and built (clang 19, C++ `-O0`): no error.
- Each "clean" branch was read against upstream history of the files it touches: all are still
  needed, no duplicated functions or case labels (Haiku review, spot-checked).
- Guest tests: shadps4-open-test `eb1f2fef`, 40 tests, readbacks Precise, headless Weston on
  RADV. On plain upstream and on upstream + these branches, most GPU tests are not diagnostic on
  RADV: OpenGNM's EOP labels become visible before the GPU finishes (no E1B completion ordering),
  so outputs read as zero. This is the same on upstream `23c41333` + the two lavapipe fixes, so it
  is not a regression of the current upstream. The GPU and HLE effects were therefore measured on
  `research/uma-stack-up8317` (upstream + the UMA E1B/E3 stack, mirror backend) with and without
  these branches (`test/stack-with-prs`):

| Guest test | stack | stack + branches | branch that fixes it |
| --- | --- | --- | --- |
| hle_playgo | abort | PASS | 12 |
| hle_png | abort | PASS | 10 |
| hle_shareplay_remoteplay | abort | PASS | 13 |
| hle_trophy_metadata | abort | PASS | 17 |
| hle_video_recording | FAIL | PASS | 14 |
| kernel_clocks | abort | PASS | 19 |
| image_buffer_alias, image_source_same_submit, rt_buffer_order, tiled_rt_buffer_read | FAIL | PASS | 28 |
| shader_alu | abort (recompiler assert) | one op left: `f32_v.2 mul`, 2 lanes where the product rounds up to the smallest normal (expected 0x00800000) and the host flushes it to 0 | 02, 03, 06, 29, 30, 31 |
| hle_rtc | abort | PASS (after the second commit of 11: `sceRtcGetTick` multiplied the minute in 32-bit `int`, which overflows from minute 36 and showed up as a 2^32 µs error in an unoptimized build) | 11 |
| the other 28 | unchanged | unchanged | — |

No test changed from PASS to anything else. `patch_lookup` and `hle_ime` need host setup the
runner does not provide here; `hle_avplayer_frame` and `hle_language` fail with and without.

## Queue

| Branch | Commits | Status | Notes |
| --- | --- | --- | --- |
| 02-s-cmpk-u32-zero-extend | 1 | clean | |
| 03-s-min-max-scc | 1 | clean | |
| 05-ipc-exit-hang | 1 | clean | |
| 06-s-bfe-field-clamp | 1 | clean | base of 29 |
| 08-eop-int-sel-3 | 1 | adapted | selector renamed upstream to `DataAfterWriteConfirm`; handled like RELEASE_MEM since #5742. Needed by every OpenGNM-built guest. |
| 09-sparse-arena-limits | 1 | resolved | arena creation keeps upstream `SupportedUsage()`; GC part 2 arena code uses `arena_page_bits` |
| 10-png-validation | 1 | clean | |
| 11-rtc-parse | 2 | clean + 1 new | second commit fixes the `sceRtcGetTick` int overflow that hle_rtc found |
| 12-playgo-init-guard | 1 | clean | |
| 13-shareplay-remoteplay-null | 1 | reduced | the shareplay half is upstream (1c7f5ad8, #5531); remoteplay only |
| 14-video-recording-set-info | 1 | clean | |
| 15-trophy-popup-audio | 1 | clean | base of 20 |
| 16-rec709-output | 1 | resolved | settings list merged with `fast_shader_math`, `submit_draw_interval` |
| 17-trophy-metadata-outputs | 1 | resolved | kept upstream's bounded copies + terminators |
| 18-sdl-audio-queue-drop | 1 | clean | |
| 19-clock-getres-all-clocks | 1 | clean | |
| 20-trophy-popup-lifecycle | 2 | stacked on 15 | send after 15, or together |
| 21-wayland-hidpi | 1 | clean | |
| 22-procparam-sdk-version | 1 | resolved | header next to upstream `TryLoadSegment` (12a45645, other segments) |
| 23-psf-bounds | 1 | resolved | kept upstream's empty-file check (e2991c46, #5639) |
| 24-patch-provider-lookup | 1 | clean | |
| 25-audio-pacing-clock-jumps | 1 | clean | |
| 27-update-app-suffix | 1 | clean | |
| 28-image-buffer-ownership | 1 | ported | fork #48 (4 commits) squashed onto the async readback; the discard half uses upstream `DiscardBufferCache` + `ReadEdgeImagePages` |
| 29-shader-alu-opcodes | 3 (+06) | stacked on 06 | fork #49; dropped its `S_LSHR_B64` (upstream has one) and the `VMovRel*Helper` declarations (moved to IR upstream) |
| 30-fp64-lowering-exponent | 2 | clean | fork #50 |
| 31-s-brev-b64 | 1 | clean | fork #52 |

Dropped as already fixed upstream: 01-pfs-directory-read (3af540bc, #5784),
04-net-posix-msghdr (POSIX socket layer replaced by Core::Net; `sceNetSendmsgImpl` converts the
guest msghdr), 07-emulated-float-atomic-minmax (f048bb74, #5714), 26-flexible-memory-pool (the
rewrite replaced `fmem_map` with a flexible page pool, 15b53eb8, #5781).

Suggested order: 08 and 09 first (they unblock homebrew GNM guests and lavapipe), then the small
independent HLE/kernel fixes, then 06 → 29, 15 → 20, 30, 31, and 28 last (largest behaviour
change in video_core).
