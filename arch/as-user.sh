# Run a command as the interface's user, inside the running session: as-user.sh 'cmd'
p=$(pgrep -u 1000 -x quickshell | head -1); [ -n "$p" ] || p=$(pgrep -u 1000 -x Hyprland | head -1)
mapfile -d '' -t e < <(tr -s '\0' < /proc/$p/environ | grep -zE '^(HYPRLAND_INSTANCE_SIGNATURE|WAYLAND_DISPLAY|DISPLAY|DBUS_SESSION_BUS_ADDRESS|XDG_[A-Z_]*|PATH|HOME|USER|LANG|OMARCHY_[A-Z]*|GALLIUM_DRIVER|PVR_[A-Z_]*|VK_DRIVER_FILES|QSG_RHI_BACKEND|GDK_SCALE)=')
exec setpriv --reuid 1000 --regid 1000 --init-groups env -i "${e[@]}" bash -c "cd ~; $*"
