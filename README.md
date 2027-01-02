# Pixel 10 Pro XL on mainline Linux: a bring-up log

Test programs, small kernel patches and results from getting more of a Google
Pixel 10 Pro XL (`mustang`, Tensor G5 / `laguna`) working on mainline Linux,
starting with the GPU.

<img src="screenshots/phone-linux.jpg" width="420" alt="Pixel 10 Pro XL lying on a ThinkPad keyboard, showing the Linux 7.3-rc6 boot console">

*The phone running this kernel. Every partition is set read-only at start.*

![Status card: Pixel 10 Pro XL on mainline Linux, kernel 7.3.0, memory 16%, battery 88%, and temperatures](screenshots/pulse-card.png)

*Made by a program that Qwen wrote, compiled and ran on the phone itself.*

**This is experimental work in progress, not an installable port.** The base
port is [omamobile's](https://github.com/omamobile/linux-omamobile), and the
Vulkan driver is [FreePVR](https://github.com/freesilicon/mesa). See
[CREDITS.md](CREDITS.md) for who did what, including how much of this was
written by AI.

## Results so far (2027-01-02, one phone, Linux 7.3-rc6 based)

| Part | State |
|---|---|
| Boot | Works from slot B, running from memory. Android stays on slot A |
| Screen | Console and brightness control work. Programs are told once per picture, when the hardware starts sending it (`patches/kernel/0016`) |
| GPU power, clock, firmware start | Work |
| GPU temperature sensor | Works while the GPU driver is running |
| GPU compute through Vulkan | **81,367 small jobs, every answer checked, 0 wrong**, 35 °C peak |
| Local AI on the CPU | Qwen4 35B (2-bit) as a coding assistant with file, command and web tools: about 5 tokens/s writing when hot, with no heat pauses. Qwen3.5-4B Q4_0: about 57 tokens/s reading, 10 writing |
| Storage, Wi-Fi with SSH | Work. Wi-Fi now joins by itself about 15 seconds after start. It needs a small heartbeat to stay reachable |
| Vibration | Works: the driver loads at start, and buzzes at half strength were felt. See `haptics/` |
| NFC | The controller switches on and off. Reading a tag is not tested |
| Always-on processor (AoC) | Starts with the phone's own stock firmware and offers 99 services |
| Bluetooth | **Starts by itself and finds devices:** BCM4390B1 over its direct serial port, up about 91 seconds after start because the firmware loads slowly. Needs Wi-Fi to be connected. Pairing and sound not tested. See `bluetooth/` |
| GPU AI | Correct answers, but slower than the CPU |
| GPU drawing | **Works on the screen:** a turning triangle at 120 pictures/s with every checked pixel right, and the whole touch interface. Scrolling: 92 pictures/s, processor 20. Chromium's toolbar icons come out garbled, so the processor draws those. See `gpu/triangle/`, `gpu/interface/` |
| GPU heavy load, heat | **Not tested** |
| omamobile's interface | **Runs from a separate Arch Linux system, started by hand:** home screen, touch keyboard, Chromium, Wi-Fi menu and brightness slider. No sound, no Bluetooth while it runs, and the lock screen is not finished. See `arch/` |
| Modem, sound, sleep | **Not working** |
| TPU | **Runs a small model in tests:** Qwen2.5 1.5B, 8-bit, 201.5 tokens/s reading and 8.4 writing at 50 °C. The driver port is in `tpu/`. Read its safety rules first |
| TPU, new driver | A smaller driver in the kernel's own style: 40 million answers in 30 seconds, 0 wrong. It starts the TPU when a program needs it (16 to 21 ms), switches it off 2 seconds after the last one closes, and recovers from a lost reply. Loaded by hand for tests. See `tpu/accel/` |
| Cameras | **Not working, not powered.** A draft sensor driver passes tests with pretend hardware only. See `camera/` |
| USB | Works from start, and comes back after unplugging: 3 of 3 tries, one with the plug flipped. See `usb/replug/` |

### Talking to the AI on the phone

<img src="screenshots/phone-qwen.jpg" width="640" alt="A chat with Qwen in a laptop terminal, with the phone that runs the model in front of the screen">

*The 35B model runs on the phone. The laptop only shows the chat: here 6.5 tokens/s writing.
The model is squeezed to 2 bits and gets facts wrong, including some about Oasis.*

### Heat: slowing down instead of pausing

![Bar chart. Pausing when hot: 4.17 and 4.40 tokens per second. Fixed 1670 MHz: 4.67 and 4.69. Throttling: 5.09 and 5.09, with no pauses](screenshots/heat-control.png)

### GPU repeat test, 10 seconds per mode

![GPU repeat test output, rendered from the log: reuse, churn and open all finished OK](screenshots/gpu-test.png)

| Mode | Rounds | Average per round |
|---|---:|---:|
| `reuse`: same device and buffers | 59,317 | 0.17 ms |
| `churn`: new buffers and pipeline every round | 21,447 | 0.46 ms |
| `open`: new Vulkan instance and device every round | 603 | 16.6 ms |

Each round works out `x * 3 + 7` for 1,024 numbers, then checks every answer and
64 guard values. The jobs are tiny, so these times mostly show overhead. They
are not a GPU benchmark.

Free memory dropped by about 20 MB during `open`. **That was not a leak:** the kernel keeps some freed pages in
per-core lists, and the first test did not count them. Counting them, memory was within 40 kB after 1,800 opens.

## This phone also has to be an Android phone

It is a backup phone and goes back to Android from time to time, mostly for travel. So:

- **Battery: Linux stops charging at 60%.** Without this, the charger as the bootloader leaves it keeps the battery near 88%
  at a high voltage for as long as the cable is in, which ages it. `power/charge_limit.c` is a stopgap until the full
  charger driver can be used. It does not drain the battery, is loaded at each start, and is meant
  to put normal charging back at restart. Tested: charging current goes from about 200 mA to 0, and USB power stays on.
- **Android stays untouched on slot A.** Linux uses only slot B and the data partition.
- **The two cannot share data.** Linux has formatted the data partition, so going back to Android means erasing it,
  and Linux's files have to be copied off first and set up again afterwards.
- **An Android system update writes to the other slot** and would replace Linux there.
- **Lock the bootloader again only with complete stock images on the phone.**

## What is here

| Path | What it is |
|---|---|
| `gpu/first-calc/` | The first single GPU calculation, plus a PC rehearsal against Mesa's no-op GPU |
| `gpu/normal/` | The repeat test, and the kernel driver changes used for it |
| `gpu/first-load.patch` | Cautious first-start version of the driver that never frees GPU memory |
| `gpu/temp-test/`, `gpu/image-15/` | Test modules: GPU temperature, and switching the GPU nodes on by hand |
| `gpu/triangle/`, `gpu/interface/` | First drawing tests, and the touch interface drawn by the GPU, with the kernel and Mesa changes they needed |
| `arch/` | Scripts that run omamobile's interface from its own Arch Linux system beside Alpine |
| `patches/kernel/` | Small kernel changes. Many are marked `TEST` and are not meant for submission |
| `ai/` | Scripts for running and timing the model on the phone |
| `ai/harness/` | The coding assistant: chat program for the PC, and the locked room its commands run in on the phone |
| `ai/pulse/` | A status card program written by Qwen on the phone itself, and the picture it made |
| `bluetooth/` | Test module and scan tool for the Bluetooth bring-up, with results so far |
| `tpu/` | Port of Google's TPU driver, with the device tree nodes, test modules and safety rules |
| `screenshots/` | Two photos of the phone. The others are pictures made from the logs |
| `tpu/accel/` | The new TPU driver, with its tests |
| `haptics/` | The vibration fix for this phone's chip revision |
| `camera/` | Draft camera sensor driver and its tests. Nothing here switches a camera on |
| `power/charge_limit.c` | Stops charging at a chosen battery level |
| `usb/replug/` | Makes USB come back after the cable has been unplugged |
| `power/rt6160/` | Two small fixes for a supply that stayed on after an error, with tests |
| `tools/startup/` | What the phone runs at start: charge limit, vibration, Wi-Fi, USB cable driver, Bluetooth, and the touch interface if it is installed on the phone (not in this repository yet) |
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
