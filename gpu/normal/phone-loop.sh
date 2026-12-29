#!/bin/sh
# Runs on the phone, from the folder holding the GPU modules, the temperature test and bundle/.
D=$(cd "$(dirname "$0")" && pwd); cd "$D" || exit 1
stop() { echo "STOPPED: $1"; echo "gpu-loop-run: STOPPED: $1" > /dev/kmsg; dmesg | tail -15; exit 1; }
mark() { echo "== $1"; echo "gpu-loop-run: $1" > /dev/kmsg; }
bad() { dmesg | sed -n '/gpu-loop-run: begin/,$p' | grep -iE 'fault|call trace|bus error|SError|timed? ?out|wedged|device lost|Oops|BUG:|WARNING:|HWR|gerror' | grep -viE 'faults?[ =:]*0([^x0-9]|$)|FreePVR'; }
[ "$(uname -r)" = 7.3.0-rc6-omamobile-push1-mustang-gb9417ae76052 ] || stop "wrong kernel"
sha256sum -c SHA256SUMS >/dev/null || stop "a file is damaged"
(cd bundle && sha256sum -c SHA256SUMS >/dev/null) || stop "a bundle file is damaged"
lsmod | grep -q powervr && stop "GPU driver already loaded"
mark begin
sh ./memset.sh 3148 800
for m in drm_exec gpu-sched drm_gpuvm; do insmod ./$m.ko || stop "$m did not load"; done
insmod ./gpu-nodes-on.ko count=3 || stop "GPU nodes did not turn on"
dmesg | grep -q 'gpu-nodes-on: finished (0)' || stop "GPU nodes not confirmed"
echo on > /sys/bus/platform/devices/34f00000.gpu/power/control || stop "cannot hold the GPU on"
mark "loading the GPU driver"
insmod ./powervr-normal.ko exp_hw_support=1 || stop "GPU driver did not load"
i=0; while [ $i -lt 40 ] && ! { dmesg | grep -q 'HEALTH_CHECK passed' && [ -e /dev/dri/renderD128 ]; }; do sleep 0.2; i=$((i+1)); done
dmesg | grep -q 'HEALTH_CHECK passed' || stop "GPU health check not passed"
[ -e /dev/dri/renderD128 ] || stop "no GPU device file"
sleep 0.3; for z in /sys/class/thermal/thermal_zone*; do [ "$(cat $z/type)" = gpu-thermal ] && Z=$z; done
c=$(cat $Z/temp) || stop "no real GPU temperature"; [ "$c" -gt 10000 ] && [ "$c" -lt 50000 ] || stop "odd GPU temperature $c"
b=$(bad); [ -z "$b" ] || stop "problem before the calculation: $b"
export PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1
B=$D/bundle; mem() { sync; echo 3 > /proc/sys/vm/drop_caches; sleep 0.5; echo "free kB: $(awk '/MemAvailable/{print $2}' /proc/meminfo)"; }
mem
for m in reuse churn open; do
mark "test $m"
timeout 25 $B/ld-linux-aarch64.so.1 --library-path $B ./gpu-loop $B/libvulkan_powervr_mesa.so $m 1000000 10 > $m.txt 2>&1; r=$?
grep -E 'summary|finished|error|round [0-9]' $m.txt | tail -4; [ $r = 0 ] || stop "$m failed ($r)"
sleep 0.3; b=$(bad); [ -z "$b" ] || stop "kernel problem after $m: $b"; mem
done
echo auto > /sys/bus/platform/devices/34f00000.gpu/power/control; sleep 1
echo "GPU power: $(cat /sys/bus/platform/devices/34f00000.gpu/power/runtime_status)"; mark end
