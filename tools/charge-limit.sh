#!/bin/bash
# Run on the PC (Git Bash) after each phone restart: stops charging at a level. charge-limit.sh [on [percent]|off|status]
# Needs power/charge_limit.ko, built for the running kernel. PHONE_ADDR=address for Wi-Fi, otherwise USB.
cd "$(dirname "$0")/.." || exit 1
L=${2:-60}; case "$L" in *[!0-9]*|'') echo "percent must be a number"; exit 1;; esac
S='B=/sys/class/power_supply/max77779-battery; echo "battery $(cat $B/capacity)%, $(($(cat $B/current_avg)/1000)) mA, limit $(cat /sys/module/charge_limit/parameters/limit 2>/dev/null || echo off)"'
case "${1:-status}" in
on) bash tools/phone-ssh.sh "cat > /run/charge_limit.ko; grep -q '^charge_limit ' /proc/modules && rmmod charge_limit; insmod /run/charge_limit.ko act=1 limit=$L && sleep 1; $S" < power/charge_limit.ko;;
off) bash tools/phone-ssh.sh "rmmod charge_limit; $S" </dev/null;;
status) bash tools/phone-ssh.sh "$S" </dev/null;;
*) echo "use: on [percent], off or status"; exit 1;; esac
