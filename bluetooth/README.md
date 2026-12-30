# Bluetooth bring-up (not working yet)

- `bt_nodes_on.c`: test module, not for upstream. It switches on the security chip, the always-on processor (AoC)
  and the two Bluetooth power lines on a running kernel, one step at a time. It loads only on `mustang`.
- `bt-test.c`: turns `hci0` on and off and counts nearby devices. It never prints or stores their addresses.

## Results, 2026-12-29, two runs
- The security chip accepts the phone's own stock AoC firmware. It starts and offers 99 services.
- The AoC must be told the right board. Without `google,board-id` the driver sends the ID of another board.
- Bluetooth then fails: the AoC stops reading messages after "power on", HCI Reset times out, and the AoC
  firmware crashes some seconds later. The result is the same when Linux switches the two power lines itself.
- Wi-Fi stayed up in both runs. The two chips share one power line, so it must never be lowered while Wi-Fi runs.

Next: the direct serial port (`uart12` and `bt_bcm4390` in `lga.dtsi`), which does not need the AoC.
