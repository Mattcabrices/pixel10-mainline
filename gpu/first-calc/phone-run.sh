#!/bin/sh
# Runs on the phone, from the folder holding the GPU modules, the temperature test and bundle/.
D=$(cd "$(dirname "$0")" && pwd); cd "$D" || exit 1
stop() { echo "STOPPED: $1"; echo "gpu-calc-run: STOPPED: $1" > /dev/kmsg; dmesg | tail -15; exit 1; }
mark() { echo "== $1"; echo "gpu-calc-run: $1" > /dev/kmsg; }
bad() { dmesg | sed -n '/gpu-calc-run: begin/,$p' | grep -iE 'fault|call trace|bus error|SError|timed? ?out|wedged|device lost|Oops|BUG:|WARNING:|HWR|gerror' | grep -viE 'faults?[ =:]*0([^x0-9]|$)|FreePVR'; }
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
insmod ./powervr-first-load.ko exp_hw_support=1 || stop "GPU driver did not load"
i=0; while [ $i -lt 40 ] && ! { dmesg | grep -q 'HEALTH_CHECK passed' && [ -e /dev/dri/renderD128 ]; }; do sleep 0.2; i=$((i+1)); done
dmesg | grep -q 'HEALTH_CHECK passed' || stop "GPU health check not passed"
[ -e /dev/dri/renderD128 ] || stop "no GPU device file"
insmod ./gpu-temp-test.ko gpu=1 & T=$!
i=0; while [ $i -lt 12 ] && ! dmesg | grep -q 'gpu-temp: power on.*status 0'; do sleep 0.2; i=$((i+1)); done
dmesg | grep -q 'gpu-temp: power on.*status 0' || stop "no real GPU temperature"
b=$(bad); [ -z "$b" ] || stop "problem before the calculation: $b"
export PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1
B=$D/bundle; R="$B/ld-linux-aarch64.so.1 --library-path $B $B/gpu-calc $B/libvulkan_powervr_mesa.so"
mark "setup only"
timeout 6 $R info > info.txt 2>&1; r=$?; grep -v 'about to' info.txt; [ $r = 0 ] || stop "setup failed ($r)"
sleep 0.3; b=$(bad); [ -z "$b" ] || stop "problem after setup: $b"
mark "calculation"
timeout 9 $R run > run.txt 2>&1; r=$?; grep -v 'about to' run.txt; echo "exit $r"
sleep 0.3; echo "== problems in the kernel log:"; bad; echo "(end)"
grep . /sys/class/thermal/thermal_zone*/type | grep gpu | while IFS=: read f t; do echo "$t $(cat ${f%type}temp)"; done
wait $T; echo auto > /sys/bus/platform/devices/34f00000.gpu/power/control; sleep 1
echo "GPU power: $(cat /sys/bus/platform/devices/34f00000.gpu/power/runtime_status)"; mark "end"; dmesg | grep gpu-temp | tail -5
