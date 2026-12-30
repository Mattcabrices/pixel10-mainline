#!/bin/bash
# Runs a command on the phone's Linux over the USB network (stdin is passed through). Usage: KEY=... phone-ssh.sh "command"
K=$(cygpath -w "${KEY:-$HOME/.ssh/pixel10_bringup}"); cd "$(dirname "$0")"
if [ -z "$PHONE_ADDR" ]; then
I=$(powershell.exe -NoProfile -Command '(Get-NetAdapter | ? InterfaceDescription -match "UsbNcm" | ? Status -eq Up | select -First 1).ifIndex' | tr -d '\r')
A=$(powershell.exe -NoProfile -ExecutionPolicy Bypass -File phone-run.ps1 -Seconds 10 -Cmd "ip addr show usb0 | sed -n 's/.*inet6 \(fe80[^/]*\).*/\1/p'" | tr -d '\r' | grep fe80); [ -n "$A" ] || { echo "phone not reachable"; exit 4; }
PHONE_ADDR="$A%$I"; fi
[ "$1" = --addr ] && { echo "$PHONE_ADDR"; exit; }
# Over Wi-Fi the phone sometimes misses the first "who has this address?" question, so ask until it answers (up to about 15 s).
case $PHONE_ADDR in *:*) ;; *.*) for i in 1 2 3 4 5 6 7 8 9 10; do ping -n 1 -w 1500 "$PHONE_ADDR" </dev/null | grep -q TTL= && break; done;; esac
exec /c/Windows/System32/OpenSSH/ssh.exe -i "$K" -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR -o ConnectTimeout=10 $SSH_OPTS "root@$PHONE_ADDR" "$1"
