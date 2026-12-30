# Project: pulse
The phone draws its own status card. You wrote it, on the phone, running on the phone.
Write one C program, `/data/qwen-work/pulse/pulse.c`, under 200 lines, C11, only the standard library.
Usage: `pulse ROOT > card.svg`. It reads files below ROOT (normally `/`) and prints one SVG picture, 800 by 420.
## Read
- `ROOT/proc/uptime`: first number, seconds since start.
- `ROOT/proc/meminfo`: MemTotal and MemAvailable, in kB.
- `ROOT/proc/sys/kernel/osrelease`: show only the part before the first `-`, such as `7.3.0`.
- `ROOT/sys/class/thermal/thermal_zoneN/type` and `temp`, N from 0 to 31. Temperature is in thousandths of a degree C. Reading `temp` can fail: then show `asleep`, never a made-up number. Skip numbers that do not exist.
- `ROOT/sys/class/power_supply/max77779-battery/capacity`: percent.
## Draw
Dark background, title `Pixel 10 Pro XL on mainline Linux`, kernel version, uptime in hours and minutes, one bar for memory used and one for battery, and one row each for big-thermal, mid-thermal, little-thermal, gpu-thermal, tpu-thermal and battery-thermal: name, bar from 0 to 100 C, number. Green under 50, orange from 50, red from 70. Last line: `Written, compiled and tested by Qwen, running on this phone.`
## Rules
- Never print the hostname, an address, a serial number or a file path.
- Check every fopen. Bound every string. Escape `&`, `<` and `>` in text read from files.
## Steps
1. Write pulse.c. 2. Compile: `cd /data/qwen-work/pulse && gcc -std=c11 -O2 -Wall -Wextra -static -o pulse pulse.c`. Fix every warning.
3. Test on the saved sample: `./pulse sample > test.svg`. Your command box cannot see the real /sys, so use `sample`. In it the gpu and tpu are asleep.
4. Test `./pulse /nonexistent`: it must not crash. 5. Check that test.svg starts with `<svg`, ends with `</svg>` and holds the right numbers.
6. Say what you tested and what you did not. Do not claim a test you did not run.

## Checked afterwards
Qwen fixed four problems found in review. One is left: `esc()` can still write one byte past its buffer, because
`&amp;` needs six bytes with its end marker and the check allows for five. It takes a very odd kernel name to reach it.
