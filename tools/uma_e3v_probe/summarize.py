#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 shadPS4 Emulator Project
# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize e3v_probe PERF lines: median over repetitions per (backend, mem, metric, key)."""
import re, sys, statistics, pathlib, collections
rows = collections.defaultdict(list)
for path in sys.argv[1:]:
    for line in pathlib.Path(path).read_text(errors="replace").splitlines():
        if not line.startswith("PERF "):
            continue
        kv = dict(re.findall(r"(\w+)=([^\s]+)", line))
        key = []
        for k in ("size_mib", "bos", "bo_kib"):
            if k in kv:
                key.append(f"{k}={kv[k]}")
        rows[(kv["backend"], kv["mem"], kv["metric"], " ".join(key))].append(float(kv["value"]))
for (b, m, metric, key), v in sorted(rows.items()):
    med = statistics.median(v)
    spread = f"{min(v):.3f}..{max(v):.3f}" if len(v) > 1 else ""
    print(f"{b:8} {m:6} {metric:32} {key:24} median={med:10.3f} n={len(v)} {spread}")
