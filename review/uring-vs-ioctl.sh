#!/bin/bash
# uring-vs-ioctl.sh: compare io_uring and blocking-ioctl submission over the
# same interrupt-driven engine path (dma_mode 0), plus the polled ioctl
# (dma_mode 4) as a reference. Run as root from the review directory with the
# review build loaded.
#
# Env:
#   DEVS     space-separated device numbers to use (required; leave out bad chips)
#   SECS     seconds per run (default 3)
#   OUT      output TSV (default ../../logs/uring-vs-ioctl-<time>.tsv)
#   CONFIGS  which configurations to run (default all, see below)
#   IRQPROF  1 = also profile the interrupt handler with ftrace (default 0;
#            adds overhead, so its runs are separate and marked)
#
# Configurations (name: submission, dma_mode, processes):
#   uring1     io_uring, mode 0, one process for all DEVS (q4 per device)
#   uringN     io_uring, mode 0, one process per device (q4)
#   ioctl1     blocking ioctl on MSI, mode 0, one process per device
#   ioctl2     blocking ioctl on MSI, mode 0, two processes per device
#   poll1      polled ioctl, mode 4, one process per device
#
# Each row: config shape ndev nproc | GB/s, summed process CPU %, system busy
# CPUs (from /proc/stat; does not count hard-IRQ time on idle CPUs), errors,
# hard-IRQ CPUs (IRQPROF only).
set -u
: "${DEVS:?set DEVS}"
SECS=${SECS:-3}
OUT=${OUT:-../../logs/uring-vs-ioctl-$(date +%Y%m%d-%H%M%S).tsv}
CONFIGS=${CONFIGS:-"uring1 uringN ioctl1 ioctl2 poll1"}
IRQPROF=${IRQPROF:-0}
T=/sys/kernel/tracing
ndev=$(echo $DEVS | wc -w)
devlist=$(echo $DEVS | tr ' ' ',')
tmp=$(mktemp -d)

SHAPES=(
	"seq4k    -w seq -s 4096 -n 64"
	"seq16k   -w seq -s 16384 -n 64"
	"seq64k   -w seq -s 65536 -n 64"
	"seq1m    -w seq -s 1048576 -n 64"
	"kv4352   -w kv -s 4352 -r 4 -n 60"
	"kv19584  -w kv -s 19584 -r 4 -n 32"
	"l1-16k   -w l1 -s 16384 -r 1 -n 64"
	"scatter  -w scatter -s 65536 -n 64"
	"single4k -w seq -s 4096 -n 1 -q 1"
)

set_mode() {
	echo "$1" > /sys/module/tenstorrent/parameters/dma_mode
}

busy() { awk '/^cpu /{print $5+$6, $2+$3+$4+$5+$6+$7+$8+$9}' /proc/stat; }

prof_on() {
	echo "irq_handler:mod:tenstorrent" > $T/set_ftrace_filter
	echo 0 > $T/function_profile_enabled
	echo 1 > $T/function_profile_enabled
}
prof_off() {
	echo 0 > $T/function_profile_enabled
	cat $T/trace_stat/function* | awk -v s=$SECS '/irq_handler/{t+=$3} END{printf "%.2f", t/1e6/s}'
	echo > $T/set_ftrace_filter
}

# run CONFIG SHAPE-ARGS...: launches the processes, waits, prints the summary fields
run() {
	local cfg=$1; shift
	local n=0 i d
	rm -f $tmp/*.out
	case $cfg in
	uring1) ./dmabench -Q -d $devlist "$@" -t $SECS > $tmp/0.out 2>&1 & n=1 ;;
	uringN) for d in $DEVS; do ./dmabench -Q -d $d "$@" -t $SECS > $tmp/$d.out 2>&1 & n=$((n+1)); done ;;
	ioctl1|poll1) for d in $DEVS; do ./dmabench -Q -I -d $d "$@" -t $SECS > $tmp/$d.out 2>&1 & n=$((n+1)); done ;;
	ioctl2) for d in $DEVS; do for i in 1 2; do ./dmabench -Q -I -d $d "$@" -t $SECS > $tmp/$d-$i.out 2>&1 & n=$((n+1)); done; done ;;
	esac
	wait
	echo $n
}

summ() {
	# GB/s, summed process CPU %, errors
	cat $tmp/*.out | awk -F'|' 'NF>1{split($2,a," "); g+=a[1]; c+=a[6]; e+=a[9]} END{printf "%.1f %d %d", g, c, e}'
}

echo -e "config\tshape\tndev\tnproc\tGB/s\tproc_cpu%\tsys_busy_cpus\terrors\tirq_cpus" > $OUT
for cfg in $CONFIGS; do
	case $cfg in poll1) set_mode 4 ;; *) set_mode 0 ;; esac
	for sh in "${SHAPES[@]}"; do
		name=${sh%% *}; args=${sh#* }
		set -- $(busy); i0=$1; t0=$2
		nproc=$(run $cfg $args)
		set -- $(busy); i1=$1; t1=$2
		sysb=$(awk -v i=$((i1-i0)) -v t=$((t1-t0)) -v c=$(nproc) 'BEGIN{printf "%.2f", (t-i)/t*c}')
		set -- $(summ)
		line="$cfg\t$name\t$ndev\t$nproc\t$1\t$2\t$sysb\t$3\t-"
		echo -e "$line" | tee -a $OUT
		if [ "$IRQPROF" = 1 ] && [ $cfg != poll1 ]; then
			prof_on; run $cfg $args > /dev/null; irq=$(prof_off)
			set -- $(summ)
			echo -e "$cfg+prof\t$name\t$ndev\t$nproc\t$1\t$2\t-\t$3\t$irq" | tee -a $OUT
		fi
	done
done
set_mode 0
rm -rf $tmp
