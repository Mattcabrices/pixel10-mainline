#!/bin/bash
# Installs the phone-side scripts from this folder.
cd "$(dirname "$0")/.."; export MSYS_NO_PATHCONV=1
tar -C arch --owner=0 --group=0 -cf - wifi session dark-guard wifi-in.sh wait-wifi.sh inside-systemd.sh seal-test.sh | timeout 25 bash tools/phone-ssh.sh 'set -e; mkdir /tmp/new; tar -C /tmp/new -xf -; cd /tmp/new; chmod 755 *; for f in wifi session dark-guard; do cp $f /data/arch/$f.new; mv /data/arch/$f.new /data/arch/$f; done; for f in wifi-in.sh wait-wifi.sh inside-systemd.sh seal-test.sh; do cp $f /data/arch/root/opt/setup/$f.new; mv /data/arch/root/opt/setup/$f.new /data/arch/root/opt/setup/$f; done; rm -r /tmp/new; sync; echo installed'
