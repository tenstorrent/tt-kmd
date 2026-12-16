# DMA stack review: runbook

Steps taken while reviewing tt-kmd #330, #334–#338 (Blackhole host-to-device
DMA over io_uring), written so they can be repeated on a Galaxy.

Entries are in the order they were done. Commands are exact unless marked.

## Systems

| | Driver session | Machine under test |
|---|---|---|
| Host | local workstation | `tt-quietbox.local` (user `joel`, passwordless sudo) |
| Kernel | 6.8.0-149 | 7.0.0-44-generic, Ubuntu 26.04.1 |
| Cards | n/a | 4 × p150b, Gen5 x16, at 01:00.0, 41:00.0, 42:00.0, c1:00.0 |
| IOMMU | n/a | AMD, on (ivhd0–2) |

Everything is driven over SSH from the workstation so that a hang on the
machine under test does not take the session with it. Recovery is physical
(BMC not on the network).

Galaxy differences to expect: 32 chips, 28 of them x1 links; `tt-smi -r`
resets every chip; different firmware board target (`galaxy*`, in the same
combined bundle).

## 2026-12-16

### 1. Baseline (before any change)

- Driver: DKMS `tenstorrent/2.12.1~pre`, loaded, no users.
- Firmware: 19.17.1.0 on all four cards. `lspci -vv` shows `MSI: Count=1/1`.
- Remote `~/git/tt-kmd` is a personal checkout (branch
  `ajovanovic/import_dmabuf`); left untouched. Work goes in `~/dma-review/`.

Check commands:

```sh
for b in 01 41 42 c1; do
  d=/sys/bus/pci/drivers/tenstorrent/0000:$b:00.0
  echo "$b fw=$(cat $d/tenstorrent/*/tt_fw_bundle_ver) $(cat $d/current_link_speed) x$(cat $d/current_link_width)"
  sudo lspci -s $b:00.0 -vv | grep -o 'MSI: Enable. Count=[0-9/]*'
done
```

### 2. Firmware with HDMA channel 1 left to the host

The stack needs tt-system-firmware#1635 (merged 2026-12-11, commit
`00d491b2d5777895c246c81e3b54be36e7cfdc3b`). No release contains it
(v19.17.2 does not). CI built a combined bundle at that exact commit.

```sh
# workstation
gh run download 48731094019 -R tenstorrent/tt-system-firmware -n combined-fwbundle
sha256sum fw_pack-19.17.99.fwbundle
# 694a794157bffaaf75059646b14ac29feb369c4041401e49bf7f41e55cc7d2de
scp fw_pack-19.17.99.fwbundle joel@tt-quietbox.local:dma-review/fw/

# machine under test
cd ~/dma-review
uvx tt-flash@latest --no-color --no-tty flash fw/fw_pack-19.17.99.fwbundle \
  | tee logs/flash-$(date +%Y%m%d-%H%M%S).log
```

Result: `FLASH SUCCESS` on all four, tt-flash 4.2.0.

- Firmware now reads 19.17.99.0; `MSI: Count=1/2` with the stock driver
  (2 vectors advertised, 1 enabled), links still Gen5 x16.
- tt-flash rewrote the boot-critical images (`cmfw`, `safeimg`, `failover`)
  on every card because the bundle describes them differently from what was
  on the chip. Going back to a release bundle will rewrite them again.
- `dmesg` shows `pcieport 0000:00:01.1: AER: device recovery failed` during
  the post-flash reset; devices came back and FW log forwarding re-enabled.
  Not investigated.
- The CI artifact expires; the copy is kept at `~/dma-review/fw/` on the
  quietbox.

To go back: `uvx tt-flash@latest flash --download 19.17.1` (not done; may
need `--allow-major-downgrades`/`--force` since 19.17.99 > 19.17.1).

### 3. Build and load the stack

Working copy: `origin/ajovanovic/bh-dma-5-example` at `c245942`, as a git
worktree on the workstation (`~/git/tt-kmd-dma-review`), copied to the
machine under test and built there (its kernel differs).

```sh
# workstation
git worktree add --detach ~/git/tt-kmd-dma-review origin/ajovanovic/bh-dma-5-example
rsync -a --delete --exclude .git ~/git/tt-kmd-dma-review/ joel@tt-quietbox.local:dma-review/stack/

# machine under test
sudo apt-get install -y liburing-dev          # 2.14 here; tests need >= 2.2
cd ~/dma-review/stack && make -j32 && make -C test -j32
gcc -O2 -o tools/dma-write tools/dma-write.c -luring
gcc -O2 -o tools/reset tools/reset.c
sudo rmmod tenstorrent && sudo insmod ./tenstorrent.ko   # DKMS install untouched
```

Result: all four cards log `DMA available, completions on vector 1`;
`lspci` shows `MSI: Count=2/2`. A reboot restores the DKMS 2.12.1-pre driver.

Keep a kernel log stream on the workstation so an oops survives a hang:

```sh
ssh -o ServerAliveInterval=15 joel@tt-quietbox.local 'sudo dmesg -wT' >> quietbox-dmesg.log
```

### 4. Stack's own tests (baseline)

```sh
cd ~/dma-review/stack/test && sudo ./ttkmd_test          # exit 0, 61 s, 4 devices
for d in 0 1 2 3; do sudo ../tools/dma-write /dev/tenstorrent/$d 17 12 0 4096; done
```

- Pass. Log: `~/dma-review/logs/ttkmd_test-stack-baseline.log`.
- The whole suite raises only 26 DMA completions per chip (`/proc/interrupts`,
  vector `1-edge`), so its DMA coverage is thin.
- Skipped on this box: huge-page pinning tests (no hugetlb pages configured).

### 5. Review tools (in `review/` of the worktree, not part of the stack)

| File | Purpose |
|---|---|
| `dmabench.c` | Workload-shaped benchmark and read-back verifier for `DMA_WRITE` |
| `sweep.sh` | Standard matrix: 1 card and all cards, writes `logs/<label>.tsv` |
| `bhtelem.c` | Prints firmware telemetry tags (harvesting, capability bit); no deps |
| `nocpeek.c` | One 32-bit NOC read or write through the driver ioctls; no deps |

```sh
cd ~/dma-review/stack/review
gcc -O2 -Wall -I.. -o dmabench dmabench.c -luring
gcc -O2 -Wall -I.. -o bhtelem bhtelem.c && gcc -O2 -Wall -I.. -o nocpeek nocpeek.c
```

Workloads in `dmabench` (`-w`), with the endpoints from tt-isa-documentation
`BlackholeA0/NoC/Coordinates.md` (translated coordinates):

| Name | Models | Destinations |
|---|---|---|
| `seq` | bulk load (weights) | DRAM, one bank at a time, sequential |
| `kv` | KV-cache drain (tt-d-gen shapes) | 8 DRAM banks, `-r` writes per bank |
| `l1` | program load | Tensix L1s, `-r` writes per core |
| `scatter` | sparse updates | random bank, random 2 MiB region, random size |
| `mix` | 70% kv, 15% 1 MiB seq, 10% l1, 5% scatter | all of the above |

DRAM: 8 banks of 4 GiB at x in {17,18}, y in {12,15,18,21}. Tensix: x in
{1..7, 10..16}, y in {2..11}, 1536 KiB of L1 each.

### 6. Harvested Tensix columns hang the chip (test-setup hazard, not a stack bug)

**Read the harvesting telemetry before addressing any Tensix tile.**

```sh
sudo ./bhtelem /dev/tenstorrent/0
# tag 34 = 0x00000fff   ENABLED_TENSIX_COL: 12 of 14 columns on these p150b
# tag 36 = 0x000000ff   ENABLED_GDDR: all 8 banks
# tag 79 = 0x00000008   FW_ACTIVE_CONFIG_0: bit 3, HDMA channel 1 is the host's
```

Harvested columns are renumbered to the highest translated X, so here
x = 15 and 16 are dead. What happened before the harness checked this:

- One 4 KiB `DMA_WRITE` to (15,2): `DMA timed out (channel status 0x1)`,
  `DMA channel won't stop; DMA is off until the device is reset`, then a
  PCIe Completion Timeout and DPC containment on the root port. Reproduced on
  two cards.
- A plain `NOC_READ` of (16,11) (`./nocpeek /dev/tenstorrent/2 16 11 0x80000`)
  did the same to a third card, so this is not specific to DMA. The ioctl
  returned success with `0xffffffff`, and kept doing so for live tiles
  afterwards.
- Recovery: `tt-smi -r` (needs `uvx --python 3.12`, no cp314 wheel), `tt-smi
  --use_luwen -r`, `tools/reset --asic` and `tools/reset --dmc` all failed
  (`Couldn't communicate with firmware; NOC is likely hung`). A host reboot
  recovered all three. No `ipmitool` on this box.

`dmabench` now reads tag 34 and only addresses enabled columns, and refuses
to run unless all 8 DRAM banks are enabled. On a Galaxy, check every chip:
harvesting differs per chip.

### 7. Linked-list stack baseline sweep

```sh
cd ~/dma-review/stack/review && sudo ./sweep.sh ll-stack-c245942
```

Output: `~/dma-review/logs/ll-stack-c245942.tsv`. Columns: workload, devices,
bytes per descriptor, max descriptors per SQE, SQEs in flight per device,
run length, banks, then GB/s, MiB/s, SQE/s, descriptors/s, descriptors per
SQE, submitting-thread CPU %, p50 and p99 SQE latency in µs, errors,
bad/verified words.

Each workload was first run with `-v` (read-back verification, one SQE in
flight) on one card and on all four: 0 mismatches.

### 8. Review branch: alternative engine back-ends

Local branch `review/sardar` in the worktree (uncommitted changes on top of
`c245942`; `git -C ~/git/tt-kmd-dma-review diff` shows them). Same uapi, same
validation, engine selected at run time:

```sh
rsync -a --delete --exclude .git ~/git/tt-kmd-dma-review/ joel@tt-quietbox.local:dma-review/sardar/
cd ~/dma-review/sardar && make -j32
sudo rmmod tenstorrent && sudo insmod ./tenstorrent.ko
echo N | sudo tee /sys/module/tenstorrent/parameters/dma_mode
```

| `dma_mode` | Engine | Completion |
|---|---|---|
| 0 | linked list, one chain per request (the stack as posted) | stop MSI per chain |
| 1 | SAR/DAR/size registers, one transfer per descriptor | stop MSI per descriptor |
| 2 | SAR/DAR/size registers, one data window repointed as needed | polled in the submitter |
| 3 | as 2 | polled in an io-wq worker |
| 4 | linked list, one chain per request | polled in the submitter |

It also adds `TENSTORRENT_IOCTL_DMA_WRITE` (number 33, experiment only): the
same `struct tenstorrent_dma_write` as a blocking ioctl, polled; needs
`dma_mode` 2, 3 or 4. `dmabench -I` uses it with one thread per device.

Every mode was verified by read-back (`dmabench -v`) on `kv`, `l1` and
`scatter` before measuring: 0 mismatches.

### 9. Sweeps on the review branch

```sh
cd ~/dma-review/sardar/review
for m in 0 1 2 3; do echo $m | sudo tee /sys/module/tenstorrent/parameters/dma_mode
  sudo ./sweep.sh sardar-mode$m; done
echo 2 | sudo tee /sys/module/tenstorrent/parameters/dma_mode; sudo ./sweep.sh sardar-ioctl -I
echo 4 | sudo tee /sys/module/tenstorrent/parameters/dma_mode
sudo ./sweep.sh sardar-mode4-ioctl -I; sudo ./sweep.sh sardar-mode4-uring
```

Logs: `~/dma-review/logs/sardar-*.tsv`. One p150b at Gen5 x16, GB/s:

| Workload | 0: LL + MSI, io_uring | 1: reg + MSI | 2: reg polled | 4: LL polled, ioctl |
|---|---|---|---|---|
| seq 4 KiB × 64 | 16.1 | 0.67 | 1.5 | 16.6 |
| seq 16 KiB × 64 | 32.0 | 2.8 | 5.4 | 32.6 |
| seq 64 KiB × 64 | 39.1 | 9.7 | 15.8 | 39.6 |
| seq 1 MiB | 41.5 | 35.2 | 38.1 | 42.0 |
| kv 4352 B × 60 | 12.0 | 0.69 | 1.5 | 13.3 |
| kv 19584 B × 32 | 24.0 | 3.0 | 6.0 | 25.1 |
| kv 36864 B × 8 | 14.4 | 5.0 | 8.1 | 18.7 |
| l1 16 KiB, new core each | 8.0 | 2.2 | 4.0 | 11.2 |
| scatter | 13.6 | 4.4 | 7.4 | 17.4 |
| one 4 KiB write, p50 latency | 14.9 µs | 14.1 µs | 5.0 µs | 4.8 µs |

All four cards, GB/s (mode 0 from one thread; mode 4 ioctl from four threads):

| Workload | 0: LL + MSI, io_uring | 4: LL polled, ioctl |
|---|---|---|
| seq 4 KiB × 64 | 41.8 | 63.9 |
| seq 16 KiB × 64 | 121.0 | 122.1 |
| seq 1 MiB | 144.6 | 145.4 |
| kv 4352 B × 60 | 33.6 | 52.7 |
| kv 19584 B × 32 | 88.8 | 97.3 |
| kv 36864 B × 8 | 61.6 | 74.4 |
| l1 16 KiB, new core each | 28.6 | 45.4 |
| scatter | 56.5 | 68.5 |
| one 4 KiB write at a time, requests/s | 183,545 | 778,877 |

Not measured: host CPU spent in the interrupt handler in mode 0; the polled
modes burn one core per busy chip (thread CPU 100% each). x1 links were not
available here; on a Galaxy 28 of 32 chips are x1, where a transfer takes
about 13 times longer and per-descriptor overhead matters less.

(Superseded by step 10: the box has since been rebooted.)

### 10. Break-it round against the stack as posted (`c245942`)

Rebuild `dmabench` in the stack tree first (it defines the experimental ioctl
number itself), and check the stack module is the one loaded: it has no
`dma_mode` parameter.

```sh
cd ~/dma-review/stack/review && gcc -O2 -Wall -I.. -o dmabench dmabench.c -luring -lpthread
cd .. && sudo rmmod tenstorrent && sudo insmod ./tenstorrent.ko
ls /sys/module/tenstorrent/parameters/        # no dma_mode
```

| Test | Command (dev 0) | Result |
|---|---|---|
| 8 processes, 32 in flight each | `for i in 1..8; do dmabench -Q -d 0 -w kv -s 19584 -r 4 -n 32 -q 32 -t 3 & done` | About 1000 `-EBUSY` per process (256 wanted, queue holds 128). Shares from 0.17 to 24.5 GB/s. No kernel messages. |
| Greedy fd vs small writes | `dmabench -d 0 -w seq -s 2097152 -n 1024 -q 64 -t 4 &` then `dmabench -d 0 -w seq -s 4096 -n 1 -q 1 -t 3` | The 4 KiB writer gets 39 writes/s at 25.7 ms each (alone: about 66,000/s at 15 µs). |
| kill -9 mid-flight, 20 times | `dmabench -w mix -q 32 -t 5 &` `sleep 0.3; pkill -9 dmabench` | Clean: no kernel messages, verify run passes after. |
| IRQ affinity flips under load | write `/proc/irq/N/smp_affinity_list` for every tenstorrent IRQ, 2000 rounds, during a 6 s run | Clean: 0 errors, 24.7 GB/s. |
| Driver ASIC reset under load | `dmabench ... -t 8 &` `sleep 1; tools/reset --asic 0` | In-flight requests fail with `-ENODEV`; DMA works and verifies after. |

Do not use the sysfs `reset` file (`/sys/bus/pci/devices/<bdf>/reset`, method
`bus`). It is not the supported reset path. On this box:

- After it, the device still answers NOC reads but every `DMA_WRITE` times
  out (`DMA timed out (channel status 0x1)`), also when nothing was in flight.
- A following `tools/reset --asic` fails (`RESET_PCIE_LINK failed`) and the
  card stops responding. A control card that never ran DMA died the same
  way, so that part is not caused by the stack.
- Three cards needed a host reboot.

The box was rebooted afterwards and is on the DKMS 2.12.1-pre driver with
firmware 19.17.99.0. Reload a test build with `rmmod`/`insmod` as in step 3.

### 11. Single MSI vector (completions share vector 0 with firmware)

The review build has a review-only parameter `msi_vectors_cap` (in
`interrupt.c`) that caps the vectors the driver asks for.

```sh
cd ~/dma-review/sardar && sudo rmmod tenstorrent
sudo insmod tenstorrent.ko msi_vectors_cap=1 dma_mode=0
dmesg | tail      # "DMA available, completions on vector 0" x4
grep tenstorrent /proc/interrupts     # one 0-edge IRQ per card
cd review
for w in seq kv l1 scatter mix; do
  sudo ./dmabench -Q -d 0,1,2,3 -w $w -s 19584 -r 4 -n 32 -t 2 -v
done
sudo LOGDIR=../../logs sh sweep.sh mode0-1vec-uring
```

Result: every workload verifies (0 mismatches over about 5.3M checks).
Throughput and latency match two vectors within run-to-run noise
(`results/quietbox/mode0-1vec-uring.tsv` vs `mode0-uring.tsv`; every cell
is one 3 s run). The shared path costs one extra `INT_STAT` read for each
firmware interrupt.

### 12. Firmware without the DMA capability

v19.17.2 (released 2026-12-15) does not contain tt-system-firmware#1635
(`compare 00d491b2...v19.17.2`: diverged), so the current release is the
"old firmware" case.

```sh
# workstation
gh release download -R tenstorrent/tt-system-firmware v19.17.2 -p fw_pack-19.17.2.fwbundle
sha256sum fw_pack-19.17.2.fwbundle
# 6da7908d5b9f11597710f6308b16549eabd54af5b0a3a63719f4f16b4c0c2fa6
scp fw_pack-19.17.2.fwbundle joel@tt-quietbox.local:dma-review/fw/

# machine under test, stack as posted loaded
sudo rmmod tenstorrent; sudo insmod stack/tenstorrent.ko
uvx tt-flash@latest --no-color --no-tty flash --force fw/fw_pack-19.17.2.fwbundle
```

Without `--force` tt-flash skips every card ("ROM does not need to be
updated", since 19.17.99 > 19.17.2). `--force` is enough for this minor
downgrade.

Results with the stack as posted on 19.17.2:

- The tt-flash reset drops each link: DPC containment (`SDES`), then
  `tenstorrent ...: AER: can't recover (no error_detected callback)`,
  then `AER: device recovery failed` on the root ports. The devices come
  back and the driver re-initialises. This happens on main as well; the
  driver has no AER handlers. Not caused by the stack.
- Telemetry tag 79 reads 0. The stack prints nothing about DMA (no
  "unavailable" line) and `DMA_WRITE` fails with `EOPNOTSUPP`. Clean.
- **The nine DMA windows stay reserved.** `bh_dma_init()` sets their bits
  before the capability check. User space can allocate 192 2M windows
  (ids 0..191) against 201 (ids 0..200) with the installed 2.12.1-pre
  driver. 4G windows are unaffected (8 in both cases). Measured with
  `review/tlbcount.c`:

  ```sh
  cc -O2 -o tlbcount tlbcount.c -I.. && ./tlbcount /dev/tenstorrent/0
  ```

- After the reset with the module still bound, lspci shows
  `MSI: Enable+ Count=2/1`: the driver keeps the two vectors it allocated
  under the new firmware while the device now advertises one. More vectors
  enabled than advertised is outside the PCI spec. It was harmless here
  because DMA was off. A fresh module load gives `Count=1/1`.

Flashing back to 19.17.99 with the stack still bound: DMA comes back on
**vector 0** (`Count=1/2`, the single-vector path from step 11) and verifies.
Reloading the module restores vector 1.

```sh
uvx tt-flash@latest --no-color --no-tty flash fw/fw_pack-19.17.99.fwbundle   # no --force needed
```

### 13. Unbind, hot removal and suspend under load (stack as posted)

All with `stack/tenstorrent.ko` loaded and `dmabench -w mix -s 19584 -r 4
-n 64 -q 32` running.

| Test | How | Result |
|---|---|---|
| Unbind under load, 10 rounds, cards 0-3 in turn | `echo $BDF > /sys/bus/pci/drivers/tenstorrent/unbind` 0.1-0.9 s into the run, then `bind` | Unbind returns in about 20 ms. In-flight and later submits fail with `ENODEV`; the process keeps its fd and exits normally. No kernel messages. Verify after each rebind: 0 mismatches. |
| Hot removal under load, card 3 | `echo 1 > /sys/bus/pci/devices/$BDF/remove`, then `echo 1 > /sys/bus/pci/rescan` | Same as unbind. Card returns with DMA on vector 1 and verifies. |
| Suspend/resume under load, all four cards | `echo devices > /sys/power/pm_test; echo mem > /sys/power/state` (box uses s2idle), run detached with `systemd-run` | Driver suspend and resume callbacks run with DMA in flight. 0 errors in the four loaded runs; DMA back on vector 1; 0 mismatches after. `pm_test=devices` skips the platform power-down, so a real s2idle/S3 cycle is not covered. |

### 14. Interrupt cost of the posted stack

`CONFIG_IRQ_TIME_ACCOUNTING` is off on this kernel, so `/proc/stat` charges
hard-IRQ time to whatever task it interrupted. Use the ftrace function
profiler instead:

```sh
T=/sys/kernel/tracing
echo "irq_handler:mod:tenstorrent bh_dma_interrupt:mod:tenstorrent dma_start_locked:mod:tenstorrent" > $T/set_ftrace_filter
echo 1 > $T/function_profile_enabled
dmabench -Q -d 0,1,2,3 <shape> -t 3
echo 0 > $T/function_profile_enabled
cat $T/trace_stat/function*
```

Four cards, 3 s each. Times include the profiler's own overhead.

| Shape | GB/s | IRQs/s (all cards) | Avg `irq_handler` | Hard-IRQ CPU (all cards) |
|---|---|---|---|---|
| seq 4 KiB x64 | 43.0 | 164,000 | 3.9 µs | 0.64 CPUs |
| kv 19584 x32 | 87.7 | 144,000 | 8.9 µs | 1.27 CPUs |
| seq 1 MiB x64 | 144.6 | 8,600 | 10.0 µs | 0.09 CPUs |

- One interrupt per SQE, as designed.
- Each card's vector-1 IRQ lands on one CPU (6, 8, 11, 13 here). With kv,
  each of those CPUs spends about 32% of its time in hard-IRQ context.
- Most of the handler is starting the next chain from the interrupt:
  reprogramming up to eight 2M windows, a read-back to flush them, copying
  the list, about ten engine register writes. `dma_start_locked` is called
  twice per interrupt (once from submit, where it usually returns at once);
  the real starts cost about 3 µs with one region and 7 µs with eight.
- This revises the earlier conclusion (section 9, `report.md`). The stack's "low CPU" for one thread driving four
  cards does not count hard-IRQ time. For kv 19584 x32 it is about 1 CPU of
  submitter plus 1.3 CPUs of interrupt, against 4 CPUs for the polled ioctl
  at similar throughput.

### 15. Soak

`~/dma-review/soak.sh MINUTES` (on the machine under test) alternates a
20 s loaded run on each card (one process per card, q32, random workload,
size and descriptor count) with a 10 s verified run on all four, and logs
to `~/dma-review/logs/soak-*.log`. Run detached:

```sh
sudo systemd-run --unit=dmasoak-$(date +%s) ~/dma-review/soak.sh 60
```

Result, stack as posted, 2026-12-16 16:40-17:41 UTC: 120 rounds, 480
loaded runs with 0 errors, 120 verified runs with 0 mismatches over
569,269,745 checks. No kernel messages during the soak
(`results/quietbox/soak-20261216-164050.log`).

### 16. Blocking ioctl that sleeps on the MSI

The review build's `TENSTORRENT_IOCTL_DMA_WRITE` now also works in
`dma_mode` 0 and 1: it queues the request on the same per-chip FIFO as
io_uring and sleeps on a `struct completion`. The interrupt handler, the
timeout work, reset or removal end it in place of posting a CQE. Modes 2
and up still poll.

```sh
sudo insmod tenstorrent.ko dma_mode=0
for w in seq kv l1 scatter mix; do sudo ./dmabench -Q -I -d 0,1,2,3 -w $w -s 19584 -r 4 -n 32 -t 2 -v; done
sudo LOGDIR=../../logs sh sweep.sh mode0-ioctl -I
# N blocking processes per card:
for d in 0 1 2 3; do for i in 1 2; do sudo ./dmabench -Q -I -d $d -w kv -s 19584 -r 4 -n 32 -t 3 & done; done; wait
```

All workloads verify. With one thread per card (`results/quietbox/mode0-ioctl.tsv`)
it is 20-40% behind io_uring on small and medium shapes, because only one
request is in flight per thread and the engine idles while the thread
wakes and resubmits. It is level from 256 KiB up. A single 4 KiB write takes
10.8 µs (io_uring 14.9, polled 4.8).

Two blocking processes per card close the gap. Three or four add nothing.

| Card 0 | 1 proc | 2 procs | 4 procs | io_uring |
|---|---|---|---|---|
| kv 19584x32 | 15.3 GB/s | 22.2 | 22.5 | 24.0 |
| seq 4 KiB x64 | 8.7 | 15.5 | 15.3 | 16.1 |

| 4 cards | io_uring, 1 thread | ioctl on MSI, 2 procs/card | polled ioctl, 1 thread/card |
|---|---|---|---|
| kv 19584x32 | 88.8 GB/s, 88% CPU | 94.7 GB/s, 137% | 97.3 GB/s, 400% |
| seq 4 KiB x64 | 41.8, 100% | 64.1, 292% | 63.9, 400% |
| seq 1 MiB x64 | 144.6, 7% | 145.0, 13% | 145.4, 400% |
| scatter 64 KiB x64 | 56.5, 94% | 59.8, 214% | 68.5, 400% |

CPU is process time only; hard-IRQ time (section 14) comes on top for both
MSI columns. Every cell is one 3 s run.

## Not done yet

- Bad `x`/`y`/`noc` values and PCIe-tile destinations (expected to hang a
  chip; needs a reboot each time).
- A real platform suspend (S3 or s2idle without `pm_test`).
- Anything on x1 links.
