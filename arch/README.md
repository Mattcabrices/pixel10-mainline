# omamobile on the phone (2 January 2027)

A complete Arch Linux ARM system in `/data/arch/root`, separate from the Alpine system in `/data/private/os`.
Nothing was flashed. Alpine still starts by itself at power-on.

## Use
- On the phone: `/data/arch/session omamobile` switches to it, `/data/arch/session alpine` switches back. Restarting the phone also returns to Alpine.
- `session shell 'cmd'` runs a command inside; `session stop` ends it in order.
- PIN: `arch/set-pin.sh` on the PC.
- `/data/arch/arch-sh run 'cmd'` runs a command in Arch as root (installing packages). `down` disconnects it, needed before `/data` is disconnected.
- On the PC: `bash arch/shot.sh NAME` saves what the panel shows.

## Where it came from
- Arch Linux ARM root file, signature checked against builder key 68B3537F39A313B3E574D06777193F152BDBE6A6.
- Packages: pkgs.omamobile.org, pkgs.omarchy.org, Arch Linux ARM; signatures required by pacman.
- Graphics driver: Mesa PowerVR (036c26c8 + our linear-filter change), compiled on the phone into `/opt/pvr`.
- Hyprland is Arch's 0.57.2, not omamobile's patched 0.57.0: theirs needs an older hyprgraphics than Arch now ships.

## Results
- OpenGL ES (zink on our Vulkan driver): 2.5 ms per full-screen picture, processor 18 ms; 7/7 checked pixels right.
- Hyprland + omamobile's shell, home screen, touch keyboard, terminal: run. Scrolling text 49 pictures/s (Hyprland sets 60 Hz).
- At rest: 0 pictures, about 0 % processor. Memory: Hyprland 241 MB, shell 781 MB.

## systemd (2 January 2027, 01:30)
Runs as the first process of its own space (`inside-systemd.sh`), started by hand. State: running, 0 failed system services.
- Arch is the real root there, not a chroot, so sandboxes work (Chromium's too) and Alpine's files and the disks are out of reach.
- Root inside cannot change the network, load drivers, make device files, set the clock or write kernel/hardware settings (`seal-test.sh`, all refused).
- Blocked because Alpine or the kernel owns them: network managers (see Wi-Fi handover), SSH server, Bluetooth, firewall, clock, udev, sleep. All settings live in /run, nothing is changed in the installed system.
- Real login session, user services, PipeWire (no sound devices on purpose), lock screen: work. Unlocking is untested: needs a PIN, which the owner sets.
- `omarchy-brightness-display off/on` is replaced by a stand-in: panel power-off is untested.

## Wi-Fi handover (2 January 2027, 02:00)
`session omamobile` hands Wi-Fi to NetworkManager, `session alpine` and `session stop` give it back. By hand: `/data/arch/wifi take | give | status`.
- NetworkManager and wpa_supplicant run inside, but are started from Alpine's side (`wifi`, `wifi-in.sh`): only they have network rights. They manage wlan0 only; USB is left alone.
- Bluetooth's radio goes quiet first (`bt-test down`, no power line changes) and returns with Alpine.
- A watcher on Alpine's side gives Wi-Fi back if there is no connection within 45 s, or if either program ends later. Wi-Fi off or another network chosen in the menu is left alone.
- The shell looks for NetworkManager once, at its start, so the interface waits for it, 15 s at most.
- The saved network is converted in memory at each switch. Networks added in the menu are kept in Arch's own /etc/NetworkManager. "Forget" on the home network lasts until the next switch.
- Right after power-on the switch waits for Bluetooth to finish starting (about 90 s).
- The switch ends Alpine's `ui-start` (else volume up would start Alpine's interface on top) and `session alpine` starts it again.
- Tested: handover 7 s; menu lists networks; off/on back in 6 s; NetworkManager left out: back with Alpine 6 s after the 45 s limit; NetworkManager killed: back in 6 s; switch right after a restart.
- Not tested: typing a password for a new network, other networks, moving between networks, several hours.
- Install the phone-side scripts with `put.sh`.

## Brightness slider (2 January 2027, 02:10)
- `session` makes one hardware file writable inside, the backlight's `brightness` (group phone). `bl_power`, its neighbour, stays read-only.
- The slider's lowest step is 1 % (46 of 4637), still lit. 0 is a black screen: only `dark-guard` uses it.
- `dark-guard` follows the slider, wakes at that level, puts back anything below 1 % within about half a second, and keeps the level in /data/arch/brightness.
- Tested: real drag by injected touch events 40 % to 80 % and past the left end to 1 %; level kept through Alpine and back; timer 9 of 9 cases on fake files, and the real one: dark after 181 s, panel still powered. Not tested: how 1 % looks to a person, a real finger.

## Known problems
- Chromium draws garbled toolbar icons if the chip draws them itself (bug in the open driver, not looked into). Worked around in `~/.config/chromium-flags.conf`.
- Fixed: Alpine's start script looked up its own process numbers among the phone's (/proc of the outer system), so it could end right after starting, also at power-on. launch.sh now mounts its own /proc. 3 of 3 switches and one restart passed, all on the graphics chip.  That script is not in this repository yet.
- Bluetooth is quiet while omamobile has Wi-Fi: switching Wi-Fi off in the menu puts the shared chip to sleep, untested with Bluetooth on.
- flatpak's document portal fails: no FUSE.
- Hyprland reads the display as 60 Hz although the panel runs at 120.
- omamobile's package for this model is not installed: it controls charging and heat limits and needs a review first.
- `arch-sh` (installing packages) still sees the full /dev.
