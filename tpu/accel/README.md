# TPU: a new driver in the kernel's own style

`tpu/driver/` ports Google's driver. This is a separate, much smaller driver that uses the kernel's standard accelerator interface (DRM accel).
**Experimental: read the safety rules in [`../README.md`](../README.md) first.** Rule 1, memory protection on before any firmware start, applies here too.
This driver checks it before every start. Rule 5, do not unload, is about the ported driver.

## How it behaves

- **Starts on first use.** Loading the driver or opening the device starts nothing. The first buffer a program maps does.
- **Switches off when idle,** 2 seconds after the last program that used it closes. A program that keeps it open keeps it on, because its state in the firmware would be lost.
- **Recovers from a job that gets no reply** in about 2 seconds. It proves that the TPU is off, cleans up, and the next program starts it again. The stuck program
  gets a timeout error, others that were using the TPU get an I/O error, and new ones wait. At most 3 times per driver load.
- **If the TPU's state is ever unknown,** it keeps power on and refuses all work until the phone is restarted.

## Tested on the phone, 2027-01-02

| Test | Result |
|---|---|
| Power after loading, and after each use | Off, read from the power chip |
| First use, including the start | 16 to 21 ms |
| Starts in one session | 44, with 20 start and stop cycles in a row |
| 64x64 matrix jobs | 35,696,640 answers, 0 wrong, 36 °C peak |
| Recovery from a lost reply (the driver threw a real one away) | 2 of 2 |
| Ctrl-C at different moments | 60 of 60 clean |
| Unload and reload | 3 of 3, both with the TPU off and on |

On the PC: 84 of 84 driver tests in the emulator, also with the kernel's lock and memory checking on. Sparse and Clang's lock analysis find nothing.
Eight faults put in on purpose are all caught by the tests.

## Not proven

- Recovery when the firmware really hangs, or when the security chip (GSA) refuses.
- That the TPU's last memory writes have finished once GSA reports it as off.
- That memory faults are still reported after a power cycle.
- System sleep. A program that holds the TPU open blocks it.

## Before this could go upstream

The GSA calls and the Tensor G5 power domain are not in mainline. The program interface needs review. Test-only code (`drop_next_vii_reply`) has to come out.
It has not been built on plain 7.4. The firmware is not redistributable. None of this has been reviewed by a kernel maintainer.

`upstream/` has the proposed device names with their binding, and the matching device tree change. They go together and were **not** run on the phone: the driver here uses the older names.

`phone-test/` has the test programs. `idle.sh` also needs helper modules, a model and a heat guard that are not in this repository, so it shows the method and does not run as it is.
The TPU's heat sensor cannot be read while the TPU is off, so a heat guard has to start after the first use.

The driver needs the GSA calls in `tpu/kernel/`. Building it from this repository alone has not been tried.
