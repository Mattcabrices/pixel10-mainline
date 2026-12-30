#!/bin/bash
# Streams the phone's kernel log to a file on the PC, so the last lines survive a freeze or restart.
# Usage: PHONE_ADDR=... live-log.sh logs/NAME.txt SECONDS   (BusyBox dmesg has no -w, so this reads /dev/kmsg)
cd "$(dirname "$0")/.."; [ -n "$1" ] && [ -n "$2" ] || { echo "usage: live-log.sh FILE SECONDS"; exit 1; }
timeout "$2" bash tools/phone-ssh.sh 'exec cat /dev/kmsg' </dev/null 2>/dev/null | sed -u -E 's/'"$(hostname)"'/HOST/Ig; s/((panel0_)?serial(no)?=)[^ ]*/\1REDACTED/g' > "$1"
