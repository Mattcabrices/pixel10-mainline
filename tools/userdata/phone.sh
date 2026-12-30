#!/bin/sh
# Runs on the phone. Only ever touches the partition named exactly "userdata" with the known size.
# usage: phone.sh format ERASE-USERDATA | mount | automount | umount | check | status
# automount repairs what is safe to repair (e2fsck -p, such as after a power cut) and refuses to mount if more is wrong.
SECT=462313640; LABEL=mustang-data; M=/data
die(){ echo "STOP: $*"; exit 1; }
D=; for s in /sys/class/block/sd*; do grep -qx PARTNAME=userdata $s/uevent 2>/dev/null && { [ -z "$D" ] || die "two partitions named userdata"; D=${s##*/}; }; done
[ -n "$D" ] && [ -b /dev/$D ] || die "no userdata"
[ "$(cat /sys/class/block/$D/size)" = $SECT ] || die "unexpected size"
grep -qx "PARTNAME=userdata" /sys/class/block/$D/uevent || die "name"
writable(){ for s in /sys/class/block/sd*; do n=${s##*/}; [ -e $s/partition ] || [ -b /dev/$n ] || continue; [ "$(cat $s/ro)" = 0 ] && echo $n; done; }
mounted(){ grep -q "^/dev/$D " /proc/mounts; }
errs(){ dmesg | grep -cE 'ufshcd.*([Ee]rr|abort)|google-ufshc.*([Ee]rr|abort|fail|timed out)|arm-smmu.*([Ff]ault|error)|I/O error|critical .*error|Synchronize Cache.*failed|EXT4-fs.*(error|warning)'; }
unlock(){ [ -z "$(writable)" ] || die "already writable: $(writable)"; blockdev --setrw /dev/$D; [ "$(writable)" = "$D" ] || { blockdev --setro /dev/$D; die "unexpected writable set"; }; }
lock(){ blockdev --setro /dev/$D; [ -z "$(writable)" ] || echo "WARNING: still writable: $(writable)"; }
ours(){ [ "$(dd if=/dev/$D bs=1 skip=1144 count=12 2>/dev/null)" = "$LABEL" ] || die "not our filesystem"; }
e0=$(errs); echo "userdata is $D"
case "$1" in
format) [ "$2" = ERASE-USERDATA ] || die "missing confirmation word"; mounted && die "mounted"; unlock; trap lock EXIT
  mkfs.ext4 -F -q -b 4096 -i 65536 -m 1 -L $LABEL -O has_journal,metadata_csum,64bit -E nodiscard,lazy_itable_init=0,lazy_journal_init=0 /dev/$D || die "mkfs failed"
  sync; ours; e2fsck -fn /dev/$D || die "check failed";;
check) mounted && die "mounted"; ours; e2fsck -fn /dev/$D || die "check failed";;
mount) mounted && die "already mounted"; ours; unlock; mkdir -p $M; mount -t ext4 -o rw,noatime,nodiscard,errors=remount-ro /dev/$D $M || { lock; die "mount"; }; df -h $M;;
automount) mounted && die "already mounted"; ours; unlock; e2fsck -p /dev/$D; r=$?; [ $r -le 1 ] || { lock; die "the storage check found a problem ($r), not mounted"; }
  mkdir -p $M; mount -t ext4 -o rw,noatime,nodiscard,errors=remount-ro /dev/$D $M || { lock; die "mount"; }; echo "mounted (check result $r)";;
umount) mounted || die "not mounted"; sync; umount $M || die "busy"; lock; echo "unmounted, locked";;
status) mounted && df -h $M || echo "not mounted"; echo "writable: $(writable)";;
*) die "unknown command";;
esac
e1=$(errs); echo "new storage errors: $((e1-e0))"; [ $e1 = $e0 ] || dmesg | grep -E 'ufshc|EXT4|I/O error' | tail -5
