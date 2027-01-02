#!/bin/sh
# Merged driver: load without starting, start on first use, power off when idle, start again.
# 10-idle.sh up | once | cycles N | use | state
B=/run/codex-tpu-sustained; cd $B || exit 1
T=/sys/bus/platform/devices/36500000.buenos/power S=/sys/bus/platform/devices/36200000.iommu/power
bad() { dmesg | sed -n '/IDLE_TEST_BEGIN/,$ p' | grep -E 'marked dead|GSA .*(fail|time)|SMMU unsafe|Failed to reset SMMU|SError|BUG:|WARNING:|Oops|fault|GERROR 0x[1-9]|TPU start failed|power-up failed'; }
chk() { if bad; then echo "STOP: $1"; exit 1; fi; }
state() { insmod modules/tpu-power.ko stage=0; r=$(dmesg | grep 'at the start: state' | tail -1 | sed 's/.*at the start/chip/'); rmmod tpu_power; echo "$r | tpu=$(cat $T/runtime_status) smmu=$(cat $S/runtime_status) smmu-control=$(cat $S/control)"; }
guard() { rm -f guard.state; ./thermal-guard --live --state $B/guard.state --duration-ms $1 > ti.log 2>&1 & gp=$!; for i in $(seq 30); do [ -f guard.state ] && break; sleep .1; done; read st x t < guard.state; [ "$st" = OK ] || { echo GUARD; exit 1; }; }
unguard() { kill $gp; wait $gp; tail -1 ti.log | cut -c1-200; rm -f guard.state; }
job() { ./tpu-sustained --drm-accel --mode sustained --duration-ms $1 --model model.dgc0 --guard-state $B/guard.state > ji.log 2>&1; rc=$?; [ $rc = 0 ] || { echo "job rc=$rc"; tail -3 ji.log; bad; exit 1; }; }
n() { dmesg | sed -n '/IDLE_TEST_BEGIN/,$ p' | grep -c "$1"; }
case $1 in
up) sed '/^echo CODEX_SUSTAINED_FIRMWARE_START/,$ d' 01-start.sh > 01a.sh; sh 01a.sh > 01a.log 2>&1 || { tail -5 01a.log; exit 1; }; echo "prep ok"
 echo auto > $S/control; printf %s $B/fw > /sys/module/firmware_class/parameters/path
 echo IDLE_TEST_BEGIN > /dev/kmsg; sleep 1; state; insmod core.ko || exit 1; sleep 3; echo "started lines after load: $(n 'TPU started')"; state; chk load;;
once) ./hold 0 || { bad; exit 1; }; state; sleep 4; state; dmesg | sed -n '/IDLE_TEST_BEGIN/,$ p' | tail -14 | cut -c1-170; chk once;;
cycles) i=0; while [ $i -lt $2 ]; do i=$((i+1)); ./hold 0 > h.$i || { cat h.$i; bad; exit 1; }; for w in $(seq 40); do [ "$(cat $T/runtime_status)" = suspended ] && [ "$(cat $S/runtime_status)" = suspended ] && break; sleep .1; done; chk "cycle $i"; done
 sed -n 's/first use \([0-9.]*\) ms.*/\1/p' h.* | sort -n | sed -n '1p;$p' | tr '\n' ' '; echo "ms fastest and slowest first use; cycles $i: started=$(n 'TPU started') stopped=$(n 'TPU stopped')"; rm -f h.*; state;;
work) ./hold $2 > h.w & hp=$!; sleep 1; guard $(($2*1000-1000)); x=$(n 'TPU started'); job $(($2*1000-4000)); tail -1 ji.log | cut -c1-300; echo "extra starts during work: $(($(n 'TPU started')-x))"; unguard; wait $hp; cat h.w; sleep 4; state; chk work;;
rec) for k in 1 2; do ./recover; done; sleep 4; state; ./hold 0; sleep 4; state; dmesg | sed -n '/IDLE_TEST_BEGIN/,$ p' | grep "VII rec" | cut -c1-120 | sort -k2 | uniq -c -f2; chk rec;;
int) i=0 c=0; a=$(n 'TPU started'); while [ $i -lt 60 ]; do i=$((i+1)); timeout -s INT 0.0$((i%3))$((i%10)) ./hold 1 >/dev/null 2>&1; r=$?; [ $r = 124 ] || [ $r = 130 ] && c=$((c+1)); [ $((i%6)) = 0 ] && sleep 2.6; chk "int $i"; [ "$(cat /sys/module/tensor_tpu/refcnt)" = 0 ] || { echo "refs left"; exit 1; }; done; ./hold 0; sleep 4; echo "interrupted $c of $i, starts $(($(n 'TPU started')-a))"; state;;
mod) for k in 1 2 3; do rmmod tensor_tpu || exit 1; state; insmod core.ko || exit 1; ./hold 0; rmmod tensor_tpu || exit 1; state; insmod core.ko; chk "mod $k"; done; ./hold 0; sleep 4; state; for d in 36310000 36310300; do for q in /sys/bus/platform/devices/$d*; do echo "$q $(cat $q/power/runtime_status)"; done; done;;
state) state;;
esac
