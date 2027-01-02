# First drawing on the Pixel 10 GPU under Linux (2027-01-01 night): PASS

One triangle, drawn into memory and never shown, every pixel checked on the CPU.

| Test on the phone (kernel #18) | Result |
|---|---|
| Known calculation | 11,963 rounds, 0 wrong |
| Fill and copy, 64x64 | 0 of 4,096 wrong |
| Empty pass with a clear color, 64x64 | 0 of 4,096 wrong |
| Triangle 64x64, 101 times | 0 wrong |
| Triangle 1024x1024, 101 times | 0 of 1,048,576 wrong each time |

Saved pictures (64 and 1024) are byte for byte the same as Mesa's software renderer on the PC. No faults, 36-37 C.

Two kernel bugs had to be fixed first, both in `drivers/gpu/drm/imagination`:
1. `samples.patch`: **Ryan Saari's** commit c223ae27c, from an omamobile pull request we did not have. The chip table did not say how many
   samples a pixel has, so setting up any render target failed with EINVAL (calculations never ask for it).
2. `clear-color.patch`: ours, **not reviewed or sent**. `pvr_laguna_translate_cmd_frag()` dropped `usc_clear_register[8]`; the struct called
   those 32 bytes (0x14 to 0x33) reserved. The background came out 0 while all 1,220 triangle pixels were right. Mesa's Android path fills the same bytes.

Files: `gpu-tri.c` (test), `phone-tri.sh` (runs on the phone, stops at the first problem), `powervr.ko` (module with both fixes, kernel #18 only),
`phone-run{,2,3}.txt` and `live*.log` (the three runs; 1 and 2 show the bugs), `triangle.png` (the PC's picture, identical to the phone's).
The checker was checked too: the software renderer passes at three sizes, a slightly wrong color and a moved corner both fail.

Not tested: anything on the screen, textures, blending, depth, several samples, several programs at once, GLES, long runs.
Mesa's PowerVR team declines AI-written changes, so nothing of ours goes there.

# The same GPU, now on the screen (2027-01-01, 23:57): PASS, first try

`gpu-show` lets the GPU draw straight into the display's own memory (shared dma-buf, plain rows, 1344x2992). The CPU copies nothing.

- Not shown first: 8 angles, all 4 million pixels checked each time, 0 wrong shape, 0 wrong color. Twice.
- Then shown: 3 s still, 20 s turning. **2,409 pictures = 120.4 per second**, longest gap 8.3 ms, none late.
- Display hardware counted the same: 2,409 started, 2,408 sent (one still on its way), 0 underruns.
- GPU 2.17 ms per picture on average, 3.09 ms longest (8.3 ms is available). 37 C, kernel log clean, old picture restored.
- The last picture shown was checked in the display's memory: 0 wrong. The owner watched a 30 s replay: "looks phenomenal" (3,612 pictures, 120.4 per second, 0 wrong, 0 underruns).

Files: `gpu-show.c`, `show.vert`, `show.frag`, `phone-show.sh SECONDS`, `show-run.txt`, `show-live.log`.
(run `ui-start stop` first; the GPU modules can only be loaded once per start, so restart the phone before and after).
New compared with the first test: push constants, colors blended across the triangle, shared memory between two drivers.
