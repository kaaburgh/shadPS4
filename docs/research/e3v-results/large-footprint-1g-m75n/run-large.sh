#!/bin/bash
# SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
# One uma_large_footprint run with host memory sampling.
#   ./run-large.sh OUT_DIR NAME "pool_mib=.. region_mib=.. rounds=.." READBACKS [ENV=VAL ...]
# The env list selects the backend (e.g. SHADPS4_UMA_SHARED_BACKING=1 SHADPS4_UMA_E3V=local).
set -u
d="$(cd -- "$(dirname -- "$0")" && pwd)"
out=$1 name=$2 cfg=$3 mode=$4; shift 4
mkdir -p "$out"
echo "$cfg" > "$d/open-test/out/uma_large_footprint/uma_large_footprint.cfg"
log="$out/$name.log"; samples="$out/$name.samples"
args=(--readbacks "$mode" --timeout ${TEST_TIMEOUT:-900})
env_args=()
for kv in "$@"; do env_args+=("$kv"); [ "${kv%%=*}" = SHADPS4_UMA_SHARED_BACKING ] && args+=(--shared-backing); done
avail0=$(awk '/MemAvailable/{print $2}' /proc/meminfo); gtt0=$(cat /sys/class/drm/card0/device/mem_info_gtt_used); vram0=$(cat /sys/class/drm/card0/device/mem_info_vram_used)
( while true; do pid=$(pgrep -n -x shadps4 || pgrep -n -f "bin/shadps4-" ); rss=0; vmas=0; if [ -n "$pid" ]; then rss=$(awk '/VmRSS/{print $2}' /proc/$pid/status 2>/dev/null || echo 0); vmas=$(wc -l < /proc/$pid/maps 2>/dev/null || echo 0); fi; echo "$(date +%s.%N) $(awk '/MemAvailable/{print $2}' /proc/meminfo) $(cat /sys/class/drm/card0/device/mem_info_gtt_used) $(cat /sys/class/drm/card0/device/mem_info_vram_used) ${rss:-0} $(awk '/SwapFree/{print $2}' /proc/meminfo) ${vmas:-0}"; sleep 0.5; done ) > "$samples" &
sampler=$!
start=$(date +%s.%N)
env "${env_args[@]}" WESTON_LOG="$out/$name.weston.log" timeout $(( ${TEST_TIMEOUT:-900} + 60 )) "$d/radv.sh" python3 "$d/open-test/scripts/run-test.py" uma_large_footprint "${args[@]}" --shadps4 "$SHADPS4" > "$log" 2>&1
rc=$?; end=$(date +%s.%N); kill $sampler 2>/dev/null
marker=$(grep -o "HOST_RESULT SHADTEST.*" "$log" | head -1 | cut -c13-)
python3 -I - "$samples" "$avail0" "$gtt0" "$vram0" <<'PY' > "$out/$name.mem"
import sys
rows=[l.split() for l in open(sys.argv[1]) if len(l.split())==7]
a0,g0,v0=int(sys.argv[2]),int(sys.argv[3]),int(sys.argv[4])
if rows:
    print("peak_vmas=%d peak_avail_drop_mib=%.0f peak_gtt_mib=%.0f peak_vram_mib=%.0f peak_rss_mib=%.0f min_swapfree_mib=%.0f" % (max(int(r[6]) for r in rows),
        (a0-min(int(r[1]) for r in rows))/1024, (max(int(r[2]) for r in rows)-g0)/2**20,
        (max(int(r[3]) for r in rows)-v0)/2**20, max(int(r[4]) for r in rows)/1024, min(int(r[5]) for r in rows)/1024))
PY
imports=$(grep -c "UMA shared backing: imported" "$log"); promos=$(grep -c "UMA E3V: promoted" "$log"); crit=$(grep -c "<Critical>" "$log")
printf "%s rc=%s wall_s=%.1f imports=%s promotions=%s critical=%s %s :: %s\n" "$name" "$rc" "$(echo "$end - $start" | bc)" "$imports" "$promos" "$crit" "$(cat "$out/$name.mem")" "$marker" | tee -a "$out/summary.txt"
