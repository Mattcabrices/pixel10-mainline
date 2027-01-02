# TPU: Google's `buenos` driver on a 7.3-rc6 kernel

The Tensor G5 TPU doing real work on a near-mainline kernel. The driver is
Google's, released under the GPL. What is here is the port: patches and test
modules, not a copy of the driver, and not something to submit upstream.

**Experimental. Tried on one Pixel 10 Pro XL (`mustang`, chip revision B0).
Read the safety rules before loading anything.**

## What worked (2026-12-29)

| Test | Result |
|---|---|
| Firmware start through the security chip (GSA), handshake, clean shutdown | Passed |
| 64x64 INT8 matrix multiply with FreeTPU | 64 of 64 answers right |
| 51-second stress test, 5,741 calls | 200,029,440 answers. 0.26% of the dense ones were off by one rounding step, which the test allows. No other differences |
| Qwen2.5 1.5B, 8-bit, 313-token prompt | 201.5 tokens/s reading, 8.4 writing, 50 °C peak |
| Same model on five CPU cores | About 204 reading, 19 writing, 66 to 70 °C |

So the TPU matches the CPU at reading and runs cooler, but it is slower at writing.

Not tested: long sustained load, several programs at once, the firmware watchdog
(switched off in every run), system sleep, other Pixel models.
Not proven: that the TPU's memory protection blocks a bad access.

## What is here

| Path | What it is |
|---|---|
| `driver/0001-port-to-linux-7.3.patch` | Changes to 12 of Google's files: newer kernel interfaces, thermal limits that could be lost during power-up, a deadlock, and bounds checks |
| `driver/0002-limit-firmware-starts.patch` | **Test only.** Refuses more firmware starts than `test_max_starts` per boot. Used in every run above |
| `driver/compat/`, `Kbuild`, `config.fixed.h`, `goog-mba-cpm-iface.h` | What it needs to build outside Google's tree. The last file is Google's, unchanged |
| `driver/build.sh` | Puts it all together and builds `iif.ko` and `buenos.ko` |
| `kernel/` | Device tree nodes, the GSA calls for loading and starting TPU firmware, and two fixes for GSA timeouts. Apply after everything in `patches/kernel/` |
| `smmu-test/tpu-smmu.c` | Starts the TPU's memory protection (SMMU) and checks it through three power cycles |
| `image-17/nodes/tpu-nodes-on.c` | Switches on the GSA, IIF and TPU nodes by hand, only if the SMMU is running |
| `tests/tpu_stress.cpp` | The stress test, built against FreeTPU |

The base is [GrapheneOS/kernel_pixel](https://github.com/GrapheneOS/kernel_pixel) at
`403e5e7e8c50cd38dea34329548f319c3dd7060e`, folders `private/google-modules/edgetpu/buenos`
and `private/google-modules/iif`. All 162 source files used match that commit. A clean build from
these patches gives the same machine code as the modules that ran on the phone.

The kernel needs `CONFIG_DMABUF_DEBUG` off, or programs cannot share memory with the TPU.

## Not included, and why

- **TPU firmware.** It is signed by Google and comes from the phone's own stock files.
- **The "DIVE interpreter"** that [FreeTPU](https://github.com/freesilicon/freetpu) needs. Also Google's, also from the phone's own files.

The firmware and the interpreter should come from the same Google build. Please do not ask for copies or post them.

## Safety rules

1. **Never start TPU firmware before the TPU's SMMU is running and holding the TPU's power on.** Without it, the TPU could reach any memory.
2. **Never read the TPU's `RESET_CONTROL` register (+0x190018).** It may freeze the phone.
3. Have a tested way back to stock, watch the kernel log live, and stop if it gets hot.
4. After any GSA timeout or failed shutdown, restart the phone. Do not retry. After a timeout the GSA mailbox stays unusable until then.
5. Do not unload or unbind the drivers. That path is known to be unsafe.

## The order we used, once per boot

```
insmod tpu-smmu.ko stage=2         # must log "finished (0)"
insmod tpu-nodes-on.ko step=2      # must log "finished (0)" and a translating IOMMU domain
insmod iif.ko
insmod buenos.ko wdt_disable=1 test_max_starts=2
```

`insmod` can succeed when the check inside failed, so read the log after each one.
Loading the driver starts nothing. The first program to open `/dev/edgetpu-soc` starts the
firmware twice: Google's driver restarts it once on purpose, as a workaround for
commands not completing after the first start. That is why the limit is 2.

## Known problems

- If the security chip refuses a shutdown, the TPU stays powered until the phone restarts.
- The memory QoS boxes from Google's device tree are left out, because this kernel has no driver for them.
- The TPU's thermal trip points are our own choice, not Google's.
- Crash dumps and SMMU fault reports to the driver are stubs.
- An upstream driver would have to be a rewrite around the kernel's own accelerator interface, not this one.

## Licenses

The patches keep the license of the files they change, and the modules are GPL-2.0. `driver/build.sh` and `tests/tpu_stress.cpp` are MIT.
