# Sysfs Device Attributes

This document describes the sysfs attributes exposed by the Tenstorrent
Kernel-Mode Driver (tt-kmd) for monitoring and interacting with Tenstorrent
hardware.

## Accessing Device Attributes

Tenstorrent devices expose attributes through the sysfs filesystem. The primary
and most straightforward way to access these is via the class device path:

* `/sys/class/tenstorrent/tenstorrent!<N>/`

Where `tenstorrent!<N>` corresponds to the specific logical Tenstorrent device
instance (e.g., `tenstorrent!0` for the device that appears as
`/dev/tenstorrent/0`). The exclamation mark `!` is part of the directory name.

These attributes are also accessible via a path linked to the underlying PCI
device structure:

* `/sys/bus/pci/devices/<YYYY:XX:ZZ.Z>/tenstorrent/tenstorrent!<N>/`

Where `<YYYY:XX:ZZ.Z>` is the PCI domain, bus, slot, and function of the
Tenstorrent device.

**Note on Shell Interaction**: When navigating to these directories in a shell,
the exclamation mark `!` may need to be escaped (e.g. `cd tenstorrent\!0/`) or
quoted (e.g. `cd 'tenstorrent!0/'`) depending on your shell, as `!` is often a
special character for history expansion.

---

## Telemetry Attributes

Telemetry attributes expose data provided by the on-chip ARC firmware. These
attributes are read directly from the device's telemetry region and provide
information about clock speeds, firmware versions, device identity, and health.

**Location**: These attributes are found directly within each Tenstorrent
device's sysfs entry (not in a subdirectory).

**Primary Path Structure**:
`/sys/class/tenstorrent/tenstorrent!<N>/tt_*`

### Availability

Not all attributes are available on all devices or firmware versions. Attributes
will only appear in sysfs if the firmware reports the corresponding telemetry
tag. If an attribute is missing, the firmware on that device does not support
it.

### Available Attributes

Unless noted otherwise an attribute holds a single decimal number.

#### Identity

| sysfs Filename     | Description                                                      | Device Support |
|--------------------|------------------------------------------------------------------|----------------|
| `tt_serial`        | Board serial number (hex)                                        | BH, WH         |
| `tt_card_type`     | Card type identifier (e.g., "p150a", "n150")                     | BH, WH         |
| `tt_asic_id`       | ASIC identifier (hex)                                            | BH, WH         |
| `tt_asic_location` | Position of this ASIC on a multi-ASIC board                      | BH             |

#### Firmware

| sysfs Filename        | Description                                                   | Device Support |
|-----------------------|---------------------------------------------------------------|----------------|
| `tt_fw_bundle_ver`    | Firmware bundle version                                       | BH, WH         |
| `tt_m3app_fw_ver`     | M3 (board management) application firmware version            | BH, WH         |
| `tt_m3bl_fw_ver`      | M3 (board management) bootloader firmware version             | BH, WH         |
| `tt_arc_fw_ver`       | ARC firmware version                                          | BH, WH         |
| `tt_eth_fw_ver`       | Ethernet firmware version                                     | BH, WH         |
| `tt_gddr_fw_ver`      | GDDR training firmware version                                | BH             |
| `tt_ttflash_ver`      | tt-flash version                                              | WH             |
| `tt_fw_capabilities`  | Optional features the firmware supports (space-separated names) | BH           |
| `tt_fw_active_config` | Optional features currently enabled (space-separated names)   | BH             |
| `tt_heartbeat`        | Firmware heartbeat counter (changing = alive)                 | BH, WH         |

Feature names are `kernel_nops_at_aiclk_fmin`, `gddr_therm_trip`,
`extended_board_id`, `hdma_host_channel_1` and `device_events`. A feature this
driver has no name for is shown as `bit<N>`.

#### Clocks

| sysfs Filename                    | Description                                       | Device Support |
|-----------------------------------|---------------------------------------------------|----------------|
| `tt_aiclk`                        | Current AI clock frequency in MHz                 | BH, WH         |
| `tt_axiclk`                       | Current AXI clock frequency in MHz                | BH, WH         |
| `tt_arcclk`                       | Current ARC clock frequency in MHz                | BH, WH         |
| `tt_l2cpuclk0` ... `tt_l2cpuclk3` | Current L2CPU clock frequencies in MHz            | BH             |

#### AI Clock Arbitration and Throttling

Blackhole firmware picks the AI clock frequency by arbitration. Minimum
arbiters each request a floor and the highest wins; maximum arbiters each
impose a ceiling and the lowest wins. The ceiling takes precedence.

| sysfs Filename        | Description                                                              | Device Support |
|-----------------------|--------------------------------------------------------------------------|----------------|
| `tt_aiclk_limit_max`  | Highest AI clock frequency the firmware will use, in MHz                 | BH             |
| `tt_host_aiclk_limit` | AI clock ceiling requested by the host, in MHz (0 = none)                | BH             |
| `tt_aiclk_arb_min`    | Effective floor and the arbiter that set it, as `<MHz> <arbiter>`        | BH             |
| `tt_aiclk_arb_max`    | Effective ceiling and the arbiter that set it, as `<MHz> <arbiter>`      | BH             |
| `tt_enabled_min_arb`  | Enabled minimum arbiters (space-separated names)                         | BH             |
| `tt_enabled_max_arb`  | Enabled maximum arbiters (space-separated names)                         | BH             |
| `tt_aiclk_ppm_info`   | Why the AI clock has its current target, as `<reason> [<arbiter>]`       | BH             |
| `tt_nop_start_count`  | Times kernel NOP throttling has started since boot                       | BH             |
| `tt_nop_on_duration`  | Time NOP throttling was active in the last telemetry interval, in ms     | BH             |

Minimum arbiters are `fmin` and `busy`. Maximum arbiters are `fmax`, `tdp`,
`fast_tdc`, `tdc`, `thm`, `board_power`, `voltage`, `gddr_thm`, `doppler_slow`,
`doppler_critical` and `host_fmax`. An arbiter this driver has no name for is
shown as `arb<N>`.

The reasons in `tt_aiclk_ppm_info` are `min_arb` and `max_arb` (followed by the
arbiter responsible), `fmin` (arbitration went below the minimum frequency),
`sweep` and `forced`.

#### Power and Cooling

Core voltage, current, power, ASIC temperature and fan RPM, with their limits,
are reported through the device's hwmon interface instead (try `sensors`).

| sysfs Filename          | Description                                                    | Device Support |
|-------------------------|----------------------------------------------------------------|----------------|
| `tt_input_power`        | Board input power in W                                         | BH             |
| `tt_board_power_limit`  | Board power limit in W                                         | BH             |
| `tt_gddr_west_io_power` | GDDR west I/O rail power in W                                  | BH             |
| `tt_gddr_east_io_power` | GDDR east I/O rail power in W                                  | BH             |
| `tt_fan_speed`          | Target fan speed in percent. Reads fail with `ENODATA` if the firmware does not control a fan | BH |
| `tt_therm_trip_count`   | ASIC shutdowns due to critical temperature (since power cycle) | BH             |

#### Enabled Tiles and Chip Configuration

The `tt_enabled_*` attributes list the tiles that are usable, that is not
harvested or disabled, as a list of ranges like `0-4,6-7`. Nothing enabled
reads as an empty line.

| sysfs Filename          | Description                                                      | Device Support |
|-------------------------|------------------------------------------------------------------|----------------|
| `tt_enabled_tensix_col` | Enabled Tensix columns                                           | BH             |
| `tt_enabled_eth`        | Enabled Ethernet tiles                                           | BH             |
| `tt_enabled_gddr`       | Enabled GDDR instances                                           | BH             |
| `tt_enabled_l2cpu`      | Enabled L2CPU clusters                                           | BH             |
| `tt_pcie_usage`         | Mode of PCIe controllers 0 and 1: `disabled`, `endpoint` or `root_port` each | BH |
| `tt_noc_translation`    | 1 if NOC coordinate translation is enabled, otherwise 0          | BH             |

#### Ethernet

Both attributes are lists of Ethernet tile numbers, in the same form as
`tt_enabled_eth`.

| sysfs Filename     | Description                                                           | Device Support |
|--------------------|-----------------------------------------------------------------------|----------------|
| `tt_eth_heartbeat` | Tiles whose firmware heartbeat advanced in the last telemetry interval | BH            |
| `tt_eth_link_up`   | Tiles whose link is up                                                | BH             |

#### GDDR

Attributes described as a list hold GDDR instance numbers, in the same form as
`tt_enabled_gddr`. Attributes described as per-instance hold 8 space-separated
numbers, for instances 0 to 7 in order; a disabled instance reads 0.

| sysfs Filename              | Description                                                   | Device Support |
|-----------------------------|---------------------------------------------------------------|----------------|
| `tt_gddr_speed`             | GDDR speed in Mbps                                            | BH             |
| `tt_gddr_training_complete` | List of instances that completed training                     | BH             |
| `tt_gddr_error`             | List of instances reporting a fatal error (e.g. training failure) | BH         |
| `tt_gddr_bist_complete`     | List of instances that completed the built-in self test       | BH             |
| `tt_gddr_bist_failed`       | List of instances that failed the built-in self test          | BH             |
| `tt_gddr_temp_top`          | Per-instance top die temperature in degrees Celsius           | BH             |
| `tt_gddr_temp_bottom`       | Per-instance bottom die temperature in degrees Celsius        | BH             |
| `tt_max_gddr_temp`          | Highest GDDR die temperature in degrees Celsius               | BH             |
| `tt_gddr_corr_rd_errs`      | Per-instance corrected read EDC error count (8 bits, wraps)   | BH             |
| `tt_gddr_corr_wr_errs`      | Per-instance corrected write EDC error count (8 bits, wraps)  | BH             |
| `tt_gddr_uncorr_rd_errs`    | List of instances that had an uncorrected read EDC error      | BH             |
| `tt_gddr_uncorr_wr_errs`    | List of instances that had an uncorrected write EDC error     | BH             |

### Example Usage

To check if firmware is alive by reading the heartbeat counter:

```bash
cat '/sys/class/tenstorrent/tenstorrent!0/tt_heartbeat'
```

To check for thermal events:

```bash
cat '/sys/class/tenstorrent/tenstorrent!0/tt_therm_trip_count'
```

To see what is limiting the AI clock, and every GDDR attribute at once:

```bash
cd '/sys/class/tenstorrent/tenstorrent!0'
cat tt_aiclk tt_aiclk_arb_max tt_aiclk_ppm_info
grep . tt_gddr_*
```

---

## PCIe Performance Counters

A set of read-only performance counters related to PCIe and NOC (Network on
Chip) activity are exposed for each supported device. These counters can be used
to monitor data movement and diagnose performance.

**Location**: These counters are found in the `pcie_perf_counters` subdirectory
within each Tenstorrent device's sysfs entry.

**Primary Path Structure**:
`/sys/class/tenstorrent/tenstorrent!<N>/pcie_perf_counters/`

**Alternative PCI-Specific Path Structure**:
`/sys/bus/pci/devices/<YYYY:XX:ZZ.Z>/tenstorrent/tenstorrent!<N>/pcie_perf_counters/`

**Path Components**:
* `<N>`: The instance number of the Tenstorrent device (e.g., `0`, `1`).
* Exclamation mark `!` is part of the `tenstorrent!<N>` directory name.
* `<YYYY:XX:ZZ.Z>`: The PCI domain, bus, slot, and function of the device.

**Full Path Example:**

`/sys/class/tenstorrent/tenstorrent!0/pcie_perf_counters/`

### General Notes:

* All counters are 32-bit unsigned integers and are cumulative, meaning they
increment from the last hardware reset.
* These counters will wrap around upon reaching their maximum 32-bit value. To
measure rates or activity over an interval, userspace tools should poll the
counters and calculate deltas, accounting for potential wraps.
* There is no software mechanism exposed via sysfs to reset the counters.
* Counters are read directly from a memory-mapped BAR segment. This is a
lightweight operation

### Available Counters:

The following performance counters are available. Each counter:
* Is an **unsigned 32-bit integer**.
* Counts events in units of 32 byte flits.
* Is available for both NOC instances

| sysfs Filename                          | Description                                                                 | Device Support |
|-----------------------------------------|-----------------------------------------------------------------------------|----------------|
| `mst_rd_data_word_received0`            | Master: Read data words received by the PCIe interface (NOC0)          | BH, WH         |
| `mst_rd_data_word_received1`            | Master: Read data words received by the PCIe interface (NOC1)          | BH, WH         |
| `mst_nonposted_wr_data_word_sent0`      | Master: Non-posted write data words sent by the PCIe interface (NOC0)  | BH, WH         |
| `mst_nonposted_wr_data_word_sent1`      | Master: Non-posted write data words sent by the PCIe interface (NOC1)  | BH, WH         |
| `mst_posted_wr_data_word_sent0`         | Master: Posted write data words sent by the PCIe interface (NOC0)      | BH, WH         |
| `mst_posted_wr_data_word_sent1`         | Master: Posted write data words sent by the PCIe interface (NOC1)      | BH, WH         |
| `slv_nonposted_wr_data_word_received0`  | Slave: Non-posted write data words received by the PCIe interface (NOC0) | BH, WH         |
| `slv_nonposted_wr_data_word_received1`  | Slave: Non-posted write data words received by the PCIe interface (NOC1) | BH, WH         |
| `slv_posted_wr_data_word_received0`     | Slave: Posted write data words received by the PCIe interface (NOC0)   | BH, WH         |
| `slv_posted_wr_data_word_received1`     | Slave: Posted write data words received by the PCIe interface (NOC1)   | BH, WH         |
| `slv_rd_data_word_sent0`                | Slave: Read data words sent by the PCIe interface (NOC0)               | BH, WH         |
| `slv_rd_data_word_sent1`                | Slave: Read data words sent by the PCIe interface (NOC1)               | BH, WH         |

### Example Usage:

To read the number of posted write data words sent by the master interface via NOC0 on device instance 0:

```bash
cat '/sys/class/tenstorrent/tenstorrent!0/pcie_perf_counters/mst_posted_wr_data_word_sent0'
```
