# Hardware Compatibility Reference

| Device | `hwver` | SoC / Kernel / Libc | Audio Codec | Status |
| --- | --- | --- | --- | --- |
| Gen 1 Nest Cam Outdoor | `5` | Ambarella A5s (ARMv6 soft-float), Linux 2.6.38.8, glibc 2.13 | WM8974 | Upstream supported (`main`, `v1.2.2-local`) |
| Gen 1 Nest Cam Indoor (`A0005`) | `4` | Ambarella A5s (ARMv6 soft-float), Linux 2.6.38.8, glibc 2.13 | WM8974 | Candidate source on `candidate/a0005`; GPIO 42 + left-slot mic upstream in PR #8 |

Both models share the AR6233 Bluetooth/WM8974 I2S clock dependency resolved by asserting GPIO 42 (`BT_RST_L`) low at boot.
