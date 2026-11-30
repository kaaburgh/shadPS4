#!/bin/bash
# SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
# Same-workload perf comparison: 64 MiB region for every backend (udmabuf's size_limit_mb is 64).
#   PAUSE_MATCH=... ./run_perf64.sh OUT_DIR
set -u
out=$1; mkdir -p "$out"; here="$(cd -- "$(dirname -- "$0")" && pwd)"
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp}
pids() { [ -n "${PAUSE_MATCH:-}" ] && pgrep -f -- "$PAUSE_MATCH"; }
p=$(pids); [ -n "$p" ] && kill -STOP $p; trap 'p=$(pids); [ -n "$p" ] && kill -CONT $p' EXIT; sleep 3
for rep in 1 2 3; do for c in udmabuf:cached local:cached export:cached gem:cached local:wc local:vram; do b=${c%:*}; m=${c#*:}
  timeout 600 "$here/e3v_probe" --backend $b --mem $m --mode perf --mib 64 > "$out/perf64-$b-$m-r$rep.txt" 2>&1
  echo "exit=$? loadavg $(cat /proc/loadavg)" >> "$out/perf64-$b-$m-r$rep.txt"; done; done
for c in udmabuf:cached local:cached export:cached gem:cached; do b=${c%:*}; m=${c#*:}
  timeout 180 "$here/e3v_probe" --backend $b --mem $m --mode correct > "$out/correct2-$b-$m.txt" 2>&1; echo "exit=$?" >> "$out/correct2-$b-$m.txt"; done
