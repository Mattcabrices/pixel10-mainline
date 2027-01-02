# Cameras: not working yet, and not safe to power

**Draft work, PC only. No camera on this phone has been powered by Linux.** Do not switch the camera supplies on from these files.

| Path | What it is |
|---|---|
| `imx858/imx858.c` | Draft driver for the Sony IMX858, used for the ultrawide, tele and front cameras. Builds on mainline 7.4. Never run on a real sensor |
| `imx858/sony,imx858.yaml` | Draft device tree binding. Not schema-checked |
| `imx858/imx858_test.c`, `shim.h` | 12 tests of the real driver with a pretend sensor, supplies, clock and reset line |
| `imx858/build-test-kernel.sh`, `run-tests.sh` | Build a small kernel and run the tests in QEMU. Set `KERNEL` (a mainline 7.4 tree) and `WORK` (an empty folder) |

**Tests: 12 of 12 pass.** They make every supply, the clock, the reset line, every I2C transfer and the firmware file fail in turn,
and check that everything is switched off again in reverse order. Two deliberately broken drivers were both caught.
Pretend hardware cannot prove voltages, timing or picture quality.

**Still missing:** a camera receiver driver for this chip; the two rear-camera supplies shared between cameras (the binding allows a
power domain for them, but nothing provides one); the real maximum gain; the sensor's mode tables, which are not included; and a proven
safe power-up sequence. The main camera is a different sensor and is not covered.
