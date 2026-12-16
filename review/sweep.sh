#!/bin/sh
# sweep.sh <label>: run the standard dmabench matrix and write logs/<label>.tsv.
# Run as root from the review directory.
label=${1:?label}
shift
out=${LOGDIR:-../../logs}/$label.tsv
B="./dmabench $*"   # extra arguments go to every run, e.g. -I
: > "$out"
run() { $B -Q -t ${SECS:-3} "$@" >> "$out" 2>&1; }
# DEVSETS: space-separated device lists, e.g. "5 0 0,1,2,3". Default: device 0, then all.
all=$(ls /dev/tenstorrent | grep -E '^[0-9]+$' | sort -n | paste -sd, -)
for devs in ${DEVSETS:-0 $all}; do
	# Bulk load: sequential fill, one bank at a time.
	for s in 4096 16384 65536 262144 1048576 2097152; do run -d $devs -w seq -s $s -n 64 -q 4; done
	# KV-cache drain shapes (tt-d-gen, from the Galaxy H2D DMA Study).
	run -d $devs -w kv -s 4352 -r 4 -n 60 -q 4
	run -d $devs -w kv -s 19584 -r 4 -n 32 -q 4
	run -d $devs -w kv -s 19584 -r 1 -n 32 -q 4
	run -d $devs -w kv -s 36864 -r 1 -n 8 -q 4
	run -d $devs -w kv -s 16384 -r 1 -n 64 -q 4
	# Program load: many Tensix L1s, a few writes each.
	run -d $devs -w l1 -s 4096 -r 4 -n 64 -q 4
	run -d $devs -w l1 -s 16384 -r 1 -n 64 -q 4
	run -d $devs -w l1 -s 65536 -r 8 -n 64 -q 4
	# Scattered small updates: nearly every write a new region.
	run -d $devs -w scatter -s 65536 -n 64 -q 4
	run -d $devs -w mix -s 19584 -r 4 -n 64 -q 4
	# One small write at a time: latency.
	for s in 4096 16384 1048576; do run -d $devs -w seq -s $s -n 1 -q 1; done
done
cat "$out"
