# USB comes back after unplugging

USB used to work from start, but the phone was not found again once the cable had been out. Two things were missing:

1. Nothing told the USB side that the cable had gone or come back.
2. The cable chip (MAX77779) has a switch on the USB data lines. The phone's firmware leaves it on at start, but after a replug we found
   it off, and nothing turned it on again. Turning it on by hand brought USB back in half a second.

The new driver checks the cable ten times a second. It turns the switch on when a cable goes in and off when it comes out. It writes
nothing else in that chip: charging and power stay with the firmware.

| Patch | What it does |
|---|---|
| `0001` | Describes the new connection in the device tree bindings |
| `0002` | Makes the USB PHY driver safe to call when the cable changes |
| `0003` | The cable driver |
| `0004` | Switches it on for the Pixel 10 Pro XL |

`0004` also sets `usb-role-switch`. Without it USB never starts: the `dwc3` driver sees the new link, takes it for an older kind of cable
sensor, and waits for it forever.

**Tested on one phone:** 3 of 3 replugs, one with the plug flipped, each back in under half a second. The phone runs the same code; only
comments and help text were changed for these patches, and its device tree was patched as an overlay.

**Not tested:** other cables and computers, starting with no cable, sleep, and the binding checks (`dt_binding_check`). Unplugging for less
than about 0.2 seconds can be missed. What turns the switch off is not known. Not sent to the kernel maintainers.

The patches are for the kernel in [CREDITS.md](../../CREDITS.md), with this project's patches on top. The cable driver is a module
(`CONFIG_TYPEC_TCPCI_MAXIM_LGA=m`); `tools/startup/autostart` loads it.
