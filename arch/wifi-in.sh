#!/bin/bash
# Runs inside omamobile, started by "wifi take" with network rights. In its own mount space, where only the
# network part of the kernel settings is writable.
mount --bind /proc/sys/net /proc/sys/net && mount -o remount,bind,rw /proc/sys/net
/usr/bin/wpa_supplicant -u -s -O /run/wpa_supplicant & 
for i in {1..50}; do busctl --system status fi.w1.wpa_supplicant1 >/dev/null 2>&1 && break; sleep 0.1; done
/usr/bin/NetworkManager --no-daemon &
for i in {1..50}; do nmcli -t -f RUNNING general 2>/dev/null | grep -q ^running && break; sleep 0.2; done
nmcli radio wifi on
wait
