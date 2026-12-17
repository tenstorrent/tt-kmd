#!/bin/sh
# breakit.sh <dev>: abuse TENSTORRENT_IOCTL_DMA_WRITE on one device. Run as root from review/.
D=${1:?device number}
m0=$(dmesg | wc -l)
say() { echo "== $*"; }
B="./dmabench -Q -d $D"

say "T1: 8 processes on one device, verified, 4 s"
for i in 1 2 3 4 5 6 7 8; do $B -w kv -s 19584 -r 4 -n 32 -t 4 -v & done; wait

say "T2: greedy caller (2 MiB descriptors, 1024 per chain, x4) against one 4 KiB write at a time"
for i in 1 2 3 4; do $B -w seq -s 2097152 -n 1024 -W 64 -t 4 & done
sleep 0.5; $B -w seq -s 4096 -n 1 -t 3; wait

say "T3: kill -9 mid-flight, 20 times, then verify"
for i in $(seq 1 20); do
	for j in 1 2 3; do $B -w mix -s 19584 -r 4 -W 16 -t 5 > /dev/null 2>&1 & done
	sleep 0.3; pkill -9 dmabench; wait 2> /dev/null
done
$B -w kv -s 19584 -r 4 -n 32 -t 1 -v || say "T3 VERIFY FAILED"

say "T4: IRQ affinity of every tenstorrent vector changed 2000 times under load"
$B -w kv -s 19584 -r 4 -n 32 -t 6 &
sleep 0.5
ncpu=$(nproc)
for n in $(seq 1 2000); do
	for i in $(grep tenstorrent /proc/interrupts | cut -d: -f1); do
		echo $((n % ncpu)) > /proc/irq/$i/smp_affinity_list 2> /dev/null
	done
done
wait

say "T5: reset under load with 6 callers queued on long chains, then verify"
for i in 1 2 3 4 5 6; do $B -w seq -s 2097152 -n 1024 -W 64 -t 8 & done
sleep 1
t0=$(date +%s.%N); ../tools/reset --asic $D; echo "reset rc=$? took $(echo "$(date +%s.%N) - $t0" | bc) s"
wait
sleep 5
$B -w kv -s 19584 -r 4 -n 32 -t 1 -v || say "T5 VERIFY FAILED"

say "kernel messages during the run"
dmesg | tail -n +$((m0 + 1)) | grep -iE "tenstorrent|AER|DPC|BUG|WARN|Oops|hung" | cut -c1-200
