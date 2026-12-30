#!/bin/sh
# Every 5 s: tells the network where this phone is, and pings the router. Works around missed messages after quiet spells.
echo $$ > /run/wifi/heartbeat.pid
while [ -e /sys/class/net/wlan0 ]; do A=$(ip -4 addr show wlan0 | sed -n "s/.*inet \([0-9.]*\).*/\1/p"); G=$(ip route | sed -n "s/^default via \([0-9.]*\) dev wlan0.*/\1/p" | head -1)
[ -n "$A" ] && arping -U -c 1 -I wlan0 $A; [ -n "$G" ] && ping -c 1 -W 2 $G; sleep 5; done >/dev/null 2>&1
