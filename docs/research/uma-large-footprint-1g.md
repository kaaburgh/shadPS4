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
`/app0/uma_large_footprint.cfg`. Each phase prints its guest process time. Host side, a sampler
records MemAvailable, `mem_info_gtt_used`, `mem_info_vram_used`, the emulator's RSS, SwapFree and
its VMA count every 0.5 s (`run-large.sh`).

Machine: Lenovo M75n, Ryzen 3 PRO 3300U, Vega 6 (RADV, Mesa 25.0.7), Linux 6.12, 5.73 GiB RAM,
2 GiB VRAM carve-out, GTT 2.86 GiB, `vm.max_map_count` 65530 (Debian default), swap 4 GiB.
Emulator: `research/uma-stack-up8317` (upstream `8317cf44` + UMA stack), C++ `-O0`; the arena runs
use `research/uma-physical-arena-up8317`. Budgets for full sharing:
`SHADPS4_UMA_DMABUF_BUDGET_MB=1536`, `SHADPS4_UMA_E3V_BUDGET_MB=1536`.

## Results (one run each; times are sums over 3 rounds)

| Config | Status | Wall s | cpu_write s | transform s | mix s | cpu_verify s | Peak RSS MiB | MemAvailable drop MiB | VRAM MiB | VMAs |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mirror r64 Precise | PASS | 15.1–15.7 | 5.4 | 1.2–1.8 | 0.12 | 7.1 | 2329 | 1633–2107 | 1743 | 470 |
| mirror r4 Precise | PASS | 44.8 | 5.5 | 1.3 | 0.15 | **36.6** | 2330 | 1438 | 1823 | 470 |
| mirror r64 Disabled | FAIL (not diagnostic) | 10.4 | | | | | 2330 | | | |
| E3 r64, default 64 MiB budget | PASS (4 chunks shared, rest mirror) | 15.7–17.3 | 5.5–6.6 | 1.3–1.5 | 0.12–0.25 | 7.4–7.6 | 2329 | 1159–1786 | 1743 | 470 |
| E3 r64, big budget, **before arenas** | PASS, but every region is mirrored (crosses a chunk) | 14.8 | 5.3 | 1.2 | 0.12 | 6.8 | 2329 | 1405 | 1743 | 470 |
| E3V-local r64, **before arenas** | **abort**: `mprotect` ENOMEM | 5.0 | | | | | 281 | 1259 | 1743 | ≥ 36363 (sampled) |
| E3V-only, 256 MiB chunks, r64, before arenas | **abort**: same | 4.1 | | | | | 281 | 1413 | 976 | |
| E3 r4 Precise | PASS | 5.7 | 1.5 | 0.46 | 0.20 | 2.3 | 1306 | 1314 | 720 | 427 |
| E3 r4 Disabled | PASS | 5.7 | 1.5 | 0.48 | 0.19 | 2.3 | 1305 | 1322 | 721 | 470 |
| E3V-local r4 Precise | PASS | 5.3 | 1.0 | 0.39 | 0.19 | 2.3 | 281 | 978 | 719 | 688 |
| E3V-local r4 Disabled | PASS | 5.3 | 1.1 | 0.40 | 0.20 | 2.3 | 283 | 1241 | 719 | 687 |
| E3V-export r4 Disabled | PASS | 5.4 | 1.1 | 0.39 | 0.20 | 2.3 | 283 | 1265 | 719 | 688 |
| **E3 r64 Precise, arenas** | PASS | 5.7 | 1.5 | 0.52 | 0.15 | 2.3 | 1305 | 1320 | 722 | 479 |
| **E3 r64 Disabled, arenas** | PASS | 5.6 | 1.5 | 0.54 | 0.15 | 2.3 | 1305 | 1310 | 722 | 470 |
| **E3V-local r64 Precise, arenas** | PASS | 5.3 | 1.1 | 0.37 | 0.15 | 2.3 | 280 | 918 | 720 | 516 |
| **E3V-local r64 Disabled, arenas** | PASS | 5.5 | 1.1 | 0.37 | 0.14 | 2.5 | 281 | 1275 | 719 | 516 |
| E3 r4 Disabled, arenas | PASS | 6.2 | 1.6 | 0.51 | 0.20 | 2.6 | 1308 | 1332 | 721 | 559 |
| E3V-local r4 Disabled, arenas | PASS | 6.0 | 1.3 | 0.40 | 0.20 | 2.7 | 281 | 1282 | 719 | 690 |

Raw summaries, per-run memory peaks and samples: `e3v-results/large-footprint-1g-m75n/`.

## Findings

1. **The mirror works at 1 GiB but is slow and doubles memory.** 15 s for three rounds with large
   buffers; RSS 2.3 GiB (guest memfd plus staging) and 1.7 GiB of VRAM carve-out for the copies.
   With 256 small buffers the CPU readback (`cpu_verify`) alone takes 36.6 s: the Precise readback
   cost grows with the number of GPU-written buffers, not only with bytes.
2. **Shared backing is about 3× (large buffers) to 8× (small buffers) faster at this size**, with
   half the RSS and 1 GiB less VRAM: 5.3–5.7 s against 15–45 s. Most of the gain is in the CPU
   phases (no write protection faults on upload, no readback): `cpu_write` 1.0–1.5 s against 5.4 s,
   `cpu_verify` 2.3 s against 7.1–36.6 s. E3V is slightly faster than E3 on CPU writes
   (1.0–1.1 s against 1.5 s) and needs ~400 MiB less MemAvailable.
3. **Chunk-crossing buffers were never shared.** A buffer that crosses a 16 MiB chunk boundary fell
   back to the mirror (issue #12); 64 MiB regions always cross one. With a big budget E3 then
   behaved exactly like the mirror (14.8 s). In readbacks Disabled, every word failed.
4. **E3V aborted on `vm.max_map_count`.** When those mirrored ranges lie in promoted (driver-owned)
   chunks, the mirror's page tracking `mprotect`s them page by page. TTM mappings are
   `VM_PFNMAP | VM_IO`, which the kernel never merges back, so each tracked 16 KiB page becomes a VMA:
   ≥ 36 363 VMAs were sampled before `mprotect` failed with ENOMEM (65 530 limit), against 470 for
   the mirror on memfd views. Larger E3V chunks (256 MiB) did not help, because some regions still
   crossed a chunk. This is a property of TTM views plus page-granular tracking, not of 1 GiB as
   such: any tracked range inside promoted memory fragments it for good.
5. **Physical sparse arenas fix 3 and 4.** A range across chunks is now served from a sparse
   buffer over a window of the physical backing into which the chunks are bound (sparse binding of
   imported and of driver memory was verified on this RADV in PR #58). With them every region is
   shared: E3 r64 5.6–5.7 s and E3V r64 5.3–5.5 s, both PASS in Precise and Disabled, VMAs stay at
   about 500. Small-buffer runs are unchanged within noise (5.3–5.7 s before, 6.0–6.2 s after,
   single runs).

## Limits and open items

- Single runs, `-O0` emulator; times include guest CPU loops, so they compare backends, not
  absolute speed.
- Arenas are 512 MiB windows every 256 MiB: a range larger than 256 MiB still falls back. Arenas
  count against the device's sparse address space (RADV reports 4 GiB on this machine); creating
  one is lazy and its failure keeps the mirror path.
- E3V still fragments VMAs when a range in promoted memory falls back for another reason
  (non-contiguous physical pages behind one buffer, a chunk on the memfd next to a promoted one).
  Possible remedies: keep such ranges shared through the GPUVM model (PR #57/#58), re-merge views
  after unprotect, or a higher `vm.max_map_count` (SteamOS and several recent distributions are
  reported to ship a much higher default; not checked here, and not changed on this machine).
- 1 GiB is the most this machine can run with the mirror: RSS 2.3 GiB and MemAvailable drops of
  up to 2.1 GiB out of ~3.5 GiB free. Larger pools need the carve-out reduced (planned) or a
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

Note on method: the earlier `summary.txt` files cut FAIL markers after `status=FAIL`. All
comparisons in these notes were rechecked against the full `HOST_RESULT` lines in the logs:
base vs E3V binary 84/84 identical, pre-port vs ported stack 210/210 identical, E3V vs E3 126/126
identical in every run directory. The runner now records the full line.
