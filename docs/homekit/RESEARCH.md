# Native HomeKit Feasibility & Runtime Research

## Kernel & Toolchain Constraints

- Target: Ambarella A5s (ARMv6 soft-float), Linux 2.6.38.8, glibc 2.13.
- Go `1.24+` requires Linux `3.2+` (and `go2rtc` `1.11.0` requires Go `1.26.0`), ruling out current Go builds on the camera's kernel.
- Stock 2.6.38.8 exhibits a `futex_wait` kernel oops under threaded runtimes; `nest_rtsp` and `nest_onvif` both use single-threaded `select()` loops without `libpthread`.

## Evaluated Stacks

| Stack | License | Assessment |
| --- | --- | --- |
| `go2rtc` (`1.10.0` / `1.11.0`) | MIT | Effective Mac reference accessory (H.264 passthrough + Opus); unsuitable for on-device 2.6.38.8 kernel. |
| `brutella/hap` (`v0.0.35`) | Apache-2.0 | Same Go kernel floor; no turnkey Nest audio/talkback/HKSV stack. |
| `HAP-NodeJS` (`v2.3.1`) | Apache-2.0 | Useful HAP/HKSV protocol reference; no supported ARMv6/glibc 2.13 Node runtime. |
| `Apple HomeKitADK` | Apache-2.0 | Archived Oct 2025; C pairing/platform abstraction exists, but requires full ownership of SRTP, codecs, and camera state machines. |
| `HAP-python` (`v5.2.0`) | Apache-2.0 | Host reference only; interpreter footprint unsuitable for embedded target. |

## Apple Home Hub & HKSV Distinction

- Single-LAN pairing, live view, and snapshots work with an iPhone without a home hub.
- Remote access, notifications, automations, and HomeKit Secure Video (HKSV) require an Apple TV or HomePod home hub.
- HKSV requires continuous >=4 s GOP-aligned prebuffering, HomeKit Data Stream (HDS), and encrypted fragmented MP4 delivery—separate from live HAP streaming.
