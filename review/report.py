#!/usr/bin/env python3
"""report.py <results-dir>: turn dmabench sweep logs into report.md.

One table per device set: rows are workloads, columns are the sweeps found
(GB/s), followed by the single-write latency and the thread CPU.
"""
import glob, os, sys

d = sys.argv[1]
ORDER = ["stack-c245942-uring", "mode0-uring", "mode1-uring", "mode2-uring", "mode2-ioctl", "mode3-uring", "mode4-uring",
         "mode4-ioctl", "mode5-uring"]
NAMES = {
    "mode0-uring": "LL + MSI (stack)", "mode1-uring": "SAR/DAR + MSI", "mode2-uring": "SAR/DAR polled",
    "mode2-ioctl": "SAR/DAR polled, ioctl", "mode4-uring": "LL polled", "mode4-ioctl": "LL polled, ioctl",
    "mode5-uring": "LL polled, io-wq", "mode3-uring": "SAR/DAR polled, io-wq",
    "stack-c245942-uring": "stack build as posted",
}
data = {}   # label -> {(device set index, key): row}
setsize = {}  # device set index -> device count
for path in sorted(glob.glob(os.path.join(d, "*.tsv"))):
    label = os.path.basename(path)[:-4]
    if label == "preflight":
        continue
    rows = {}
    # sweep.sh runs the same matrix once per device set, in devsets order, and
    # a row only carries the device count. Two sets of the same size (one x8
    # chip, one x1 chip) are told apart by position: a repeated row starts
    # the next set.
    si, seen = 0, set()
    for line in open(path):
        f = line.split()
        if len(f) < 18 or f[7] != "|":
            continue
        wl = f[0].split("/")[0]
        key = (wl, int(f[2]), int(f[3]), int(f[5]))
        if key in seen:
            si, seen = si + 1, set()
        seen.add(key)
        setsize[si] = int(f[1])
        rows[(si, key)] = dict(gbs=float(f[8]), sqes=float(f[10]), cpu=float(f[13]), p50=float(f[14]),
                                      p99=float(f[15]), err=int(f[16]))
    data[label] = rows
labels = [l for l in ORDER if l in data] + sorted(l for l in data if l not in ORDER)
out = ["# DMA engine comparison: %s" % os.path.basename(os.path.normpath(d)), ""]
pre = os.path.join(d, "preflight.tsv")
if os.path.exists(pre):
    out += ["## Devices", "", "```", open(pre).read().rstrip(), "```", ""]
devsets = sorted({k[0] for r in data.values() for k in r})
# Name each set from devsets and preflight.tsv when they are there.
link = {}
if os.path.exists(pre):
    for line in open(pre):
        f = line.rstrip("\n").split("\t")
        if len(f) > 5:
            link[f[0]] = "%s %s GT/s" % (f[4], f[5])
setlists = open(os.path.join(d, "devsets")).read().split() if os.path.exists(os.path.join(d, "devsets")) else []

def setname(si):
    n = setsize[si]
    if si < len(setlists) and len(setlists[si].split(",")) == n:
        if n == 1:
            return "device %s (%s)" % (setlists[si], link.get(setlists[si], "link unknown"))
        return "%d devices" % n
    return "%d device%s" % (n, "" if n == 1 else "s")
keys = []
for l in labels:
    for k in data[l]:
        if k[1] not in keys:
            keys.append(k[1])

def name(k):
    wl, size, n, run = k
    s = "%s %d B x %d" % (wl, size, n)
    return s + (" (run %d)" % run if wl in ("kv", "l1") else "")

for metric, title, fmt in (("gbs", "Throughput, GB/s", "%.1f"), ("p50", "p50 request latency, µs", "%.1f"),
                           ("cpu", "Submitting thread CPU, % (ioctl: sum over threads)", "%.0f")):
    for nd in devsets:
        out += ["## %s: %s" % (title, setname(nd)), ""]
        out.append("| Workload | " + " | ".join(NAMES.get(l, l) for l in labels) + " |")
        out.append("|---|" + "---:|" * len(labels))
        for k in keys:
            cells = []
            for l in labels:
                r = data[l].get((nd, k))
                cells.append("" if r is None else (fmt % r[metric]) + ("*" if r["err"] else ""))
            if any(cells):
                out.append("| %s | %s |" % (name(k), " | ".join(cells)))
        out.append("")
out.append("`*` marks a run with failed requests; see the .tsv for errno counts.")
for extra in ("verify.log", "breakit.log", "dmesg-after-matrix.txt"):
    p = os.path.join(d, extra)
    if os.path.exists(p):
        out += ["", "## %s" % extra, "", "```", open(p).read().rstrip()[-6000:], "```"]
open(os.path.join(d, "report.md"), "w").write("\n".join(out) + "\n")
print("wrote", os.path.join(d, "report.md"))
