# Blackhole DMA review: repeat the experiments on a Galaxy

This branch is tt-kmd PRs #330 and #334–#338 (host-to-device DMA over
io_uring, head `c245942`) plus a review experiment and the tools to measure
it. Nothing here is meant to merge.

**Your job:** repeat the measurements below on a Galaxy (32 Blackholes, mixed
x1 and x8 links), and bring back `review/results/<hostname>/` with a
`NOTES.md` describing anything that deviated. Do not interpret beyond what
you measured; the results go back to the session that wrote this.

`RUNBOOK-quietbox.md` is the full log of the original run on a 4 × p150b box,
including everything that went wrong. `results/quietbox/report.md` is what
its output looked like. Read both before starting.

## What is being compared

The review build keeps the uapi from #334 and adds a run-time switch,
`/sys/module/tenstorrent/parameters/dma_mode`:

| Mode | Engine | Completion |
|---|---|---|
| 0 | linked list, one chain per request (the stack as posted) | stop MSI per chain |
| 1 | SAR/DAR/size registers, one transfer per descriptor | stop MSI per descriptor |
| 2 | SAR/DAR/size registers, one data window | polled in the submitter |
| 3 | as 2 | polled in an io-wq worker |
| 4 | linked list, one chain per request | polled in the submitter |
| 5 | as 4 | polled in an io-wq worker |

It also adds `TENSTORRENT_IOCTL_DMA_WRITE` (33): the same request as a
blocking ioctl, polled, for modes 2 to 5. `dmabench -I` uses it with one
thread per device.

Questions the Galaxy run should answer:

1. On x1 links, how far behind linked-list mode is SAR/DAR (modes 1, 2)?
   On x16 it was 6x behind at 16 KiB.
2. With 32 chips, how does one io_uring thread (mode 0) compare with 32
   polling threads (mode 4 with `-I`), in GB/s and in CPU?
3. Do the break-it results hold?

## Rules

- **Drive the Galaxy over SSH from another machine** and keep a kernel log
  stream on that machine: `ssh HOST 'sudo dmesg -wT' >> galaxy-dmesg.log`.
- **Ask the user before flashing firmware, rebooting, or power-cycling.**
- **Never address a Tensix tile without the harvesting telemetry.** A read or
  write to a harvested column hangs the chip's NoC and nothing short of a
  full reset recovers it. `dmabench` checks this itself; `nocpeek` does not.
- **Never use `/sys/bus/pci/devices/<bdf>/reset`.** Resets go through the
  driver: `tools/reset --galaxy` (all chips, through IPMI, as root).
- If a chip stops answering (`tt_heartbeat` reads 4294967295, or
  `preflight.sh` reports no telemetry): stop, save `dmesg`, try
  `tools/reset --galaxy`, then `tt-smi -glx_reset`
  (`uvx --python 3.12 tt-smi@latest`), then ask the user.
- Load test builds with `insmod`; leave any DKMS install alone so a reboot
  restores the stock driver.
- Nothing else may be using the chips. The workloads overwrite DRAM and
  Tensix L1.

## Prerequisites

- Linux 6.6 or newer with an IOMMU enabled, kernel headers, gcc, python3,
  `liburing-dev` 2.2 or newer.
- Firmware containing tt-system-firmware#1635 (commit `00d491b2`) on every
  chip. No release had it as of 2026-12-16; the quietbox used the CI bundle
  `fw_pack-19.17.99.fwbundle` from that commit's merge-queue run
  (`gh run download 48731094019 -R tenstorrent/tt-system-firmware -n
  combined-fwbundle`, sha256 `694a7941…c7d2de`; it may have expired, in which
  case use any build of main after that commit). Flash with
  `uvx tt-flash@latest flash <bundle>`. `preflight.sh` checks the result.

## Steps

All as root on the Galaxy, from this checkout.

```sh
# 1. Build
make -j"$(nproc)"
make -C test -j"$(nproc)"
gcc -O2 -o tools/reset tools/reset.c -pthread
cd review
gcc -O2 -Wall -I.. -o dmabench dmabench.c -luring -lpthread
gcc -O2 -Wall -I.. -o bhtelem bhtelem.c
gcc -O2 -Wall -I.. -o nocpeek nocpeek.c

# 2. Load the review build and check every chip
rmmod tenstorrent; insmod ../tenstorrent.ko; sleep 30
dmesg | grep -c "DMA available"          # expect one per chip
export OUT=results/$(hostname)
./preflight.sh                           # writes $OUT/preflight.tsv and $OUT/devsets

# 3. The stack's own tests (mode 0)
(cd ../test && ./ttkmd_test) > $OUT/ttkmd_test.log 2>&1; echo "exit $?"

# 4. Verify, then measure, every mode (about 25 minutes)
./run-matrix.sh

# 5. Break-it round on one x8 chip (the first device in $OUT/devsets)
RESET_CMD="../tools/reset --galaxy" ./breakit.sh "$(cut -d' ' -f1 $OUT/devsets)"

# 6. Report
./report.py $OUT
```

`preflight.sh` picks three device sets: the first chip on the widest link,
the first on the narrowest, and all chips. To choose others, edit
`$OUT/devsets` (space-separated lists such as `5 0 0,1,2`).

Each sweep cell is one 3-second run. If time allows, repeat step 4 twice more
with `OUT=results/$(hostname)-run2` and `-run3` (copy `devsets` across) so
the variance is visible.

## What to record in NOTES.md

- Host, kernel, firmware version, CPU, memory configuration, IOMMU type.
- The `preflight.tsv` table and which device sets were used.
- Every command that failed and what was done about it.
- Every chip that hung, with the `dmesg` lines and how it was recovered.
- Anything skipped, and why.

## Tools

| File | Purpose |
|---|---|
| `dmabench.c` | Workload generator, benchmark and read-back verifier (`-h` for options) |
| `sweep.sh` | The standard matrix for one mode; `DEVSETS`, `SECS`, `LOGDIR` override defaults |
| `preflight.sh` | Per-chip link, firmware, harvesting and capability check; picks device sets |
| `run-matrix.sh` | Verification then a sweep for each mode, io_uring and ioctl |
| `breakit.sh` | Multi-process, starvation, kill -9, IRQ affinity and reset-under-load tests |
| `report.py` | Sweep logs to `report.md` |
| `bhtelem.c` | Firmware telemetry tags by NOC read; no dependencies |
| `nocpeek.c` | One 32-bit NOC read or write; no dependencies; can hang a chip |

Workloads (`dmabench -w`), endpoints in translated coordinates from
tt-isa-documentation `BlackholeA0/NoC/Coordinates.md`:

| Name | Models | Destinations |
|---|---|---|
| `seq` | bulk load | DRAM, one bank at a time, sequential |
| `kv` | KV-cache drain (tt-d-gen shapes) | 8 DRAM banks, `-r` writes per bank |
| `l1` | program load | enabled Tensix L1s, `-r` writes per core |
| `scatter` | sparse updates | random bank, random 2 MiB region, random size |
| `mix` | 70% kv, 15% 1 MiB seq, 10% l1, 5% scatter | all of the above |

Result columns: workload, devices, bytes per descriptor, max descriptors per
request, requests in flight per device, run length, banks, `|`, GB/s, MiB/s,
requests/s, descriptors/s, descriptors per request, thread CPU %, p50 and p99
request latency in µs, errors, bad/verified words.

## Known limits of the experiment

- Polled modes serialize callers on a mutex with no ordering or fairness.
- Mode 5 does not spread across chips: io-wq adds a worker only when one
  sleeps, and a polling worker never does.
- `dmabench` uses the lowest enabled-column count across the chosen devices
  and refuses to run if any has a DRAM bank disabled. It does not handle
  harvested Tensix rows (tag 59); `preflight.sh` prints `rows=` so check it
  reads `none` or all ones before trusting `l1`, `mix`.
- Interrupt-handler CPU in modes 0 and 1 is not measured.
