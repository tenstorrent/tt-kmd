#!/bin/bash
# soak.sh MINUTES: alternate 4-card loaded runs (q32, unverified) with verified runs.
cd /home/joel/dma-review/stack/review
L=/home/joel/dma-review/logs/soak-$(date +%Y%m%d-%H%M%S).log
end=$(( $(date +%s) + ${1:-60} * 60 ))
echo "soak start $(date) module=$(modinfo -F srcversion /sys/module/tenstorrent 2>/dev/null; cat /sys/module/tenstorrent/srcversion)" > $L
sizes=(4096 16384 19584 36864 65536 262144 1048576 2097152)
works=(seq kv l1 scatter mix)
n=0
while [ $(date +%s) -lt $end ]; do
  n=$((n+1)); w=${works[RANDOM % 5]}; s=${sizes[RANDOM % 8]}; c=$((RANDOM % 64 + 1))
  for d in 0 1 2 3; do ./dmabench -Q -d $d -w $w -s $s -r 4 -n $c -q 32 -t 20 > /tmp/soak-$d.out 2>&1 & done; wait
  for d in 0 1 2 3; do echo "round $n load dev$d $(tail -1 /tmp/soak-$d.out)" >> $L; done
  echo "round $n verify $(./dmabench -Q -d 0,1,2,3 -w $w -s $s -r 4 -n $c -t 10 -v 2>&1 | tail -1)" >> $L
done
echo "soak end $(date)" >> $L
dmesg | grep -iE "tenstorrent|DPC|AER|IO_PAGE|BUG|WARN" | tail -20 >> $L
