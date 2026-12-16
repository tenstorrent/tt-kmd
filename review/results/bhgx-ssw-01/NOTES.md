# NOTES: bhgx-ssw-01 (Blackhole Galaxy, 32 chips)

Written as the run went, in order. Times are host local time, 2026-12-16.
Measurements and observations only.

## System

| | |
|---|---|
| Host | `bhgx-ssw-01` |
| OS / kernel | Ubuntu 22.04.5 LTS, `6.8.0-138-generic` |
| CPU | 1 × AMD EPYC 9354P, 32 cores / 64 threads, 1 NUMA node |
| Memory | 6 × 96 GB DDR5 RDIMM (5600 MT/s parts, configured 4800 MT/s), slots CPU0_A/B/C/G/H/I; 566 GiB total |
| Huge pages | 128 × 1 GiB hugetlb pages reserved at session start (all free); no 2 MiB pages |
| IOMMU | AMD-Vi, on (`ivhd0`–`ivhd3`); default domain type `DMA-FQ` (translated, lazy TLB invalidation); no `iommu=` on the kernel command line |
| Kernel command line | `ro console=tty0 console=ttyS0,115200n8` |
| Driver before the session | DKMS `tenstorrent/2.11.0`, loaded, no users (`lsof /dev/tenstorrent/*` empty). Left installed and untouched. |
| Session | Run on the Galaxy itself, inside tmux over SSH (not from a second machine as the README asks; the instructions for this run allowed logging to disk here). |
| Uptime at start | 5 days |

Kernel log: `dmesg-before-session.txt` is the ring buffer as found;
`dmesg-session.log` is `sudo dmesg -wT` appended for the whole session
(restarted after any reboot, each start marked `==== capture started`).

## Devices as found (stock driver 2.11.0, before flashing)

All 32 are `galaxy-blackhole`, firmware bundle **19.15.0.0**, heartbeat
advancing on every chip.

| Dev | BDF | Link |
|---|---|---|
| 0–4, 6, 7 | 01–05, 07, 08 :00.0 | x1, 32 GT/s |
| 5 | 06:00.0 | x8, 32 GT/s |
| 8–12, 14, 15 | 41–45, 47, 48 :00.0 | x1, 32 GT/s |
| 13 | 46:00.0 | x8, 32 GT/s |
| 16–20, 22, 23 | c1–c5, c7, c8 :00.0 | x1, 32 GT/s |
| 21 | c6:00.0 | x8, 32 GT/s |
| 24–26, 28, 30, 31 | 81–83, 85, 87, 88 :00.0 | x1, 32 GT/s |
| **27** | **84:00.0** | **x1, 2.5 GT/s** (trained at Gen1 before anything was touched) |
| 29 | 86:00.0 | x8, 32 GT/s |

## Log

### 11:00 Setup

- Checkout: `~/dma-test/tt-kmd`, branch `joelsmith/bh-dma-review` at `43a9e2c`, clean.
- **Deviation: liburing.** Ubuntu 22.04 packages liburing 2.1 (`liburing2`
  2.1-2build1 installed, `liburing-dev` candidate 2.1); the tests and
  `dmabench` need 2.2 or newer. No system package was installed. liburing
  2.9 (tag `liburing-2.9`, github.com/axboe/liburing) was built into
  `~/dma-test/liburing` (static library only) and used with
  `PKG_CONFIG_PATH=~/dma-test/liburing/lib/pkgconfig` for `make -C test` and
  `-I ~/dma-test/liburing/include -L ~/dma-test/liburing/lib` added to the
  README's `gcc` line for `dmabench`. `dmabench` and `ttkmd_test` are
  therefore statically linked against liburing 2.9. No source was changed.
- Build (README step 1): `make`, `make -C test`, `tools/reset`, `dmabench`,
  `bhtelem`, `nocpeek` all built without errors. Module: `2.12.1-pre`, has
  the `dma_mode` parameter.
- `./bhtelem /dev/tenstorrent/0 34 36 79 59` against the stock 2.11.0 driver
  fails with `NOC_READ 0x80030434: Invalid argument`, so there is no
  harvesting or capability telemetry from before the flash.
- `tt-smi` is not installed; `ipmitool` 1.8.18 is, and `ipmitool mc info`
  answers.

### 11:02 Firmware

- `gh run download 48731094019 -R tenstorrent/tt-system-firmware -n combined-fwbundle`
  still worked. `fw_pack-19.17.99.fwbundle`, sha256
  `694a794157bffaaf75059646b14ac29feb369c4041401e49bf7f41e55cc7d2de`: matches.
  Kept at `~/dma-test/fw/`.
- Firmware before: 19.15.0.0 on all 32 chips (table above).
- 11:03 `uvx tt-flash@latest --no-color --no-tty flash ~/dma-test/fw/fw_pack-19.17.99.fwbundle`
  (tt-flash 4.2.0, no `--force` or other override flags, stock 2.11.0 driver
  loaded). Result: `FLASH SUCCESS`; all 32 verified, written, and
  `Re-initialized 32 boards after reset`. Took about 40 s (11:03:27 to
  11:04:06). Log with the
  progress redraws stripped: `flash.log`.
  - tt-flash accepted the bundle without complaint. As on the quietbox it
    rewrote the boot-critical images `cmfw`, `safeimg` and `failover` on every
    chip ("described differently by the firmware bundle than by the chip").
  - tt-flash warning: `This Galaxy is on BMC < v0.05.22, so reset without
    PCIe retimer (op_mode 0x3) is not supported.` (`ipmitool mc info`:
    firmware revision 0.05, aux 0x19.)
- Firmware after: **19.17.99.0 on all 32 chips**. Links as before the flash:
  27 × x1 32 GT/s, 4 × x8 32 GT/s (devs 5, 13, 21, 29), dev 27 x1 2.5 GT/s.
  Device numbers and BDFs unchanged (stock driver still loaded at this point).
- Kernel messages from the tenstorrent devices after the post-flash reset
  (stock driver): `<wrn> gddr: Skipping GDDR PHY powerdown on Galaxy` on all
  32; `<wrn> gddr: asic_location N outside gddrcal table (N rows); CA
  seed/latch disabled` on 4; `<err> i2c_target: SMBUS: command 0x1a not
  implemented` and one other SMBUS command, once each. No AER or DPC lines.

### 11:03 Side effect of the Galaxy reset: four host NVMe drives hot-removed

**Not in the README or the quietbox runbook.** The Galaxy reset tt-flash issued
(11:03:34; chip firmware uptime restarts at about 11:04:05) also dropped the PCIe links of the four
Samsung NVMe drives behind root ports `00:03.1`–`00:03.4` (09:00.0, 0a:00.0,
0b:00.0, 0c:00.0):

```
pcieport 0000:00:03.3: pciehp: Slot(4): Link Down
pcieport 0000:00:03.4: pciehp: Slot(3): Link Down
pcieport 0000:00:03.1: pciehp: Slot(2): Link Down
XFS (nvme0n1p2): Block device removal (0x20) detected at xfs_fs_shutdown+0x26/0x40 [xfs] ... Shutting down filesystem.
pcieport 0000:00:03.2: pciehp: Slot(1): Link Down
```

All four came straight back (`Link Up`, re-probed) but one was holding
mounted file systems, and returned under a new name (`nvme0n1` → `nvme0n2`):

- `/localdev` (XFS, `nvme0n1p2`) is shut down: every access returns
  `Input/output error`. `umount /localdev` fails (`target is busy`: a
  containerd process holds `/localdev/docker/containerd/.../meta.db` open; no
  containers are running), so it could not be remounted (`XFS: Filesystem has
  duplicate UUID ... can't mount`). **Left in that state.** I did not restart
  docker/containerd. A reboot, or stopping containerd then
  `umount /localdev; mount /localdev`, should restore it.
- Swap (`nvme0n1p1`, 634 GiB, 0 B in use) now shows as
  `/dev/nvme0n1p1 (deleted)` in `/proc/swaps`; `swapoff` fails with `No such
  file or directory`. Left as is.
- `/etc/docker/daemon.json.bak-localdev-ioerror` already existed on this
  host, so `/localdev` I/O errors have been seen here before.
- Root (`nvme5n1`, ext4) and `/boot/efi` (`nvme4n1`) are on other ports and
  were not affected. The checkout and results are on root.

Nothing in the experiment uses `/localdev` or swap, so the run continued.
Later Galaxy resets (break-it T5) can be expected to bounce the same drives.

### 11:08 Load the review build, preflight (README step 2)

- `sudo rmmod tenstorrent; sudo insmod ../tenstorrent.ko; sleep 30`: module
  `2.12.1-pre`, `dmesg | grep -c "DMA available"` = 32, 32 device nodes,
  `MSI: Count=2/2` on every chip. DKMS 2.11.0 untouched.
- `./preflight.sh`: **passed**, exit 0. Table in `preflight.tsv`. Every chip:
  firmware 19.17.99.0, `gddr=0xff`, `cap=0x8`, `rows=none` (tag 59 absent).
- Device sets chosen by the script, unedited: `5` (first x8), `0` (first x1,
  32 GT/s), and all 32.
- **Dev 27 (84:00.0) is x1 at 2.5 GT/s** and is part of the 32-device set.
  It was at 2.5 GT/s before the flash, after it, and after the driver reload.
  The README's device sets were kept, so every 32-device figure
  includes this chip. Alone it measured 0.212 GB/s (step 3 below); no full
  sweep was run on it.
- **Harvesting differs from what the README describes.** Every chip has 13
  of 14 Tensix columns enabled (tag 34), and the cleared bit is in a
  different position per chip, not at the top:

  | Tag 34 | Cleared bit | Devs |
  |---|---|---|
  | `0x1fff` | 13 | 0, 7, 16 |
  | `0x2fff` | 12 | 6, 24 |
  | `0x37ff` | 11 | 8, 26, 31 |
  | `0x3bff` | 10 | 11, 29 |
  | `0x3dff` | 9 | 25 |
  | `0x3eff` | 8 | 23 |
  | `0x3f7f` | 7 | 3 |
  | `0x3fbf` | 6 | 1, 4, 9, 12, 13, 15, 17, 18 |
  | `0x3ff7` | 3 | 10, 22 |
  | `0x3ffb` | 2 | 2, 5, 28 |
  | `0x3ffd` | 1 | 20, 21, 27 |
  | `0x3ffe` | 0 | 14, 19, 30 |

  `dmabench` only counts the set bits (13) and addresses translated
  x = 1..7, 10..15, never x = 16. It relies on firmware's coordinate
  translation moving whichever column is harvested to the highest translated
  X (tt-isa-documentation `BlackholeA0/NoC/Coordinates.md`: "renumber tiles
  such that the harvested tiles are at particular coordinates, regardless of
  which exact tiles were harvested"). The tool was not changed. Whether that
  held is shown by the `l1` verification results below (no hang = it held).

### 11:09 Stack's own tests (README step 3)

- **Attempt 1 failed.** `(cd ../test && ./ttkmd_test) > $OUT/ttkmd_test.log`
  ran from 11:09:55 to 11:15:24 and aborted, exit 134:

  ```
  terminate called after throwing an instance of 'test_failure'
    what():  AER is disabled.
  ```

  Kept as `ttkmd_test-attempt1-aborted.log` (stdout was block-buffered and
  lost in the abort, so the log is only those lines). The check is
  `VerifyAER` in `test/config_space.cpp`: it fails if none of the four error
  reporting enables in the PCIe Device Control register are set. On this
  host that is the case for exactly one device, **dev 27 (84:00.0)**:
  `DevCtl: CorrErr- NonFatalErr- FatalErr- UnsupReq-` (`setpci CAP_EXP+8.w`
  = `5110`; other chips read `5117`, or `5157` on x8). The kernel log counted
  26 devices through the pin-pages tests before the abort, which fits devs
  0–26 passing and 27 failing in `TestConfigSpace`.
- More on dev 27, all from before this session touched anything
  (`dmesg-before-session.txt`, boot of Dec 11):

  ```
  pci 0000:80:01.4: broken device, retraining non-functional downstream link at 2.5GT/s
  pci 0000:84:00.0: 2.000 Gb/s available PCIe bandwidth, limited by 2.5 GT/s PCIe x1 link at 0000:80:01.4
  ```

  Root port `80:01.4` has `LnkCtl2: Target Link Speed: 2.5GT/s`. The chip
  itself reports `LnkCap 32GT/s x8`, `LnkSta 2.5GT/s x1`.
- The kernel reports `_OSC: platform does not support [SHPCHotplug AER LTR
  DPC]` on all four host bridges, so the OS does not own AER or DPC on this
  machine. No AER/DPC lines can be expected in the kernel log whatever
  happens.
- **Attempt 2:** `sudo stdbuf -oL -eL ./ttkmd_test --skip-aer` (the test's
  own switch; it skips the AER check on every device, not just dev 27).
  No test source was changed.
- **Attempt 2 failed, on dev 27 again**, 11:16 to 11:21, after devs 0–26
  passed. Log: `ttkmd_test-attempt2-dev27-timeout.log`.

  ```
  Testing /dev/tenstorrent/27 @ 0000:84:00.0
  terminate called after throwing an instance of 'test_failure'
    what():  DMA_WRITE of a long request: got -110, expected 0
  ```

  Kernel log, same time:

  ```
  [11:21:33] tenstorrent 0000:84:00.0: DMA timed out (channel status 0x1)
  [11:21:37] tenstorrent 0000:84:00.0: DMA timed out (channel status 0x1)
  [11:21:41] tenstorrent 0000:84:00.0: DMA timed out (channel status 0x1)
  ```

  The test (`VerifyDmaUnpinInFlight`, `test/dma_write.cpp`) submits four
  requests of `TENSTORRENT_DMA_MAX_DESCS` descriptors of 2 MiB each. The
  driver's deadline for a request is 2000 ms + 1 ms per MiB, capped at
  10 s (`blackhole_dma.c`, `DMA_TIMEOUT_BASE_MS`). Dev 27 at 2.5 GT/s x1
  measured **0.212 GB/s** (`dmabench -d 27 -w seq -s 1048576 -n 16 -q 1 -t 2`,
  p50 79 ms for a 16 MiB request), i.e. about 5 ms per MiB.
- Dev 27 was not hung by this: heartbeat kept advancing, telemetry tag 79
  read `0x8`, no "DMA is off until the device is reset" message, and
  `dmabench -Q -v -d 27 -w kv -s 19584 -r 4 -n 32 -t 2` afterwards gave 0
  errors and `0/95808` bad/verified words. No reset was done.
- **Attempt 3, workaround:** dev 27 was unbound from the driver
  (`echo 0000:84:00.0 > /sys/bus/pci/drivers/tenstorrent/unbind`), the suite
  run with `--skip-aer` on the remaining 31 chips, and dev 27 bound again
  (`.../bind`). This is driver unbind/bind, not the sysfs `reset` file.
- **Attempt 3 failed at once** (11:22:25, exit 134), before testing any
  device: the suite enumerates by PCI ID and requires every Blackhole to be
  bound:

  ```
  what():  Can't open directory /sys/bus/pci/devices/0000:84:00.0/tenstorrent: No such file or directory
  ```

  Log: `ttkmd_test-attempt3-enumeration.log`. Dev 27 was bound again at
  11:22:23 (it had been unbound for about 40 s), came back as number 27 with
  `DMA available`, and a second `./preflight.sh` produced a `preflight.tsv`
  identical to the first.
- **Outcome for step 3: `ttkmd_test` did not complete on this machine.**
  `ttkmd_test.log` is a copy of attempt 2: with `--skip-aer`, devs 0–26
  passed every per-device test; dev 27 failed `DMA_WRITE of a long request`
  with -ETIMEDOUT; devs 28–31 and the device-pair `TestMapPeerBar` loop were
  **not run**. Finishing it would need a change to the test (skip a device,
  or a longer timeout), which was not made.
- Skipped inside the suite on every device: `No 2MB huge pages available,
  private hugetlb part of VerifyPinPagesNoPrivateFile skipped` (the host has
  only 1 GiB huge pages). The kernel logs `pin_user_pages_longterm failed`
  / `could only pin N of N pages` once per tested device; these come from
  the suite's negative pin tests on the passing devices too.

### 11:23 Verify and measure every mode (README step 4), run 1

- `./run-matrix.sh`, 11:23:03 to 11:44:25, exit 0, device sets `5`, `0`, all
  32. Every mode's verification passed (`verify.log`: 28 runs on dev 5, all
  `0/N` bad/verified, 0 errors). Seven sweeps of 57 rows each, **0 rows with
  request errors**.
- No chip hung. The `l1` and `mix` workloads ran on all 32 chips in every
  mode without a hang or error, so addressing translated x = 1..7, 10..15
  was safe for all twelve harvesting patterns present.
- Kernel log during the matrix: only firmware `<err> i2c_target: SMBUS:
  command 0xNN not implemented` lines from 05:00.0 and 46:00.0 (various
  command numbers, a few minutes apart, also seen before any DMA ran) and
  `FW log: sequence gap` beside some of them. No `DMA timed out`, AER or
  DPC lines. (`dmesg-after-matrix.txt` is the script's `tail -50` of a grep
  and contains older lines, including the dev 27 timeouts from step 3.)
- **Extra, not in the README** (11:45–11:47): `run-matrix.sh` verifies only
  on the first device set. The same four verification workloads were also
  run with `dmabench -Q -v -t 2` in every mode (0, 1, 2, 4, 5 io_uring; 2, 4
  `-I`) on dev 0 (x1), dev 27 (x1 at 2.5 GT/s) and all 32 chips together:
  84 runs in `verify-extra.log`, **0 mismatches in 149,122,306 words, 0
  request errors**.

### 11:47 Break-it round (README step 5), dev 5 (x8)

Command: `RESET_CMD="../tools/reset --galaxy" ./breakit.sh 5`. It was run
twice because the reset step of the first run failed. `breakit-attempt1.log`
is the first run (11:47:51), `breakit.log` the second (11:51:09).

| Test | Attempt 1 | Attempt 2 |
|---|---|---|
| T1: 8 processes, 32 in flight each, 3 s | 6 of 8 processes stopped after 1004–1022 `-EBUSY`; the other 2 had 0 errors. Shares 0.82 to 7.5 GB/s. | 7 of 8 stopped after 1001–1012 `-EBUSY`; 1 had 0 errors. Shares 0.90 to 18.7 GB/s. |
| T2: greedy fd vs one 4 KiB write at a time | 4 KiB writer: 26 writes/s, p50 38.5 ms. Greedy: 27.9 GB/s. (Alone, mode 0 sweep on dev 5: 78,717 writes/s, p50 12.6 µs.) | 26 writes/s, p50 38.5 ms; greedy 27.9 GB/s. |
| T3: kill -9 mid-flight × 20, then verify | Verify: 0 errors, 0/427,584 bad. | 0 errors, 0/433,920 bad. |
| T4: IRQ affinity changed 2000 times under load | 0 errors, 15.0 GB/s. | 0 errors, 18.7 GB/s. |
| T5: `tools/reset --galaxy` under load, then verify | In-flight requests failed with `-ENODEV` (1003). **The reset tool failed** (below); the verify could not open dev 5 (`PIN_PAGES: No such device`). | In-flight requests failed with `-ENODEV` (1004). Reset: `32 of 32 devices reset`. Verify after: 0 errors, 0/432,384 bad. |

(`dmabench` gives up after 1000 failed requests, which is why the `-EBUSY`
counts cluster just above 1000 and why throughput shares in T1 are uneven:
most processes stopped early.)

No kernel messages from T1–T4 in either attempt.

#### Chip hang 1: dev 7 (08:00.0) lost its link in the reset under load (attempt 1)

```
resetting 32 devices with RESET_PCIE_LINK, then USER_RESET
device 7: RESET_PCIE_LINK failed (result 1)
tools/reset.c:500: Not resetting through IPMI, since device 7 could not be prepared
```

- The load was on dev 5 only; dev 7 was idle.
- State afterwards: dev 7 `tt_heartbeat` = 4294967295, `tt_fw_bundle_ver` =
  255.255.255.255, config space all ones (`setpci -s 08:00.0 0.l` =
  `ffffffff`), link width reads x63; root port `00:02.1`: `LnkSta: Speed
  2.5GT/s, Width x1, DLActive-`. The other 31 chips had been through
  RESET_PCIE_LINK and USER_RESET with no IPMI reset following: their sysfs
  firmware attributes read empty, and `/dev/tenstorrent/5` returned ENODEV.
- Kernel log for the window: nothing except `DMA available, completions on
  vector 1` from the 31 other chips (no line at all for 08:00.0, no AER/DPC).
  Saved as `dmesg-after-breakit-reset.txt`.
- Recovery 1, `sudo ../tools/reset --galaxy` (11:49:10): **failed** the same
  way (`device 7: RESET_PCIE_LINK failed (result 1)`, no IPMI reset).
  `recovery-1-reset-galaxy.log`.
- Recovery 2, `uvx --python 3.12 tt-smi@latest -glx_reset` (11:49:26):
  **worked.** It warned `Secondary bus reset not completed for device
  /dev/tenstorrent/7. Continuing...`, issued the IPMI reset anyway (op mode
  0x3 refused by this BMC, fell back to 0x0), and re-initialized 32 boards.
  `recovery-2-tt-smi-glx_reset.log`. No reboot was needed.
- After recovery: 32 × `DMA available`, same device numbers and BDFs, a
  fresh `preflight.sh` (to a scratch directory) identical to
  `preflight.tsv`, and `dmabench -v` on devs 5 and 7: 0 errors, 0 bad words.
  The review module stayed loaded throughout.
- The four host NVMe drives dropped and returned again with this reset, as
  at the flash.

Then, before repeating the round, `sudo ../tools/reset --galaxy` with **no
load** (11:50:34): `32 of 32 devices reset`, exit 0 (`reset-galaxy-idle.log`),
preflight again identical.

#### PCIe correctable errors logged at two of the resets

Reported through the firmware-first path (`{N}[Hardware Error]` records),
all `aer_status: 0x00000001` = `RxErr`, Physical Layer, Receiver ID:

- 11:50, the idle `tools/reset --galaxy`: 3 records for `0000:83:00.0` (dev 26).
- 11:51, the reset in break-it attempt 2: 14 records for `0000:82:00.0`
  (dev 25), within 0.3 s.

None at the flash reset, the tt-smi reset, or while DMA was running. Both
chips' links are x1 32 GT/s afterwards with `CESta` clear, and preflight
after attempt 2 is identical to `preflight.tsv`.

### 11:52 Report (README step 6) and a fix to `report.py`

- `./report.py results/bhgx-ssw-01` as shipped wrote tables for "1 device"
  and "32 devices" only. The sweep logs hold two single-device sets (dev 5,
  x8, then dev 0, x1) and a row carries only the device count, so the dev 0
  rows silently replaced the dev 5 rows: **the x8 results were missing from
  the report.**
- **Tool change, committed separately:** `report.py` now tells device sets
  apart by their position in the sweep log (a repeated row starts the next
  set) and titles each table from `devsets` and `preflight.tsv`, e.g.
  `device 5 (x8 32.0 GT/s)`. Run on `results/quietbox`, the changed script
  produces byte-identical output to the unchanged one. No other script or
  tool was changed.
- `report.md` here was written by the changed script.

### 11:52 Runs 2 and 3 of step 4

- `OUT=results/bhgx-ssw-01-run2 ./run-matrix.sh` 11:52:29–12:13:51 and
  `-run3` 12:13:51–12:35:13, same `devsets`, each followed by `report.py`.
  Both exit 0: every verification passed (28 runs each, 0 bad words of
  17.6 M, 0 errors) and all 399 sweep rows in each run have 0 request errors.
- Kernel log during both: only the firmware `SMBUS: command 0xNN not
  implemented` / `FW log: sequence gap` lines (05:00.0, 06:00.0). No hang.
- **What differs between run 1 and runs 2–3:** run 1 was measured on the
  chips as they came up from the flash reset. Between run 1 and run 2 the
  chips were reset three more times (tt-smi IPMI reset, idle
  `tools/reset --galaxy`, `tools/reset --galaxy` in break-it attempt 2).
  The host was not rebooted and the module not reloaded.
- Spread of GB/s across the three runs, per cell, (max − min) / mean:
  median 0.4 %, 90th percentile 17.9 %, largest 44.6 % (399 cells).
  Runs 2 and 3 agree closely with each other; the large differences are
  run 1 against the other two, in small-descriptor rows in the
  linked-list modes (0, 4, 5), and in mode 1 on 32 devices where all three
  runs differ.

GB/s, run 1 / run 2 / run 3 (a selection; everything is in the `.tsv`
files and the three `report.md`):

Dev 5 (x8):

| Workload | 0: LL + MSI | 1: SAR/DAR + MSI | 2: SAR/DAR polled | 4: LL polled | 4: LL polled, ioctl |
|---|---|---|---|---|---|
| seq 4096 B × 64 | 8.2 / 12.7 / 12.7 | 1.0 / 1.0 / 1.0 | 1.4 / 1.3 / 1.3 | 8.0 / 12.4 / 12.4 | 8.0 / 12.4 / 12.3 |
| seq 16384 B × 64 | 16.9 / 23.6 / 23.6 | 3.7 / 3.5 / 3.5 | 4.7 / 4.6 / 4.7 | 16.8 / 23.4 / 23.4 | 16.8 / 23.3 / 23.3 |
| seq 65536 B × 64 | 26.9 / 27.0 / 26.9 | 10.4 / 10.4 / 10.3 | 12.6 / 12.7 / 12.6 | 26.9 / 26.9 / 26.9 | 26.8 / 26.8 / 26.8 |
| seq 1 MiB × 64 | 27.9 / 27.9 / 27.9 | 25.4 / 25.4 / 25.4 | 26.0 / 26.0 / 26.0 | 27.9 / 27.9 / 27.9 | 27.9 / 27.9 / 27.9 |
| kv 4352 B × 60 (run 4) | 7.5 / 10.3 / 10.3 | 1.0 / 1.0 / 1.0 | 1.3 / 1.3 / 1.3 | 7.4 / 10.3 / 10.2 | 7.4 / 10.2 / 10.2 |
| kv 19584 B × 32 (run 4) | 14.9 / 18.8 / 18.8 | 4.1 / 3.9 / 3.9 | 5.2 / 5.1 / 5.0 | 15.4 / 19.1 / 19.2 | 15.1 / 19.0 / 19.0 |
| l1 16384 B × 64 (run 1) | 7.7 / 8.4 / 8.4 | 3.0 / 3.0 / 3.0 | 3.4 / 3.5 / 3.4 | 8.1 / 9.4 / 9.4 | 8.3 / 9.4 / 9.0 |
| scatter 65536 B × 64 | 12.6 / 12.9 / 12.8 | 5.6 / 5.4 / 5.4 | 6.2 / 6.2 / 6.2 | 13.6 / 13.9 / 14.0 | 13.4 / 13.7 / 13.7 |
| mix | 25.0 / 25.4 / 25.4 | 16.4 / 16.3 / 16.3 | 17.8 / 17.8 / 17.8 | 25.1 / 25.6 / 25.5 | 25.0 / 25.5 / 25.6 |

Dev 0 (x1, 32 GT/s):

| Workload | 0: LL + MSI | 1: SAR/DAR + MSI | 2: SAR/DAR polled | 4: LL polled | 4: LL polled, ioctl |
|---|---|---|---|---|---|
| seq 4096 B × 64 | 2.4 / 3.0 / 3.0 | 0.8 / 0.8 / 0.8 | 1.0 / 1.0 / 1.0 | 2.4 / 2.9 / 2.9 | 2.4 / 2.9 / 2.9 |
| seq 16384 B × 64 | 3.2 / 3.2 / 3.2 | 1.8 / 1.8 / 1.8 | 2.0 / 2.0 / 2.0 | 3.2 / 3.2 / 3.2 | 3.2 / 3.2 / 3.2 |
| seq 65536 B × 64 | 3.3 / 3.3 / 3.3 | 2.7 / 2.7 / 2.7 | 2.8 / 2.8 / 2.8 | 3.2 / 3.2 / 3.2 | 3.2 / 3.2 / 3.2 |
| seq 1 MiB × 64 | 3.3 / 3.3 / 3.3 | 3.2 / 3.2 / 3.2 | 3.2 / 3.2 / 3.2 | 3.2 / 3.2 / 3.2 | 3.2 / 3.2 / 3.2 |
| kv 4352 B × 60 (run 4) | 2.4 / 2.9 / 2.9 | 0.8 / 0.8 / 0.8 | 1.0 / 1.0 / 1.0 | 2.3 / 2.8 / 2.8 | 2.3 / 2.8 / 2.8 |
| kv 19584 B × 32 (run 4) | 3.1 / 3.1 / 3.1 | 1.9 / 1.9 / 1.9 | 2.1 / 2.1 / 2.1 | 3.1 / 3.1 / 3.1 | 3.1 / 3.1 / 3.1 |
| l1 16384 B × 64 (run 1) | 2.6 / 2.6 / 2.6 | 1.7 / 1.7 / 1.7 | 1.8 / 1.8 / 1.8 | 2.6 / 2.6 / 2.6 | 2.6 / 2.6 / 2.6 |
| scatter 65536 B × 64 | 2.8 / 2.8 / 2.8 | 2.2 / 2.2 / 2.2 | 2.3 / 2.3 / 2.3 | 2.8 / 2.8 / 2.8 | 2.8 / 2.8 / 2.8 |

All 32 chips (mode 0, 1, 2, 4 io_uring: one thread; ioctl: 32 threads):

| Workload | 0: LL + MSI | 1: SAR/DAR + MSI | 2: SAR/DAR polled | 4: LL polled | 4: LL polled, ioctl |
|---|---|---|---|---|---|
| seq 4096 B × 64 | 49.7 / 49.0 / 49.3 | 24.1 / 18.8 / 24.4 | 0.9 / 0.9 / 0.9 | 2.0 / 2.2 / 2.2 | 104.1 / 129.1 / 129.1 |
| seq 16384 B × 64 | 159.9 / 178.2 / 177.7 | 62.9 / 58.9 / 62.8 | 1.7 / 1.7 / 1.7 | 2.4 / 2.4 / 2.4 | 158.7 / 176.9 / 177.0 |
| seq 65536 B × 64 | 188.4 / 188.9 / 188.5 | 112.0 / 112.1 / 112.1 | 2.2 / 2.2 / 2.2 | 2.4 / 2.4 / 2.4 | 191.3 / 191.7 / 191.6 |
| seq 1 MiB × 64 | 182.4 / 182.3 / 182.8 | 172.8 / 173.3 / 173.0 | 2.4 / 2.4 / 2.4 | 2.4 / 2.4 / 2.4 | 193.5 / 193.7 / 193.2 |
| kv 4352 B × 60 (run 4) | 39.5 / 40.8 / 40.6 | 16.2 / 24.9 / 25.3 | 0.8 / 0.8 / 0.8 | 1.9 / 2.2 / 2.2 | 99.1 / 119.6 / 119.8 |
| kv 19584 B × 32 (run 4) | 123.5 / 124.7 / 123.4 | 67.3 / 66.8 / 64.9 | 1.7 / 1.7 / 1.7 | 2.3 / 2.3 / 2.3 | 148.4 / 160.5 / 160.1 |
| l1 16384 B × 64 (run 1) | 31.9 / 34.9 / 32.4 | 30.3 / 32.0 / 26.9 | 1.4 / 1.4 / 1.4 | 2.0 / 2.0 / 2.0 | 108.0 / 110.6 / 110.7 |
| scatter 65536 B × 64 | 64.3 / 62.0 / 63.8 | 60.6 / 79.1 / 51.9 | 1.8 / 1.8 / 1.8 | 2.2 / 2.2 / 2.2 | 134.0 / 134.9 / 135.1 |
| mix | 182.5 / 183.8 / 183.2 | 143.6 / 142.8 / 142.7 | 2.3 / 2.3 / 2.3 | 2.4 / 2.4 / 2.4 | 185.1 / 186.6 / 186.5 |
| one 4 KiB write at a time | 0.8 / 0.9 / 0.9 | 0.8 / 0.8 / 0.8 | 0.6 / 0.6 / 0.6 | 0.5 / 0.5 / 0.5 | 19.1 / 18.9 / 18.8 |

Thread CPU on 32 devices, run 1 (`report.md`): mode 0 one thread at 7–100 %
depending on the workload (100 % on seq 4 KiB, both kv run-4 shapes, l1
4 KiB and 16 KiB, scatter, and the single-write rows); mode 4 with `-I`
3154–3196 % summed over 32 threads on every row.

The 32-device set includes dev 27 on its 2.5 GT/s link in every figure.

## Skipped or incomplete

- `ttkmd_test`: incomplete (devs 0–26 pass with `--skip-aer`, dev 27 fails
  on the long-request timeout, devs 28–31 and the peer-BAR tests not run).
- Mode 3 was not swept: `run-matrix.sh` does not include it.
- No "stack build as posted" (`c245942`) column: the README steps only load
  the review build.
- Kernel log on a second machine: not done; logged to disk on the Galaxy.
- Interrupt-handler CPU in modes 0 and 1: not measured (as the README says).
- No full sweep on dev 27 alone.

## State left behind (12:40)

- Firmware 19.17.99.0 on all 32 chips. Not rolled back.
- Review build `2.12.1-pre` loaded by `insmod`, `dma_mode` = 0. DKMS
  2.11.0 install untouched; a reboot or `rmmod tenstorrent; modprobe
  tenstorrent` brings it back.
- All 32 chips answering; a final `preflight.sh` (scratch directory) is
  identical to `preflight.tsv`. Dev 27 still x1 at 2.5 GT/s.
- **`/localdev` is still shut down and swap is still orphaned** (see 11:03).
  The host was not rebooted during the session.
- Outside the checkout: `~/dma-test/fw/` (bundle), `~/dma-test/liburing/`
  (liburing 2.9 static build), `~/dma-test/logs/` (raw flash log).
- Chips were reset five times in the session: tt-flash (11:03), the failed
  partial reset (11:48, no IPMI), tt-smi (11:49), `tools/reset --galaxy`
  idle (11:50) and under load (11:51).
