# TPU: a new driver in the kernel's own style

`tpu/driver/` ports Google's driver. This is a separate, much smaller driver that uses the kernel's standard accelerator interface (DRM accel).
**Experimental: read the safety rules in [`../README.md`](../README.md) first.** Rule 1, memory protection on before any firmware start, applies here too.

**Tested on the phone, 2027-01-01, with 64x64 matrix jobs:**
- 30 seconds: 40,565,760 answers, 0 wrong, 36 °C peak.
- 8 programs killed in the middle of a job. Nothing stuck, and the next 30-second run got 40,333,312 answers, 0 wrong.
- Unloads cleanly.

In the emulator, 62 of 62 driver tests pass.

**Before this could go upstream:** the security chip (GSA) calls and the Tensor G5 power domain are not in mainline; there is no recovery when a job
takes more than about 2 seconds (the TPU stays off until a restart); no idle or sleep support; the program interface needs review; the firmware is not redistributable.

It needs the GSA calls in `tpu/kernel/`. Building it from this repository alone has not been tried.
