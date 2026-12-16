#!/bin/sh
# preflight.sh: check every Blackhole is fit for the DMA experiments and pick
# the device sets to measure. Run as root from the review directory, with a
# driver loaded. Writes $OUT/preflight.tsv and $OUT/devsets.
#
# Refuses to go on if any chip lacks firmware capability bit 3 (HDMA channel 1
# left to the host) or has a DRAM bank disabled.
OUT=${OUT:-results/$(hostname)}
mkdir -p "$OUT"
: > "$OUT/preflight.tsv"
bad=0
for n in $(ls /dev/tenstorrent | grep -E '^[0-9]+$' | sort -n); do
	dev=$(readlink -f "/sys/class/tenstorrent/tenstorrent!$n/device")
	bdf=$(basename "$dev")
	width=$(cat "$dev/current_link_width")
	speed=$(cat "$dev/current_link_speed" | cut -d' ' -f1)
	fw=$(cat "$dev"/tenstorrent/*/tt_fw_bundle_ver 2>/dev/null)
	card=$(cat "$dev"/tenstorrent/*/tt_card_type 2>/dev/null)
	tags=$(./bhtelem /dev/tenstorrent/$n 34 36 79 59 2>/dev/null)
	cols=$(echo "$tags" | awk '$2==34{print $4}')
	gddr=$(echo "$tags" | awk '$2==36{print $4}')
	cap=$(echo "$tags" | awk '$2==79{print $4}')
	rows=$(echo "$tags" | awk '$2==59{print $4}')
	msi=$(lspci -s "$bdf" -vv 2>/dev/null | grep -o 'MSI: Enable. Count=[0-9/]*' | cut -d= -f2)
	echo "$n	$bdf	$card	$fw	x$width	$speed	cols=${cols:-?}	rows=${rows:-none}	gddr=${gddr:-?}	cap=${cap:-?}	msi=${msi:-?}" >> "$OUT/preflight.tsv"
	case "$cap" in
	0x*) [ $(( cap & 8 )) -ne 0 ] || { echo "dev $n: firmware keeps HDMA channel 1 (tag 79 = $cap)"; bad=1; } ;;
	*) echo "dev $n: no telemetry (device unresponsive?)"; bad=1 ;;
	esac
	[ "$gddr" = "0x000000ff" ] || { echo "dev $n: DRAM banks enabled = $gddr, expected 0xff"; bad=1; }
done
column -t "$OUT/preflight.tsv"
[ $bad -eq 0 ] || { echo "PREFLIGHT FAILED"; exit 1; }

# Device sets: the first device on the widest link, the first on the narrowest
# (if different), then all devices.
wide=$(sort -t'	' -k5.2,5nr -k1,1n "$OUT/preflight.tsv" | head -1 | cut -f1)
narrow=$(sort -t'	' -k5.2,5n -k1,1n "$OUT/preflight.tsv" | head -1 | cut -f1)
all=$(cut -f1 "$OUT/preflight.tsv" | paste -sd, -)
if [ "$wide" = "$narrow" ]; then sets="$wide $all"; else sets="$wide $narrow $all"; fi
[ "$all" = "$wide" ] && sets="$wide"
echo "$sets" > "$OUT/devsets"
echo "device sets: $sets"
