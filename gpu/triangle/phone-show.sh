#!/bin/sh
# Runs on the phone from the folder with the GPU modules, gpu-loop, gpu-tri, gpu-show and bundle/.
# Draws into memory, then into display memory without showing it, and only then on the screen.
# usage: phone-show.sh [SECONDS OF TURNING]
# After any STOPPED line: do not run it again, restart the phone.
D=$(cd "$(dirname "$0")" && pwd); cd "$D" || exit 1
stop() { echo "STOPPED: $1"; echo "gpu-show-run: STOPPED: $1" > /dev/kmsg; dmesg | tail -25; exit 1; }
mark() { echo "== $1"; echo "gpu-show-run: $1" > /dev/kmsg; }
bad() { dmesg | sed -n '/gpu-show-run: begin/,$p' | grep -iE 'fault|call trace|bus error|SError|timed? ?out|wedged|device lost|Oops|BUG:|WARNING:|HWR|gerror' | grep -viE 'faults?[ =:]*0([^x0-9]|$)|FreePVR'; }
[ "$(uname -r)" = 7.3.0-rc6-omamobile-push1-cache-f74a4a8d-g84aec9de3fe8-dirty ] || stop "wrong kernel"
sha256sum -c SHA256SUMS >/dev/null || stop "a file is damaged"
(cd bundle && sha256sum -c SHA256SUMS >/dev/null) || stop "a bundle file is damaged"
lsmod | grep -q powervr && stop "GPU driver already loaded"
grep -q ' /data ' /proc/mounts && stop "storage is connected"
pidof sway llama-server >/dev/null && stop "another program could use the GPU"
mark begin
[ "$(cat /sys/class/devfreq/gmc-freq/cur_freq)" = 3148000000 ] || stop "memory is not at 3148"
ls /sys/bus/platform/devices/34f00000.gpu >/dev/null 2>&1 && stop "GPU already switched on"
[ "$(ls /sys/class/udc/*/state | xargs cat)" = configured ] || stop "USB cable is not connected"
for m in drm_exec gpu-sched drm_gpuvm; do insmod ./$m.ko || stop "$m did not load"; done
insmod ./gpu-nodes-on.ko count=3 || stop "GPU nodes did not turn on"
dmesg | grep -q 'gpu-nodes-on: finished (0)' || stop "GPU nodes not confirmed"
echo on > /sys/bus/platform/devices/34f00000.gpu/power/control || stop "cannot hold the GPU on"
mark "loading the GPU driver"
insmod ./powervr.ko exp_hw_support=1 || stop "GPU driver did not load"
i=0; while [ $i -lt 40 ] && ! { dmesg | grep -q 'HEALTH_CHECK passed' && [ -e /dev/dri/renderD128 ]; }; do sleep 0.2; i=$((i+1)); done
dmesg | grep -q 'HEALTH_CHECK passed' || stop "GPU health check not passed"
[ -e /dev/dri/renderD128 ] || stop "no GPU device file"
sleep 0.3; for z in /sys/class/thermal/thermal_zone*; do [ "$(cat $z/type)" = gpu-thermal ] && Z=$z; done
cool() { c=$(cat $Z/temp) || { sleep 1; c=$(cat $Z/temp); } || stop "no real GPU temperature"; [ "$c" -gt 10000 ] && [ "$c" -lt 55000 ] || stop "odd GPU temperature $c"; }
cool; b=$(bad); [ -z "$b" ] || stop "problem before the calculation: $b"
export PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1
B=$D/bundle; R="$B/ld-linux-aarch64.so.1 --library-path $B"; V=$B/libvulkan_powervr_mesa.so
# The programs give up by themselves after 5 s without an answer; nothing here kills them in the middle of a job.
after() { sleep 0.5; b=$(bad); [ -z "$b" ] || stop "kernel problem after $1: $b"; cool; echo "   GPU $c, kernel log clean"; }
mark "calculation"
$R ./gpu-loop $V reuse 1000000 2 > calc.txt 2>&1; r=$?; grep -E 'summary|error' calc.txt | tail -2; [ $r = 0 ] || stop "calculation failed ($r)"; after calculation
mark "triangle in plain memory"
$R ./gpu-tri $V tri 64 1 > tri.txt 2>&1; r=$?; grep round tri.txt; [ $r = 0 ] || stop "plain triangle failed ($r)"; after triangle
step() { mark "$1"; $R ./gpu-show $V $1 $2 > $1.txt 2>&1; r=$?; grep -v 'about to' $1.txt | tail -24
	[ $r = 0 ] || { grep 'about to' $1.txt | tail -1; stop "$1 failed ($r)"; }; after $1; }
step check 0
step show ${1:-15}
echo auto > /sys/bus/platform/devices/34f00000.gpu/power/control; sleep 1
echo "GPU power: $(cat /sys/bus/platform/devices/34f00000.gpu/power/runtime_status)"; mark end
