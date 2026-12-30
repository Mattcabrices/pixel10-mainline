# Credits

Most of what makes this possible was done by other people. If a credit is wrong
or missing, please open an issue and it will be fixed.

## The foundations

- **[omamobile/linux-omamobile](https://github.com/omamobile/linux-omamobile)** and its
  contributors: the Pixel 10 kernel port that everything here runs on.
  **Derek Ross** maintains omamobile.
- **Ryan Saari**, also for the AoC, GSA and Bluetooth drivers the `bluetooth/` tests use ([saariuslystoned](https://github.com/saariuslystoned)): the Laguna GPU
  support in the PowerVR kernel driver, its clock driver and device tree
  ([linux-omamobile PR 487](https://github.com/omamobile/linux-omamobile/pull/487)), and the
  FreePVR package for omamobile
  ([omamobile PR 1455](https://github.com/omamobile/omamobile/pull/1455)).
- **[FreeSilicon](https://github.com/freesilicon)**: FreePVR, the Vulkan driver that compiles
  and submits every GPU job here. Not included; `gpu/first-calc/build-driver.sh` builds v0.3.0.
- **[FreeTPU](https://github.com/freesilicon/freetpu)** (Apache-2.0), by Ryan Saari with contributions from
  [Thr45hx](https://github.com/Thr45hx) and [smoky-agent](https://github.com/smoky-agent): the open TPU runtime that
  made our first TPU calculation and TPU model run possible. Not included here.
- **Ryan Saari's [llama.cpp discussion 33550](https://github.com/ggml-org/llama.cpp/discussions/33550)**: the TPU
  backend, and the Pixel 10 benchmarks we measured ourselves against. Thanks also to
  [taronaeo](https://github.com/taronaeo), who is guiding that work towards llama.cpp.
- **Bluetooth**: the direct serial port, the DA9188 power lines and the BCM4390 match we use are Ryan Saari's. They build on
  `hci_bcm` work by [W4HO-ham](https://github.com/W4HO-ham) (the power latch) and saiththerobo (the power-on delay).
  David Smith ([davidsilvasmith](https://github.com/davidsilvasmith)) did the same chip in
  [linux-omamobile PR 386](https://github.com/omamobile/linux-omamobile/pull/386).
- **Everyone else with work in the Google device code of our kernel tree**: Brett-Michael Green, Lef, Alejandro Garcia,
  DarekM, boozedog, Ángel René, Chris Gray, Preston Corless, Robin, Magnus Eickhoff, Jean-Paul Florencio, Logan Night,
  Colin Lundholm, voidetnox, Simon Schubert, marksikorsky, PeterXMR, Josip Bilać, Garrett Lindquist and Adrian Schupp.
  This list comes from a partial history, so it may miss people.
- **[DominicBoettger](https://github.com/DominicBoettger)**: general PowerVR kernel driver fixes
  ([linux-omamobile PR 495](https://github.com/omamobile/linux-omamobile/pull/495)).
- **David Smith** ([davidsilvasmith](https://github.com/davidsilvasmith)): the BCM4390 Wi-Fi scan fixes our test kernel uses.
- **Imagination Technologies** and the **Mesa** project: the upstream PowerVR kernel and Vulkan
  drivers. **The Linux kernel developers**: everything underneath.
- **Google**: the TPU driver (`buenos`), its fence driver (IIF) and the GSA code that `tpu/` ports, and the released Pixel
  kernel sources and device trees used as a reference.
- **[GrapheneOS](https://github.com/GrapheneOS/kernel_pixel)**: the public copy of those sources that the TPU port is built from.
- **[llama.cpp](https://github.com/ggml-org/llama.cpp)** and the **Qwen** team: the AI runtime and model.
- **libdrm**, **QEMU**, **Alpine Linux** and **Arch Linux**: used to build, rehearse and run the tests.

## Code by others inside this repository

`gpu/normal/normal.patch` includes DominicBoettger's fixes from PR 495, unchanged, in
`pvr_ccb.c`, `pvr_ccb.h`, `pvr_job.c`, `pvr_queue.c` and `pvr_vm.c`. Only the changes to
`pvr_laguna.c` and `pvr_power.c` come from this project.

`tpu/driver/goog-mba-cpm-iface.h` is Google's file, unchanged. The patches in `tpu/driver/` change Google's driver, and
`tpu/kernel/` follows Google's GSA code and device tree, on top of the GSA driver by Derek Ross, Ryan Saari and W4HO-ham.

All patches also contain surrounding lines of the original kernel files, which belong to
their authors.

## AI use

Most code, patches and text here were written by AI models and directed by the repository owner,
who made the decisions, approved each phone test and handled the phone.

- **Claude**: planning, most test code, patches, builds, checks and phone test runs.
- **Gemini**: wrote `gpu/normal/gpu-loop.c` and prepared `gpu/normal/normal.patch`. Claude repaired
  that patch, then built and tested both.
- **Grok**: wrote `bluetooth/bt_uart_on.c` and `bluetooth/bt_nodes_on.c`, and drew the pictures in `screenshots/`. Claude
  reviewed and tested the modules, added failure handling to the second, and relabeled the heat chart.
- **Qwen** (35B, running on the phone): wrote `ai/pulse/pulse.c`. Claude wrote the task and checked the result.
- **DeepSeek**: ported the TPU driver to this kernel and reviewed it. **Codex** added the GSA calls and most of the later fixes.
  Claude wrote the device tree nodes and test modules, fixed a deadlock, built it all and ran the phone tests.
- Other AI tools: research, drafts and reviews.

AI-written code can be wrong in ways that testing misses. The patches carry no `Signed-off-by`
because they have not been through the human review that line stands for.

## Licenses

- Kernel patches and kernel modules: GPL-2.0-only, or the license of the file they change.
- `gpu/first-calc/`, `gpu/normal/gpu-loop.c`, `gpu/normal/phone-loop.sh`, `ai/`, `tools/`, `bluetooth/bt-test.c`,
  `tpu/driver/build.sh`, `tpu/tests/tpu_stress.cpp` and the documents: MIT.

Full texts are in `LICENSES/`. Linked projects have their own licenses.
