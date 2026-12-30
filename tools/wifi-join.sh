#!/bin/sh
# Runs on the phone: joins a WPA2 Wi-Fi network. The password is typed here, never shown,
# and never put on a command line. It stays in the phone's memory only, unless you answer yes to saving it.
# "wifi-join saved" joins without questions, with the network saved earlier. "wifi-join forget" deletes the saved network.
export PATH=$PATH:/usr/sbin:/sbin:/usr/local/bin; umask 077; W=/run/wifi; mkdir -p $W/ctrl
V=/data/private/wpa.conf; data(){ grep -q " /data " /proc/mounts; }
[ "$1" = forget ] && { rm -f $V && echo "The saved network is deleted."; exit; }
[ -e /sys/class/net/wlan0 ] || sh /usr/local/bin/wifi-on || exit 1
if [ "$1" = saved ]; then [ -s $V ] && cp $V $W/wpa.conf || { echo "No saved network."; exit 1; }; else
printf 'Wi-Fi network name: '; IFS= read -r S; [ -n "$S" ] || { echo "No name typed."; exit 1; }
trap 'stty echo 2>/dev/null' EXIT INT TERM
printf 'Password (nothing will show while you type): '; stty -echo; IFS= read -r K; stty echo; echo
n=${#K}; [ $n -ge 8 ] && [ $n -le 63 ] || { echo "The password must be 8 to 63 characters. Nothing was changed."; exit 1; }
{ echo "ctrl_interface=$W/ctrl"; echo "network={"; echo "  ssid=$(printf %s "$S" | od -An -v -tx1 | tr -d ' \n')"; echo "  scan_ssid=1"; echo "  key_mgmt=WPA-PSK WPA-PSK-SHA256"; echo "  psk=\"$K\""; echo "}"; } > $W/wpa.conf; K=
fi
[ -s $W/wpa.pid ] && kill "$(cat $W/wpa.pid)" 2>/dev/null; [ -s $W/dhcp.pid ] && kill "$(cat $W/dhcp.pid)" 2>/dev/null; sleep 1
# This build has no log-file option, so it runs detached with its output sent to a file.
setsid wpa_supplicant -i wlan0 -D nl80211 -c $W/wpa.conf > $W/wpa.log 2>&1 < /dev/null & echo $! > $W/wpa.pid
sleep 2; [ -s $W/wpa.pid ] && kill -0 "$(cat $W/wpa.pid)" 2>/dev/null || { echo "The sign-in program did not start."; exit 1; }
echo "Joining (up to 30 seconds)..."
i=0; while [ $i -lt 30 ]; do st=$(wpa_cli -p $W/ctrl -i wlan0 status 2>/dev/null | sed -n 's/^wpa_state=//p'); [ "$st" = COMPLETED ] && break
grep -q WRONG_KEY $W/wpa.log && { echo "The router refused the password."; kill "$(cat $W/wpa.pid)"; exit 1; }; sleep 1; i=$((i+1)); done
[ "$st" = COMPLETED ] || [ "$1" = saved ] || { echo "Could not join (state: ${st:-unknown}). Check the name and that the network is in range."; kill "$(cat $W/wpa.pid)"; exit 1; }
udhcpc -i wlan0 -t 8 -T 2 -b -p $W/dhcp.pid >/dev/null 2>&1
[ -s $W/heartbeat.pid ] && kill "$(cat $W/heartbeat.pid)" 2>/dev/null; [ -x /usr/local/bin/wifi-heartbeat ] && setsid /usr/local/bin/wifi-heartbeat >/dev/null 2>&1 < /dev/null &
A=$(ip -4 addr show wlan0 | sed -n 's/.*inet \([0-9.]*\).*/\1/p'); [ -n "$A" ] && echo "Connected." || echo "No connection yet, still trying in the background."
[ "$1" = saved ] || ! data || { printf 'Save this network on the phone, so it joins by itself after a restart? Anyone holding the phone could read it. (y/n): '; read -r Y; case "$Y" in y|Y|yes) mkdir -p /data/private && chmod 700 /data/private && cp $W/wpa.conf $V.new && chmod 600 $V.new && mv $V.new $V && sync && echo "Saved.";; *) echo "Not saved.";; esac; }
