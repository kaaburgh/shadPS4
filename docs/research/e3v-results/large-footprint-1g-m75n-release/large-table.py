#!/usr/bin/env python3
"""Aggregate run-large.sh summary.txt with repeats (NAME.REP): median and range per config."""
import re, sys, statistics, collections

runs = collections.OrderedDict()
for line in open(sys.argv[1]):
    m = re.match(r"(\S+) rc=(\d+) wall_s=([\d.]+) (.*?) :: (.*)", line)
    if not m:
        continue
    name, rc, wall, mid, marker = m.groups()
    base = re.sub(r"\.\d+$", "", name)
    d = dict(kv.split("=", 1) for kv in (mid + " " + marker).split() if "=" in kv)
    d["wall_s"] = wall
    runs.setdefault(base, []).append(d)


def col(ds, key, scale=1.0, fmt="%.1f"):
    vals = [float(d[key]) * scale for d in ds if key in d]
    if not vals:
        return ""
    med = statistics.median(vals)
    if len(vals) == 1 or max(vals) - min(vals) < 0.05 * max(abs(med), 1e-9):
        return fmt % med
    return (fmt % med) + " (" + (fmt % min(vals)) + "–" + (fmt % max(vals)) + ")"


keys = [("wall_s", 1, "%.1f"), ("cpu_write_us", 1e-6, "%.2f"), ("transform_us", 1e-6, "%.2f"),
        ("mix_us", 1e-6, "%.2f"), ("cpu_verify_us", 1e-6, "%.2f"), ("peak_rss_mib", 1, "%.0f"),
        ("peak_avail_drop_mib", 1, "%.0f"), ("peak_vram_mib", 1, "%.0f"), ("peak_vmas", 1, "%.0f")]
print("| Config | n | Status | Wall s | cpu_write s | transform s | mix s | cpu_verify s | "
      "Peak RSS MiB | MemAvailable drop MiB | VRAM MiB | VMAs |")
print("|---" * 13 + "|")
for base, ds in runs.items():
    st = collections.Counter(d.get("status", "rc=" + d.get("rc", "?")) for d in ds)
    status = ", ".join(f"{k}×{v}" if len(ds) > 1 else k for k, v in st.items())
    print(f"| {base} | {len(ds)} | {status} | " + " | ".join(col(ds, *k) for k in keys) + " |")
