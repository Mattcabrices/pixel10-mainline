#!/bin/bash
# First process inside, started by "session boot". Prepares a sealed-off systemd, then becomes it.
# Everything here lives in /run (memory): the installed system itself is not changed.
#   $1 = ui | nowifi (interface, Wi-Fi stays with Alpine) | bare
set -e
if [ -z "$IN_CG" ]; then
  # Own branch of the process-group tree, so systemd never manages Alpine's programs.
  mount -t cgroup2 cgroup2 /sys/fs/cgroup
  # Empty groups left by an earlier run refuse new members; rmdir only removes empty ones.
  [ ! -d /sys/fs/cgroup/omamobile ] || find /sys/fs/cgroup/omamobile -depth -type d -exec rmdir {} \; || true
  mkdir -p /sys/fs/cgroup/omamobile
  for c in cpu memory pids; do echo +$c > /sys/fs/cgroup/cgroup.subtree_control || echo "no $c controller"; done
  echo 1 > /sys/fs/cgroup/omamobile/cgroup.procs 2>/dev/null || echo $$ > /sys/fs/cgroup/omamobile/cgroup.procs
  umount /sys/fs/cgroup; IN_CG=1 exec unshare --cgroup "$0" "$1"
fi
mount -t cgroup2 -o nosuid,nodev,noexec cgroup2 /sys/fs/cgroup
# Kernel settings are shared with Alpine: read-only.
mount --bind /proc/sys /proc/sys; mount -o remount,bind,ro /proc/sys
mount --bind /proc/sysrq-trigger /proc/sysrq-trigger; mount -o remount,bind,ro /proc/sysrq-trigger
: > /dev/console; mount --bind /dev/null /dev/console
ln -sfn /run/resolv.conf /etc/resolv.conf
U=/run/systemd/system; mkdir -p $U/multi-user.target.wants /run/systemd/journald.conf.d
# Belongs to Alpine or the kernel, or unwanted here: network, SSH, Bluetooth, firewall, clock, devices, power, other logins.
for s in systemd-networkd.service systemd-networkd.socket systemd-networkd-varlink.socket systemd-networkd-varlink-metrics.socket systemd-networkd-resolve-hook.socket systemd-networkd-wait-online.service systemd-network-generator.service \
  systemd-resolved.service systemd-resolved-varlink.socket systemd-resolved-monitor.socket systemd-timesyncd.service NetworkManager.service wpa_supplicant.service ModemManager.service sshd.service ufw.service iptables.service nftables.service bluetooth.service avahi-daemon.service avahi-daemon.socket \
  docker.service docker.socket containerd.service cups.service cups.socket systemd-udevd.service systemd-udevd-kernel.socket systemd-udevd-control.socket systemd-udevd-varlink.socket systemd-udev-trigger.service systemd-udev-settle.service \
  systemd-modules-load.service kmod-static-nodes.service systemd-sysctl.service systemd-repart.service systemd-firstboot.service systemd-storage-block.socket systemd-storage-fs.socket systemd-zram-setup@.service systemd-random-seed.service systemd-boot-random-seed.service systemd-rfkill.service systemd-rfkill.socket systemd-backlight@.service \
  systemd-binfmt.service proc-sys-fs-binfmt_misc.automount sys-kernel-debug.mount sys-kernel-tracing.mount sys-kernel-config.mount sys-fs-fuse-connections.mount dev-hugepages.mount tmp.mount alsa-restore.service alsa-state.service \
  plymouth-start.service plymouth-quit.service plymouth-quit-wait.service plymouth-read-write.service sddm.service greetd.service getty@.service console-getty.service serial-getty@.service getty.target \
  sleep.target suspend.target hibernate.target hybrid-sleep.target suspend-then-hibernate.target dm-event.socket udisks2.service neard.service geoclue.service fprintd.service omarchy-provision-hardware.service omarchy-provision-owner.service omamobile-modules-cleanup.timer man-db.timer plocate-updatedb.timer archlinux-keyring-wkd-sync.timer; do ln -sfn /dev/null "$U/$s"; done
printf '[Journal]\nStorage=persistent\nSystemMaxUse=100M\nReadKMsg=no\nAudit=no\n' > /run/systemd/journald.conf.d/trial.conf
# Powering the panel off has never been tested on this phone: ignore "off"/"on", pass everything else through.
# Covers the installed command only while this runs. dark-guard darkens the screen instead.
B=/usr/bin/omarchy-brightness-display; mkdir -p /run/trial; cp "$B" /run/trial/real
printf '#!/bin/bash\nfor a; do case "$a" in off|on) exit 0;; esac; done\nexec /run/trial/real "$@"\n' > /run/trial/standin; chmod 755 /run/trial/*
mount --bind /run/trial/standin "$B"
# The user may choose Wi-Fi networks. NetworkManager itself is started from Alpine's side, by /data/arch/wifi.
mkdir -p /run/polkit-1/rules.d
cat > /run/polkit-1/rules.d/50-trial-wifi.rules <<'C'
polkit.addRule(function(action, subject) {
  if (subject.user == "phone" && ["network-control", "enable-disable-wifi", "enable-disable-network", "wifi.scan", "settings.modify.own", "settings.modify.system"]
      .indexOf(action.id.replace("org.freedesktop.NetworkManager.", "")) >= 0) return polkit.Result.YES;
});
C
chmod 755 /run/polkit-1 /run/polkit-1/rules.d; chmod 644 /run/polkit-1/rules.d/*
# The helper that hands the screen and touchscreen to the interface.
cat > $U/trial-seat.service <<'C'
[Unit]
Description=Screen and touch access for the interface
[Service]
Environment=SEATD_VTBOUND=0
ExecStart=/usr/bin/seatd -g seat -l error
C
# The interface, as a real login of the ordinary user.
cat > $U/trial-interface.service <<'C'
[Unit]
Description=omamobile's interface
Requires=trial-seat.service
Wants=dbus.socket
After=trial-seat.service systemd-user-sessions.service systemd-logind.service dbus.service polkit.service
[Service]
User=phone
PAMName=login
WorkingDirectory=/home/phone
EnvironmentFile=/run/trial.env
# The shell looks for NetworkManager only once, when it starts. Without it the interface still comes, after 15 s.
ExecStartPre=-/opt/setup/wait-wifi.sh
# uwsm insists on a seat and console number; the login service must not see them, there is no console here.
ExecStart=/usr/bin/env XDG_SEAT=seat0 XDG_VTNR=1 /usr/bin/uwsm start -e -D Hyprland hyprland.desktop
KillMode=mixed
TimeoutStopSec=20
Restart=no
C
cat > /run/trial.env <<'C'
XDG_SESSION_TYPE=wayland
XDG_SESSION_CLASS=user
XDG_CURRENT_DESKTOP=Hyprland
LIBSEAT_BACKEND=seatd
OMARCHY_PATH=/usr/share/omarchy
AQ_DRM_DEVICES=/dev/dri/card0
GALLIUM_DRIVER=zink
PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1
VK_DRIVER_FILES=/opt/pvr/share/vulkan/icd.d/powervr_mesa_icd.aarch64.json
QSG_RHI_BACKEND=opengl
CHROMIUM_USER_FLAGS=--use-gl=angle --use-angle=gles --disable-features=Vulkan,UseSkiaGraphite --disable-gpu-rasterization --ignore-gpu-blocklist
C
# Programs the user's own systemd starts need the graphics settings too.
mkdir -p /run/environment.d; grep -vE '^XDG_|^LIBSEAT|^AQ_' /run/trial.env > /run/environment.d/90-graphics.conf
[ "$1" != ui ] || : > /run/trial/wifi
[ "$1" = bare ] || ln -sfn ../trial-interface.service $U/multi-user.target.wants/trial-interface.service
# Permissions root inside must not have, whatever it runs.
D=-net_admin,-sys_module,-mknod,-sys_rawio,-sys_boot,-sys_time,-syslog
exec env -i PATH=/usr/local/bin:/usr/bin container=omamobile LANG=C.UTF-8 setpriv --bounding-set $D --inh-caps $D \
  /usr/lib/systemd/systemd --system --unit=multi-user.target --log-target=journal --show-status=no
