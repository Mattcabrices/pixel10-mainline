#!/bin/sh
# Unpack Arch Linux ARM (checked tarball) and bring its packages up to date.
set -e
R=/data/arch/root
[ -e "$R/etc/pacman.conf" ] || { mkdir -p -m 755 /data/arch/root; tar -xzpf /data/arch/dl/ArchLinuxARM-aarch64-latest.tar.gz -C /data/arch/root; }
chmod 755 /data/arch/arch-sh
/data/arch/arch-sh up
echo "unpacked: $(du -sm /data/arch/root/usr | cut -f1) MB"
