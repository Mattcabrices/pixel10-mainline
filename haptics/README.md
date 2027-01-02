# Vibration: CS40L27B, revision B2

The Pixel 10 Pro XL has a newer revision (B2) of the vibration chip than the driver knew. Its built-in firmware keeps its state at
different addresses, so the old driver read the wrong place, decided the chip was not ready and gave up.

| File | What it is |
|---|---|
| `cs40l26-vibra-cs40l27b-b2.patch` | Picks the right addresses by chip revision, and keeps the same start-up checks |
| `mustang-haptics.dtso` | The chip name and interrupt wiring for this phone |

**Result:** the driver loads, the chip's firmware runs, and buzz commands are accepted, also right after a restart.
Three half-second buzzes at half strength were felt on one phone. Other strengths and effects are not tested. It also needs Cirrus Logic's `cs40l26.wmfw` and `cs40l26.bin` from the phone's stock files (not included).
The addresses come from the CS40L26 driver in Google's released kernel sources.
