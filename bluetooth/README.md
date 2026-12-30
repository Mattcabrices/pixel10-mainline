# Bluetooth bring-up: works in a test

The Pixel 10 Pro XL's BCM4390B1 answers over its own serial port (`uart12`), with Linux's standard `hci_bcm` driver and Ryan Saari's BCM4390 support.

## Results, 2026-12-30, one phone
- Chip found, 824 KB firmware patch loaded in about 75 seconds, `hci0` up, 0 transfer errors.
- Classic scans found 3 to 4 devices. Low energy scans found 6 to 9.
- After cutting the chip's power and loading the driver again, everything worked a second time.
- Wi-Fi stayed up: 25 of 25 pings answered while the firmware loaded.
- **Not tested:** pairing, connections, sound, sleep and wake, long runs.
- Open: the firmware loads slowly because it goes at 115200 baud, the serial port gets no DMA, and the kernel prints
  harmless looking "Failed to read codec capabilities (-22)" lines.

## Files
- `bt_uart_on.c`: test module, not for upstream. Switches on the two power lines, the Bluetooth node and `uart12` on a
  running kernel, in that order. The Bluetooth node must be on before the serial port starts.
- `bt-test.c`: turns `hci0` on and off and counts nearby devices. It never prints or stores their addresses.
- `bt_nodes_on.c`: the first route, through the always-on processor (AoC). It failed twice: the AoC stops reading
  messages after "power on" and its firmware crashes. The AoC itself does start and offers 99 services.

Modules, in order: rfkill, kpp, ecc, ecdh_generic, bluetooth, btbcm, btqca, hci_uart. The firmware is the phone's own
stock file, named `brcm/BCM.hcd`, and is not included here.
