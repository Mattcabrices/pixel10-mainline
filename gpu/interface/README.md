# The phone's interface drawn by the GPU (2027-01-02): works, installed, starts at power-on
Sway's own Vulkan renderer on our PowerVR driver, built for the phone's system (musl, clang, no download). No zink needed.

| Same screen, scrolling text | Processor | GPU |
|---|---|---|
| Pictures per second (3 / 2 runs) | 20-21 | 92 |
| Sway's use of one core | 74-80 % | 21 % |
| Processor time per picture | 37-39 ms | 2.3 ms |

- Picture read back from display memory: text, colors, keyboard, bar match. See-through areas 25 -> 30 of 255: Sway's GPU mode blends in linear light (expected about 30).
- 50 rounds of scrolling, a second window and rest: 4,555 pictures, GPU slept in 32 of 50 rests and woke again, memory steady, kernel log clean.
  (long1.txt ends with "STOPPED: no real GPU temperature": only the script's last reading, the sensor sleeps with the GPU.)
- First try failed: Sway needs the plain "linear filtering" flag for shared images, our driver only gave the IMG 2D one. linear-filter.patch (ours, not reviewed, not sent).
- Installed as interface version 4. `gpu/gpu-on` loads the driver; `gpu/trying` stays behind after a crash within 30 s, then the processor draws.
  Try the GPU again: `/data/private/os-bin/gpu/gpu-on retry`. Back to version 3: `osctl rollback` and `cp launch.v3 launch.sh` in /data/private/os-bin.
- Two automatic starts: fine, about 19 s.
The owner tried touch on it (2027-01-02): "feels pretty good". Scrolling has no momentum (speeding up, gliding to a stop): that belongs to the apps, not the driver.
Not tested: several GPU programs at once, hours of use, battery. Known: screenshots (grim) fail, the driver has no cached CPU memory type; use fbdump.
