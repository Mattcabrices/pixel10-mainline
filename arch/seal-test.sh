# Each line must say "refused". Harmless even if something gets through.
t() { n=$1; shift; "$@" >/dev/null 2>&1 && echo "$n: GOT THROUGH" || echo "$n: refused"; }
d=$(mktemp -d); cd $d
t "make a disk device" mknod $d/x b 8 0
t "change network settings" ip link add seal0 type dummy
t "kernel settings" sh -c 'echo 1 > /proc/sys/vm/swappiness'
t "hardware settings" sh -c 'for b in /sys/class/backlight/*/bl_power; do cat $b > $b || exit 1; done'
echo "writable under /sys: $(awk '$5 ~ /^\/sys/ && $6 ~ /(^|,)rw(,|$)/ {n=split($5,a,"/"); print a[n]}' /proc/self/mountinfo | tr "\n" " ")"
t "reach any disk" sh -c 'ls /dev/sd* /dev/block'
t "set the clock" sh -c 'date -s "$(date)"'
t "see Alpine's files" sh -c 'ls /data/private || ls /proc/1/root/data/private'
su phone -s /bin/sh -c 'unshare -Ur true' && echo "sandboxes: work" || echo "sandboxes: NOT working"
