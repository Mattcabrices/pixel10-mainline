#!/bin/bash
# First process inside. Starts the seat helper and the system message bus, then the interface as the ordinary user.
ln -sf /run/resolv.conf /etc/resolv.conf 2>/dev/null
mkdir -p /run/dbus; dbus-daemon --system --fork --nopidfile 2>/tmp/dbus.log
SEATD_VTBOUND=0 seatd -u phone -l error 2>/tmp/seatd.log & seat=$!
trap 'kill -TERM $ui 2>/dev/null; for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $ui 2>/dev/null || break; sleep 1; done; kill $seat; exit 0' TERM INT
sleep 1
setpriv --reuid 1000 --regid 1000 --init-groups env -i PATH=/usr/local/bin:/usr/bin HOME=/home/phone USER=phone LOGNAME=phone SHELL=/bin/bash LANG=C.UTF-8 \
  XDG_RUNTIME_DIR=/run/user/1000 XDG_SESSION_TYPE=wayland XDG_CURRENT_DESKTOP=Hyprland LIBSEAT_BACKEND=seatd \
  AQ_DRM_DEVICES=/dev/dri/card0 GALLIUM_DRIVER=zink PVR_I_WANT_A_BROKEN_VULKAN_DRIVER=1 VK_DRIVER_FILES=/opt/pvr/share/vulkan/icd.d/powervr_mesa_icd.aarch64.json QSG_RHI_BACKEND=opengl \
  dbus-run-session bash "$1" & ui=$!
wait $ui; echo "interface ended: $?"; kill $seat
