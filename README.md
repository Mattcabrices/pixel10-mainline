# Pixel 10 Pro XL on mainline Linux: a bring-up log

Test programs, small kernel patches and results from getting more of a Google
Pixel 10 Pro XL (`mustang`, Tensor G5 / `laguna`) working on mainline Linux,
starting with the GPU.

**This is experimental work in progress, not an installable port.** The base
port is [omamobile's](https://github.com/omamobile/linux-omamobile), and the
Vulkan driver is [FreePVR](https://github.com/freesilicon/mesa). See
[CREDITS.md](CREDITS.md) for who did what, including how much of this was
written by AI.

## Results so far (2026-12-29, one phone, Linux 7.3-rc6 based)

| Part | State |
|---|---|
| Boot | Works from slot B, running from memory. Android stays on slot A |
| Screen | Console and brightness control work |
| GPU power, clock, firmware start | Work |
| GPU temperature sensor | Works while the GPU driver is running |
| GPU compute through Vulkan | **81,367 small jobs, every answer checked, 0 wrong**, 35 °C peak |
| Local AI on the CPU | Qwen4 35B (2-bit) as a coding assistant with file, command and web tools: about 5 tokens/s writing when hot, with no heat pauses. Qwen3.5-4B Q4_0: about 57 tokens/s reading, 10 writing |
| Storage, Wi-Fi with SSH | Work. Wi-Fi needs a small heartbeat to stay reachable |
| Always-on processor (AoC) | Starts with the phone's own stock firmware and offers 99 services |
| Bluetooth | **Does not work yet.** The chip has not answered a command. See `bluetooth/` |
| GPU AI | Correct answers, but slower than the CPU |
| GPU drawing, heavy load, heat | **Not tested** |
| TPU | Runs a small model (Qwen2.5 1.5B, 8-bit) in tests. Not included here yet |

### Repeat test, 10 seconds per mode

| Mode | Rounds | Average per round |
|---|---:|---:|
| `reuse`: same device and buffers | 59,317 | 0.17 ms |
| `churn`: new buffers and pipeline every round | 21,447 | 0.46 ms |
| `open`: new Vulkan instance and device every round | 603 | 16.6 ms |

Each round works out `x * 3 + 7` for 1,024 numbers, then checks every answer and
64 guard values. The jobs are tiny, so these times mostly show overhead. They
are not a GPU benchmark.

**Open question:** free memory dropped by about 20 MB during `open`. It may be a
small leak and is not explained yet.

## What is here

| Path | What it is |
|---|---|
| `gpu/first-calc/` | The first single GPU calculation, plus a PC rehearsal against Mesa's no-op GPU |
| `gpu/normal/` | The repeat test, and the kernel driver changes used for it |
| `gpu/first-load.patch` | Cautious first-start version of the driver that never frees GPU memory |
| `gpu/temp-test/`, `gpu/image-15/` | Test modules: GPU temperature, and switching the GPU nodes on by hand |
| `patches/kernel/` | Small kernel changes. Many are marked `TEST` and are not meant for submission |
| `ai/` | Scripts for running and timing the model on the phone |
| `ai/harness/` | The coding assistant: chat program for the PC, and the locked room its commands run in on the phone |
| `ai/pulse/` | A status card program written by Qwen on the phone itself, and the picture it made |
| `bluetooth/` | Test module and scan tool for the Bluetooth bring-up, with results so far |
| `tools/` | Connecting to the phone, Wi-Fi sign-in, storage, and running a big model without overheating |
| `logs/` | Output of the GPU compute runs and the speed and heat tests |

The patches apply to an omamobile 7.3-rc6 tree with several of its pull requests
merged, including the GPU driver one. The scripts contain paths from the original
setup and need editing. No firmware, phone images or built binaries are included.

## Warnings

- This can freeze or restart a phone. Have a tested way back to stock first.
- Never relock the bootloader with a non-stock image installed.
- Do not kill a GPU test in the middle of a job. Restart the phone after a timeout.
- FreePVR says it is not a conformant Vulkan implementation, for testing only.
- Nothing here has been accepted by the mainline kernel or reviewed by its maintainers.
