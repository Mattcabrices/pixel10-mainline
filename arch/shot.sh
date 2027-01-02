#!/bin/bash
# Save what the panel shows now: shot.sh NAME
# PHONE_ADDR: the phone's address, from "tools/phone-ssh.sh --addr"; looked up if not set.
cd "$(dirname "$0")/.."; export MSYS_NO_PATHCONV=1; [ -n "$PHONE_ADDR" ] || PHONE_ADDR=$(bash tools/phone-ssh.sh --addr | tail -1); export PHONE_ADDR
timeout 25 bash tools/phone-ssh.sh '/data/arch/session shell "/opt/setup/fbdump /tmp/s.ppm >/dev/null && python3 /opt/setup/half.py < /tmp/s.ppm"' </dev/null > arch/$1.ppm && python -c "
import sys;from PIL import Image;Image.open(sys.argv[1]+'.ppm').save(sys.argv[1]+'.png')" arch/$1 && rm -f "arch/$1.ppm"
