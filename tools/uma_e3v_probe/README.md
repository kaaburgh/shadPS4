<!--
SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
SPDX-License-Identifier: GPL-2.0-or-later
-->

# UMA E3V probe

Standalone Vulkan + DRM probe that compares guest-memory backings on Linux AMDGPU/RADV with one
code path: `udmabuf` (E3 control), `local` (non-exportable Vulkan memory, VM_ALWAYS_VALID on RADV,
placed map plus views through RADV's DRM file), `export` (exportable Vulkan memory, dma-buf
views) and `gem` (GEM BO on the probe's own render-node file, dma-buf import). See
`docs/research/uma-e3v-driver-backing.md`.

```sh
make                                   # needs cc, glslc, Vulkan headers/loader, kernel uAPI headers
./e3v_probe --backend local --mem cached --mode correct
./e3v_probe --backend udmabuf --mode perf --mib 64
./e3v_probe --backend export --mode submit --bos 256 --bo-kib 64
./run_matrix.sh OUT correct perf submit   # PAUSE_MATCH=pattern stops matching processes meanwhile
./run_perf64.sh OUT
python3 -I summarize.py OUT/perf64-*.txt
```

`--mem cached|wc|vram` selects memory type 5, 2 or 3 on RADV RAVEN. udmabuf regions are limited
to `size_limit_mb` (64 by default). `/dev/udmabuf` and the render node must be accessible. The GPU
jobs are bounded (the spinning tests stop after a fixed budget, well under the ring timeout).
