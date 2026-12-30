#!/bin/sh
# Runs on the phone. Runs a program with fast memory and mid cores only (never the big core), and watches it.
# usage: big.sh MEM_MHZ NAME command...   MEM_MHZ is 4224 or 3148. Output: /tmp/big/NAME.out and .err
# Stops at 78 C on the chip, 42 C on the battery, or under 500 MB free RAM. Always drops the memory request.
MEM=$1; N=$2; shift 2; mkdir -p /tmp/big; D=/sys/class/devfreq; C=/sys/devices/system/cpu/cpufreq; B=/sys/class/power_supply/max77779-battery; P=
case $MEM in 4224) S=932;; 3148) S=800;; *) echo "memory must be 4224 or 3148"; exit 1;; esac
temp(){ m=0; for z in /sys/class/thermal/thermal_zone*/temp; do v=$(cat $z 2>/dev/null) || continue; case $v in ''|*[!0-9]*) continue;; esac; [ $v -gt 1000 ] && [ $v -lt 150000 ] && [ $v -gt $m ] && m=$v; done; [ $m = 0 ] && echo 999 || echo $((m/1000)); }
bad(){ dmesg | grep -cE 'MIPM vote|unknown live PF|I/O error|EXT4-fs.*(error|warning)|arm-smmu.*([Ff]ault|error)|Call trace|Out of memory|underrun'; }
rd(){ awk '$1=="pgpgin"{print int($2/1024)}' /proc/vmstat; }
# set_freq sets the speed directly. Raising min_freq and lowering it again leaves the memory at the higher speed.
mem(){ for x in gmc:$1 memss:$2; do d=$D/${x%:*}-freq; echo userspace > $d/governor; echo ${x#*:}000000 > $d/userspace/set_freq; done; sleep 1
 [ "$(cat $D/gmc-freq/cur_freq)" = ${1}000000 ] && [ "$(cat $D/memss-freq/cur_freq)" = ${2}000000 ] || { echo "memory speed did not change: $(cat $D/gmc-freq/cur_freq)"; return 1; }; }
# THROTTLE=1: hold 66-70 C by changing the speed of the five mid cores, never above KHZ (default 1862000). Called about 3 times a second.
STEPS="1267000 1401000 1536000 1670000 1785000 1862000"; TOP=${KHZ:-1862000}; [ $TOP -le 1862000 ] || TOP=1862000; now=$TOP; hot=0; cold=0; ticks=0; sum=0; chg=0
speed(){ for p in 2 5; do echo $1 > $C/policy$p/scaling_setspeed; done; }
ctl(){ ticks=$((ticks+1)); sum=$((sum+now/1000)); if [ $1 -gt 70 ]; then hot=$((hot+1)); cold=0; elif [ $1 -lt 66 ]; then cold=$((cold+1)); hot=0; else hot=0; cold=0; fi
 lo=; hi=; for sp in $STEPS; do [ $sp -lt $now ] && lo=$sp; [ $sp -gt $now ] && [ -z "$hi" ] && [ $sp -le $TOP ] && hi=$sp; done
 if [ $hot -ge 2 ] && [ -n "$lo" ]; then now=$lo; hot=0; chg=$((chg+1)); speed $now; elif [ $cold -ge 8 ] && [ -n "$hi" ]; then now=$hi; cold=0; chg=$((chg+1)); speed $now; fi; }
stop(){ trap - EXIT INT TERM HUP; [ -n "$P" ] && { kill $P; kill -CONT $P; } 2>/dev/null; mem 3148 800 && echo "memory back to 3148/800"; }
trap stop EXIT; trap 'exit 130' INT TERM HUP
b0=$(bad); t0=$(temp); [ $t0 -le 50 ] || { echo "REFUSED: $t0 C, wait for 50 C"; exit 2; }
for p in 2 5; do echo userspace > $C/policy$p/scaling_governor; echo ${KHZ:-2284000} > $C/policy$p/scaling_setspeed; done
mem $MEM $S || exit 3; echo "memory now $(($(cat $D/gmc-freq/cur_freq)/1000000))/$(($(cat $D/memss-freq/cur_freq)/1000000)), chip $t0 C"
r0=$(rd); "$@" > /tmp/big/$N.out 2> /tmp/big/$N.err < /dev/null & P=$!
mx=$t0; low=99999; use=0; n=0; s0=$(cut -d. -f1 /proc/uptime); why="finished"
while kill -0 $P 2>/dev/null; do c=$(temp); [ $c -gt $mx ] && mx=$c; f=$(awk '$1=="MemAvailable:"{print int($2/1024)}' /proc/meminfo); [ $f -lt $low ] && low=$f; u=$(awk '$1=="AnonPages:"||$1=="Mapped:"{s+=$2} END{print int(s/1024)}' /proc/meminfo); [ $u -gt $use ] && use=$u
 [ -n "$THROTTLE" ] && [ -z "$zz" ] && ctl $c
 # COOL=1 (for servers): pause the program at 73 C and continue at 62 C, instead of only stopping at 78 C.
 if [ -n "$COOL" ]; then if [ -z "$zz" ] && [ $c -ge 73 ]; then kill -STOP $P; zz=1; echo "  paused to cool, $c C"; elif [ -n "$zz" ] && [ $c -le 62 ]; then kill -CONT $P; zz=; echo "  continued, $c C"; fi; fi
 [ $c -ge 78 ] && { why="STOPPED: chip $c C"; kill $P; kill -CONT $P; break; }; b=$(cat $B/temp 2>/dev/null); [ "${b:-999}" -lt 420 ] || { why="STOPPED: battery ${b:-unreadable}"; kill $P; kill -CONT $P; break; }
 [ $f -lt 500 ] && { why="STOPPED: $f MB free"; kill $P; kill -CONT $P; break; }
 [ $((n%${EVERY:-25})) = 0 ] && echo "  $(($(cut -d. -f1 /proc/uptime)-s0))s $c C, free $f MB, read from storage $(($(rd)-r0)) MB, memory $(($(cat $D/gmc-freq/cur_freq)/1000000))${THROTTLE:+, cores $((now/1000)) MHz, average $((sum/(ticks>0?ticks:1))), $chg changes}"; n=$((n+1)); sleep 0.3; done
wait $P; r=$?; P=; echo "$why, exit $r, $(($(cut -d. -f1 /proc/uptime)-s0))s, peak $mx C, most RAM in use by the model $use MB, storage read $(($(rd)-r0)) MB, battery $(cat $B/temp) $(cat $B/capacity)%, new kernel problems $(($(bad)-b0))"
