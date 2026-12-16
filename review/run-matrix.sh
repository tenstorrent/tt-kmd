#!/bin/sh
# run-matrix.sh: verify, then measure, every engine mode of the review build.
# Run as root from the review directory after preflight.sh, with the review
# build of the driver loaded (it has the dma_mode parameter).
#
# About 3 minutes per sweep per three device sets; seven sweeps.
OUT=${OUT:-results/$(hostname)}
P=/sys/module/tenstorrent/parameters/dma_mode
[ -w $P ] || { echo "the loaded driver has no dma_mode parameter: load the review build"; exit 1; }
[ -s "$OUT/devsets" ] || { echo "run preflight.sh first"; exit 1; }
DEVSETS=$(cat "$OUT/devsets"); export DEVSETS
first=${DEVSETS%% *}
log="$OUT/verify.log"; : > "$log"

verify() {	# verify <label> [dmabench args]
	label=$1; shift
	for w in "kv -s 19584 -r 4 -n 32" "l1 -s 4096 -r 4" "scatter -s 65536" "seq -s 2097152 -n 8"; do
		if ! ./dmabench -Q -v -t 2 -d $first -w $w "$@" >> "$log" 2>&1; then
			echo "VERIFY FAILED: $label $w (see $log)"; return 1
		fi
	done
	echo "verify ok: $label"
}

sweep() {	# sweep <label> [dmabench args]
	label=$1; shift
	./dmabench -Q -t 0.2 -d $first -w seq "$@" > /dev/null 2>&1	# settle
	# sweep.sh writes ../../logs/<label>.tsv relative to here; keep ours in OUT.
	LOGDIR="$OUT" ./sweep.sh "$label" "$@" > /dev/null
	echo "sweep done: $label ($(grep -c . "$OUT/$label.tsv") rows, $(awk '$17>0' "$OUT/$label.tsv" | wc -l) with errors)"
}

for m in 0 1 2 4 5; do
	echo $m > $P
	verify "mode $m io_uring" || exit 1
	sweep "mode$m-uring"
done
for m in 2 4; do
	echo $m > $P
	verify "mode $m ioctl" -I || exit 1
	sweep "mode$m-ioctl" -I
done
echo 0 > $P
dmesg | grep -iE "tenstorrent|AER|DPC" | tail -50 > "$OUT/dmesg-after-matrix.txt"
