#!/bin/sh
# breakit.sh <dev>: abuse the linked-list + MSI path (dma_mode 0, the stack as
# posted) on one device. Run as root from the review directory.
#
# RESET_CMD is what resets the device under load. Default: the driver's reset
# tool on that device. On a Galaxy every chip resets together: use
#   RESET_CMD="../tools/reset --galaxy"
# Set RESET_CMD="" to skip the reset test.
D=${1:?device number}
OUT=${OUT:-results/$(hostname)}
P=/sys/module/tenstorrent/parameters/dma_mode
[ -w $P ] && echo 0 > $P
RESET_CMD=${RESET_CMD-"../tools/reset --asic $D"}
log="$OUT/breakit.log"; mkdir -p "$OUT"; : > "$log"
m0=$(dmesg | wc -l)
say() { echo "== $*" | tee -a "$log"; }
B="./dmabench -Q -d $D"

say "T1: 8 processes, 32 in flight each, 3 s (queue holds 128)"
for i in 1 2 3 4 5 6 7 8; do $B -w kv -s 19584 -r 4 -n 32 -q 32 -t 3 >> "$log" 2>&1 & done; wait

say "T2: greedy fd (2 MiB descriptors, 64 in flight) against one 4 KiB write at a time"
$B -w seq -s 2097152 -n 1024 -q 64 -t 4 >> "$log" 2>&1 &
sleep 0.5; $B -w seq -s 4096 -n 1 -q 1 -t 3 >> "$log" 2>&1; wait

say "T3: kill -9 mid-flight, 20 times, then verify"
for i in $(seq 1 20); do
	$B -w mix -s 19584 -r 4 -q 32 -t 5 > /dev/null 2>&1 &
	sleep 0.3; pkill -9 dmabench; wait 2> /dev/null
done
$B -w kv -s 19584 -r 4 -n 32 -t 1 -v >> "$log" 2>&1 || say "T3 VERIFY FAILED"

say "T4: IRQ affinity of every tenstorrent vector changed 2000 times under load"
$B -w kv -s 19584 -r 4 -n 32 -q 4 -t 6 >> "$log" 2>&1 &
sleep 0.5
ncpu=$(nproc)
for n in $(seq 1 2000); do
	for i in $(grep tenstorrent /proc/interrupts | cut -d: -f1); do
		echo $((n % ncpu)) > /proc/irq/$i/smp_affinity_list 2> /dev/null
	done
done
wait

if [ -n "$RESET_CMD" ]; then
	say "T5: reset under load ($RESET_CMD), then verify"
	$B -w kv -s 19584 -r 4 -n 32 -q 4 -t 8 >> "$log" 2>&1 &
	sleep 1; $RESET_CMD >> "$log" 2>&1; wait
	sleep 5
	# The device may come back under another number after a hotplug reset.
	$B -w kv -s 19584 -r 4 -n 32 -t 1 -v >> "$log" 2>&1 || say "T5 VERIFY FAILED (check the device number)"
fi

say "kernel messages during the run"
dmesg | tail -n +$((m0 + 1)) | grep -iE "tenstorrent|AER|DPC|BUG|WARN|Oops|hung" | cut -c1-200 | tee -a "$log"
