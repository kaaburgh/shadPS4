#!/bin/bash
# SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs the E3V probe matrix and keeps raw logs plus the environment.
#   ./run_matrix.sh OUT_DIR [correct] [perf] [submit]
# Processes matching PAUSE_MATCH (pgrep -f) are stopped during perf/submit runs, resumed after.
set -u
out=$1; shift
mkdir -p "$out"
here="$(cd -- "$(dirname -- "$0")" && pwd)"
export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/tmp}
{
  echo "date: $(date -u +%FT%TZ)"; uname -a; grep -m1 "model name" /proc/cpuinfo
  echo "mesa: $(dpkg-query -W -f='${Version}' mesa-vulkan-drivers 2>/dev/null)"
  echo "libdrm: $(dpkg-query -W -f='${Version}' libdrm-amdgpu1 2>/dev/null)"
  echo "gtt_total: $(cat /sys/class/drm/card0/device/mem_info_gtt_total) vram_total: $(cat /sys/class/drm/card0/device/mem_info_vram_total)"
  echo "udmabuf size_limit_mb: $(cat /sys/module/udmabuf/parameters/size_limit_mb) list_limit: $(cat /sys/module/udmabuf/parameters/list_limit)"
  echo "cpufreq governor: $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
  echo "gpu power_dpm_force_performance_level: $(cat /sys/class/drm/card0/device/power_dpm_force_performance_level 2>/dev/null)"
  free -m; cat /proc/loadavg
  echo "probe sha256: $(sha256sum "$here/e3v_probe" | cut -d' ' -f1)"
  echo "sources sha256:"; (cd "$here" && sha256sum e3v_probe.c e3v_tests.inc shaders/*.comp shaders/common.glsl)
} > "$out/environment.txt" 2>&1
pids() { [ -n "${PAUSE_MATCH:-}" ] && pgrep -f -- "$PAUSE_MATCH"; }
pause() { p=$(pids); [ -n "$p" ] && kill -STOP $p 2>/dev/null; sleep 3; }
resume() { p=$(pids); [ -n "$p" ] && kill -CONT $p 2>/dev/null; }
trap resume EXIT
cfgs="udmabuf:cached local:cached local:wc local:vram export:cached export:wc gem:cached"
for what in "$@"; do
  case $what in
  correct)
    for c in $cfgs; do b=${c%:*}; m=${c#*:}
      timeout 180 "$here/e3v_probe" --backend $b --mem $m --mode correct > "$out/correct-$b-$m.txt" 2>&1; echo "exit=$?" >> "$out/correct-$b-$m.txt"; done ;;
  perf)
    pause
    for rep in 1 2; do for c in $cfgs; do b=${c%:*}; m=${c#*:}
      timeout 600 "$here/e3v_probe" --backend $b --mem $m --mode perf --mib 256 > "$out/perf-$b-$m-r$rep.txt" 2>&1; echo "exit=$?" >> "$out/perf-$b-$m-r$rep.txt"
      echo "loadavg $(cat /proc/loadavg)" >> "$out/perf-$b-$m-r$rep.txt"; done; done
    resume ;;
  submit)
    pause
    for rep in 1 2; do for b in local export udmabuf gem; do for n in 0 1 16 64 256 512; do
      timeout 300 "$here/e3v_probe" --backend $b --mem cached --mode submit --bos $n --bo-kib 64 --iters 2000 >> "$out/submit-$b-64k-r$rep.txt" 2>&1
    done
    for n in 16 64 128; do
      timeout 300 "$here/e3v_probe" --backend $b --mem cached --mode submit --bos $n --bo-kib 4096 --iters 2000 >> "$out/submit-$b-4m-r$rep.txt" 2>&1
    done; done; done
    resume ;;
  esac
done
dmesg | grep -iE "amdgpu|drm|gpu|udmabuf" | tail -20 > "$out/dmesg-tail.txt"
