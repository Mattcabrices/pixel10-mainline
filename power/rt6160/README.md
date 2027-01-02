# RT6160 regulator: switched on and left on after an error

On this phone the chip supplies the cameras. Linux can only talk to it while it is switched on, so the driver switches it on first.
If a later step failed, it stayed on with no driver in charge. Mainline 7.4 has the same code.

- `0001`: if startup fails, put the supply back to how it was. It may already have been on for other hardware.
- `0002`: if the settings cannot be restored when switching it on, switch it off again.

| Driver | Tests passed (QEMU, pretend chip) |
|---|---|
| Mainline 7.4 | 2 of 6 |
| With 0001 | 5 of 6 |
| With both | 6 of 6 |

Not tested on a real chip, and not sent to the kernel maintainers. To rerun, set `KERNEL` and `WORK`, then run `test/build-test-kernel.sh` and `test/run-tests.sh`.
