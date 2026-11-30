<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

# UMA with about 1 GiB of shared guest memory (M75n, RADV)

The open-test guests used so far share at most a few MiB. This note measures mirror, E3 and E3V
when the CPU and the GPU share about **1 GiB**, finds two scaling problems, and fixes them with
physical sparse arenas (branch `research/uma-physical-arena-up8317`, commit `edc40f0e`).

## Workload

New guest test `uma_large_footprint` (shadps4-open-test branch `tests/uma-large-footprint`,
`8bf6195`). A pool of direct memory is made of N separate allocations ("regions"). Each round:

1. `cpu_write` — the CPU writes every word of every region;
2. `transform` — one dispatch per region rewrites it in place (all regions in one DCB);
3. `mix` — one dispatch per region reads the first half of region i and writes the second half
   of region i + 1 (one dispatch reads one allocation and writes another);
4. `cpu_verify` — the CPU checks every word against a model function.

Three rounds, 1024 MiB, as 16 × 64 MiB ("r64") or 256 × 4 MiB ("r4") regions, set through
`/app0/uma_large_footprint.cfg`. Each phase prints the guest's `sceKernelGetProcessTime`
difference (wall time). Host side, a sampler records MemAvailable, `mem_info_gtt_used`,
`mem_info_vram_used`, the emulator's RSS, SwapFree and its VMA count every 0.5 s (`run-large.sh`).

Machine: Lenovo M75n, Ryzen 3 PRO 3300U, Vega 6 (RADV, Mesa 25.0.7), Linux 6.12, 5.73 GiB RAM,
2 GiB VRAM carve-out, GTT 2.86 GiB, `vm.max_map_count` 65530 (Debian default), swap 4 GiB. The
machine is shared with other (mostly idle) agent sessions. Budgets for full sharing:
`SHADPS4_UMA_DMABUF_BUDGET_MB=1536`, `SHADPS4_UMA_E3V_BUDGET_MB=1536`.

Emulator builds:

- **Release**, as the upstream Linux CI builds it: `CMAKE_BUILD_TYPE=Release` (`-O3 -DNDEBUG`),
  `CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE=ON` (ThinLTO), clang-19, `-march=x86-64-v3` from
  `CMakeLists.txt`; lld instead of mold (not installed). `arena-rel` = `research/uma-physical-arena-up8317`
  (`62784179`, code of `edc40f0e`), `stack-rel` = `research/uma-stack-up8317` (`ddc3d4b3`, before
  the arenas). 57 min with `-j3` from an empty cache; the lowest MemAvailable during the build
  was 872 MiB, no swapping of note.
- **-O0** (C++ `-O0 -g1`, C `-O1`; inherited from the E3 gate scripts), used for the first runs
  below and for the A/B.

Binaries, hashes and the scripts: `e3v-results/large-footprint-1g-m75n-release/`.

## Results, Release build (3 runs each)

Median of 3 runs; the range is given when it is wider than 5 %. Times are sums over 3 rounds.

| Config | Status | Wall s | cpu_write s | transform s | mix s | cpu_verify s | Peak RSS MiB | MemAvailable drop MiB | VRAM MiB | VMAs |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mirror r64 Precise | PASS ×3 | 14.0 | 4.13 | 1.37 (1.27–1.67) | 0.24 | 7.15 | 2323 | 1605 (1293–2248) | 1743 | 470 |
| mirror r4 Precise | PASS ×3 | 44.9 | 4.13 | 1.53 (1.50–1.97) | 0.23 | **37.83** | 2324 | 1536 | 1823 | 470 |
| E3 r64 Precise, default 64 MiB budget | PASS ×3 (4 chunks shared, rest mirror) | 13.8 | 4.11 | 1.30 | 0.24 | 7.08 | 2323 | 1267 | 1743 | 470 |
| E3 r64 Precise, **before arenas** | PASS ×3, every region mirrored | 14.0 | 4.08 | 1.33 | 0.24 | 7.25 | 2323 | 1467 (1352–1779) | 1743 | 476 |
| E3V-local r64 Precise, **before arenas** | **abort** (`<Critical>`), 1 run | 5.5 | | | | | 275 | 1616 | 1744 | **47 854** |
| **E3 r64 Precise, arenas** | PASS ×3 | 6.8 | 1.89 | 0.51 | 0.19 | 3.21 | 1299 | 1310 | 723 | 393 (371–470) |
| **E3 r64 Disabled, arenas** | PASS ×3 | 6.8 | 1.91 | 0.56 | 0.18 | 3.21 | 1298 | 1319 | 723 | 470 (371–478) |
| **E3V-local r64 Precise, arenas** | PASS ×3 | 6.6 | 1.57 | 0.37 | 0.19 | 3.25 | 274 | 858 (829–1193) | 720 | 516 |
| **E3V-local r64 Disabled, arenas** | PASS ×3 | 6.5 | 1.52 | 0.36 | 0.18 | 3.25 | 274 | 1108 (1036–1280) | 719 | 513 |
| E3 r4 Precise | PASS ×3 | 6.7 | 1.89 | 0.46 | 0.20 | 3.20 | 1298 | 1306 | 721 | 470 |
| E3 r4 Disabled | PASS ×3 | 6.7 | 1.88 | 0.46 | 0.19 | 3.19 | 1298 | 1300 | 721 | 470 |
| E3 r4 Disabled, before arenas | PASS ×3 | 6.7 | 1.92 | 0.46 | 0.20 | 3.21 | 1299 | 1294 | 721 | 470 |
| E3V-local r4 Precise | PASS ×3 | 6.4 | 1.51 | 0.36 | 0.19 | 3.20 | 274 | 1225 (1048–1299) | 719 | 689 |
| E3V-local r4 Disabled | PASS ×3 | 6.4 | 1.49 | 0.36 | 0.19 | 3.21 | 274 | 1276 | 719 | 688 |
| E3V-local r4 Disabled, before arenas | PASS ×3 | 6.4 | 1.52 | 0.36 | 0.19 | 3.24 | 275 | 1193 (886–1232) | 719 | 687 |
| E3V-export r4 Disabled | PASS ×3 | 6.6 | 1.53 | 0.36 | 0.20 | 3.28 | 275 | 1264 (1217–1282) | 719 | 688 |

Rows without "before arenas" use `arena-rel`. E3V RSS leaves out the driver-owned memory
(TTM mappings are `VM_PFNMAP`); MemAvailable drop is the comparable figure.

## Release against -O0

The same code at `-O0` and in Release, run alternately (`run-ab-opt.sh`, 3 runs each):

| Config | Build | Wall s | cpu_write s | transform s | cpu_verify s |
| --- | --- | --- | --- | --- | --- |
| mirror r64 Precise | -O0 | 16.6 (15.4–18.1) | 6.35 (5.51–7.11) | 1.27 | 7.46 (7.29–7.92) |
| mirror r64 Precise | Release | 13.8 (11.9–13.9) | 4.11 (3.21–4.11) | 1.25 | 7.06 (6.44–7.21) |
| E3 r64 Precise | -O0 | 7.0 (5.6–7.2) | 1.91 (1.48–1.95) | 0.53 | 3.14 (2.34–3.23) |
| E3 r64 Precise | Release | 6.8 (5.6–6.9) | 1.91 (1.53–1.92) | 0.53 | 3.19 (2.40–3.24) |
| E3 r4 Disabled | -O0 | 6.9 (5.7–7.2) | 1.89 (1.49–1.93) | 0.49 | 3.03 (2.32–3.16) |
| E3 r4 Disabled | Release | 6.7 (5.3–6.7) | 1.89 (1.50–1.92) | 0.46 | 3.18 (2.30–3.21) |
| E3V-local r64 Precise | -O0 | 6.8 (5.4–6.8) | 1.54 (1.09–1.55) | 0.37 | 3.18 (2.36–3.22) |
| E3V-local r64 Precise | Release | 6.4 (5.4–6.4) | 1.51 (1.22–1.51) | 0.36 | 3.20 (2.59–3.25) |

- **Only the mirror gains from optimisation.** Its `cpu_write` (write-protection faults and
  uploads, all emulator code) drops by about a third, 6.35 → 4.11 s. Its readback does not:
  `cpu_verify` 7.5 → 7.1 s with large buffers, and 37.8 s in Release against 36.6 s at -O0 with
  256 small ones. The Precise readback cost is waiting for the GPU and copying per buffer, not
  emulator CPU code.
- **Shared backing is the same at both levels**: the guest's CPU loops touch guest memory
  directly and the GPU phases are GPU-bound, so the emulator's code is not on the measured path.
- **Machine state matters more than the build for the CPU phases.** The first of the three
  alternating rounds was about 25 % faster for *both* builds (E3 `cpu_verify` 2.3 against 3.2 s,
  E3V `cpu_write` 1.1–1.2 against 1.5 s), and so were all the earlier -O0 runs below. The cause
  was not identified (likely CPU clock or memory traffic on this shared machine). Times are
  therefore compared only within one series.

## Earlier results, -O0, one run each

Emulator `research/uma-stack-up8317` at C++ `-O0`; the arena rows use
`research/uma-physical-arena-up8317`. These runs fell in the faster machine state described above.

| Config | Status | Wall s | cpu_write s | transform s | mix s | cpu_verify s | Peak RSS MiB | MemAvailable drop MiB | VRAM MiB | VMAs |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mirror r64 Precise | PASS | 15.1–15.7 | 5.4 | 1.2–1.8 | 0.12 | 7.1 | 2329 | 1633–2107 | 1743 | 470 |
| mirror r4 Precise | PASS | 44.8 | 5.5 | 1.3 | 0.15 | 36.6 | 2330 | 1438 | 1823 | 470 |
| mirror r64 Disabled | FAIL (not diagnostic) | 10.4 | | | | | 2330 | | | |
| E3 r64, default 64 MiB budget | PASS (4 chunks shared, rest mirror) | 15.7–17.3 | 5.5–6.6 | 1.3–1.5 | 0.12–0.25 | 7.4–7.6 | 2329 | 1159–1786 | 1743 | 470 |
| E3 r64, big budget, before arenas | PASS, but every region is mirrored (crosses a chunk) | 14.8 | 5.3 | 1.2 | 0.12 | 6.8 | 2329 | 1405 | 1743 | 470 |
| E3V-local r64, before arenas | **abort**: `mprotect` ENOMEM | 5.0 | | | | | 281 | 1259 | 1743 | ≥ 36363 (sampled) |
| E3V-only, 256 MiB chunks, r64, before arenas | **abort**: same | 4.1 | | | | | 281 | 1413 | 976 | |
| E3 r4 Precise | PASS | 5.7 | 1.5 | 0.46 | 0.20 | 2.3 | 1306 | 1314 | 720 | 427 |
| E3 r4 Disabled | PASS | 5.7 | 1.5 | 0.48 | 0.19 | 2.3 | 1305 | 1322 | 721 | 470 |
| E3V-local r4 Precise | PASS | 5.3 | 1.0 | 0.39 | 0.19 | 2.3 | 281 | 978 | 719 | 688 |
| E3V-local r4 Disabled | PASS | 5.3 | 1.1 | 0.40 | 0.20 | 2.3 | 283 | 1241 | 719 | 687 |
| E3V-export r4 Disabled | PASS | 5.4 | 1.1 | 0.39 | 0.20 | 2.3 | 283 | 1265 | 719 | 688 |
| E3 r64 Precise, arenas | PASS | 5.7 | 1.5 | 0.52 | 0.15 | 2.3 | 1305 | 1320 | 722 | 479 |
| E3 r64 Disabled, arenas | PASS | 5.6 | 1.5 | 0.54 | 0.15 | 2.3 | 1305 | 1310 | 722 | 470 |
| E3V-local r64 Precise, arenas | PASS | 5.3 | 1.1 | 0.37 | 0.15 | 2.3 | 280 | 918 | 720 | 516 |
| E3V-local r64 Disabled, arenas | PASS | 5.5 | 1.1 | 0.37 | 0.14 | 2.5 | 281 | 1275 | 719 | 516 |
| E3 r4 Disabled, arenas | PASS | 6.2 | 1.6 | 0.51 | 0.20 | 2.6 | 1308 | 1332 | 721 | 559 |
| E3V-local r4 Disabled, arenas | PASS | 6.0 | 1.3 | 0.40 | 0.20 | 2.7 | 281 | 1282 | 719 | 690 |

Raw summaries, per-run memory peaks and samples: `e3v-results/large-footprint-1g-m75n/`.

## Findings

All of them hold in the Release build; numbers are from the Release series.

1. **The mirror works at 1 GiB but is slow and doubles memory.** 14 s for three rounds with large
   buffers; RSS 2.3 GiB (guest memfd plus staging) and 1.7 GiB of VRAM carve-out for the copies.
   With 256 small buffers the CPU readback (`cpu_verify`) alone takes 37.8 s: the Precise readback
   cost grows with the number of GPU-written buffers, not only with bytes, and does not shrink
   with compiler optimisation.
2. **Shared backing is about 2× (large buffers) to 7× (small buffers) faster at this size**, with
   1 GiB less RSS and 1 GiB less VRAM: 6.4–6.8 s against 14.0–44.9 s. Most of the gain is in the
   CPU phases (no write protection faults on upload, no readback): `cpu_write` 1.5–1.9 s against
   4.1 s, `cpu_verify` 3.2 s against 7.2–37.8 s. (At -O0 the ratio looked larger, 3× to 8×,
   because the mirror's own code was slower.)
3. **E3V is slightly faster than E3**: `cpu_write` 1.5 against 1.9 s, `transform` 0.36 against
   0.46–0.56 s, and needs up to ~450 MiB less MemAvailable (the spread between runs is large).
   The cause of the GPU-phase difference was not investigated; the earlier bandwidth probe found
   equal GPU bandwidth for all memory kinds, so it is more likely submission or synchronisation
   cost than memory speed (hypothesis).
4. **Chunk-crossing buffers were never shared.** A buffer that crosses a 16 MiB chunk boundary fell
   back to the mirror (issue #12); 64 MiB regions always cross one. With a big budget E3 then
   behaved exactly like the mirror (14.0 s). In readbacks Disabled, every word failed.
5. **E3V aborted on `vm.max_map_count`.** When those mirrored ranges lie in promoted (driver-owned)
   chunks, the mirror's page tracking `mprotect`s them page by page. TTM mappings are
   `VM_PFNMAP | VM_IO`, which the kernel never merges back, so each tracked 16 KiB page becomes a VMA:
   47 854 VMAs were sampled in Release (≥ 36 363 at -O0) before `mprotect` failed with ENOMEM
   (65 530 limit), against about 470 for the mirror on memfd views. Larger E3V chunks (256 MiB) did
   not help, because some regions still crossed a chunk. This is a property of TTM views plus
   page-granular tracking, not of 1 GiB as such: any tracked range inside promoted memory
   fragments it for good.
6. **Physical sparse arenas fix 4 and 5.** A range across chunks is now served from a sparse
   buffer over a window of the physical backing into which the chunks are bound (sparse binding of
   imported and of driver memory was verified on this RADV in PR #58). With them every region is
   shared: E3 r64 6.8 s and E3V r64 6.5–6.6 s, PASS in Precise and Disabled, all runs; VMAs stay at
   about 500. Small-buffer runs are the same with and without arenas (E3 r4 6.7/6.7 s, E3V r4
   6.4/6.4 s, medians of 3). The single -O0 runs had suggested a small slowdown (5.3–5.7 against
   6.0–6.2 s); that was the machine-state effect, not the arenas.

## Limits and open items

- Times include guest CPU loops, so they compare backends, not absolute speed; compare only
  within one series (see the machine-state note above).
- Arenas are 512 MiB windows every 256 MiB: a range larger than 256 MiB still falls back. Arenas
  count against the device's sparse address space (RADV reports 4 GiB on this machine); creating
  one is lazy and its failure keeps the mirror path.
- E3V still fragments VMAs when a range in promoted memory falls back for another reason
  (non-contiguous physical pages behind one buffer, a chunk on the memfd next to a promoted one).
  Possible remedies: keep such ranges shared through the GPUVM model (PR #57/#58), re-merge views
  after unprotect, or a higher `vm.max_map_count` (SteamOS and several recent distributions are
  reported to ship a much higher default; not checked here, and not changed on this machine).
- 1 GiB is the most this machine can run with the mirror: RSS 2.3 GiB and MemAvailable drops of
  up to 2.2 GiB out of ~3.5 GiB free. Larger pools need the carve-out reduced (planned) or a
  machine with more RAM.

## Regression check of the arenas (open-test, 21 UMA guests)

Same matrix as after the port (mirror, e3, e3v-local, e3v-export, e3v-only × Precise/Disabled,
210 runs, `e3v-results/opentest-m75n-arena/`), compared by the full `HOST_RESULT` line of each
log with the run on `research/uma-stack-up8317`:

- 206 of 210 results are byte-identical; 0 `<Critical>` lines; E3V results equal E3 in all 126
  comparable runs.
- The 4 differences are improvements: `fallback_in_shared` with readbacks Disabled on e3,
  e3v-local, e3v-export and e3v-only. Its `chunk_straddle` case (a buffer across a chunk
  boundary) now passes through an arena; `noncontiguous` (one buffer over non-adjacent physical
  pages) still fails, as expected (issue #12, needs the GPUVM model).

**Release build:** the same 210 runs with `arena-rel` give results byte-identical to the -O0
arena run (210/210), 0 `<Critical>` lines (`e3v-results/large-footprint-1g-m75n-release/matrix/`).
The fork PR stack (`test/stack-with-prs`, `ca9db43f`, 40 guests, mirror/Precise) in Release
matches the earlier -O0 run (`007065a5`) in 38 of 40; the two differences are `hle_rtc`, now PASS
because `ca9db43f` contains the `sceRtcGetTick` overflow fix, and the measured time printed by
`hle_audio_queue` (PASS in both).

Note on method: the earlier `summary.txt` files cut FAIL markers after `status=FAIL`. All
comparisons in these notes were rechecked against the full `HOST_RESULT` lines in the logs:
base vs E3V binary 84/84 identical, pre-port vs ported stack 210/210 identical, E3V vs E3 126/126
identical in every run directory. The runner now records the full line.
