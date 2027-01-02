#!/bin/bash
# Inside Arch: trust the pinned keys, add Omarchy's and Omamobile's package sources.
set -e
OMARCHY_KEY=40DFB630FF42BCFFB047046CF0134EE680CAC571
pacman-key --init >/dev/null 2>&1; pacman-key --populate archlinuxarm >/dev/null 2>&1
cd /opt/setup; install -m644 omamobile.gpg omamobile-trusted omamobile-revoked /usr/share/pacman/keyrings/; pacman-key --populate omamobile 2>&1 | tail -3
pacman-key --keyserver hkps://keyserver.ubuntu.com --recv-keys $OMARCHY_KEY 2>&1 | tail -2; pacman-key --lsign-key $OMARCHY_KEY 2>&1 | tail -1
sed 's/@OMARCHY_CHANNEL@/stable/; s/^CheckSpace/#CheckSpace/; s/^ParallelDownloads.*/ParallelDownloads = 8/' lists/pacman.conf > /etc/pacman.conf
printf 'Server = https://pkgs.omamobile.org/stable/$arch\n' > /etc/pacman.d/omamobile-mirrorlist
pacman -Sy --noconfirm 2>&1 | tail -8
pacman -Rdd --noconfirm linux-aarch64 2>&1 | tail -2 || true
pacman -Syu --print-format '%s %n' -p 2>/dev/null | awk '{s+=$1;n++} END{print "update:",n,"packages",int(s/1048576),"MB"}'
