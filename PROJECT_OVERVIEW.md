# Nest Cam Local — Fork Overview

This repository is a public fork of [`hcampbell98/nest-cam-local`](https://github.com/hcampbell98/nest-cam-local) (MIT License, Copyright (c) 2026 Harrison Campbell).

## Purpose of This Fork

1. **Preserve Upstream Compatibility (`main`)**: Track `hcampbell98/nest-cam-local` cleanly without mixing experimental or hardware-specific changes into `main`.
2. **Prepare Focused Upstream Contributions**: Maintain independent, self-contained topic branches rebased cleanly on `upstream/main` (`v1.2.2-local`).
3. **Preserve Verified Indoor Hardware Work (`candidate/a0005`)**: Maintain reproducible source for Gen 1 Nest Cam Indoor (`A0005`, `hwver=4`, WM8974 codec) with HiLook NVR compatibility, ONVIF Push notifications, and RTSP Digest fixes.
4. **Develop Experimental Apple HomeKit Integration (`feature/native-homekit`)**: Host Mac-based `go2rtc` reference prototyping and freestanding ARMv6 media/event C components while keeping experimental code isolated from production camera firmware.

## Feature Status Matrix

| Area | Upstream (`main`) | Fork `develop` | `candidate/a0005` | `feature/native-homekit` |
| --- | --- | --- | --- | --- |
| 1080p H.264 RTSP, ABR, Night Vision, PullPoint | Shipped (`v1.2.2-local`) | Inherited | Inherited (`v1.2.1-local` base) | Inherited |
| GPIO 42 BT reset, left-slot mic, 1s capture, `--snapshot-interval` | Shipped (PR #8) | Inherited | 2s capture + gated GPIO 42 | Inherited |
| ALSA simple mixer names (`fix/alsa-mixer-controls`) | Pending PR | Integrated | Different mixer defaults | Inherited |
| HiLook / LIVE555 RTSP Digest URI fix (`fix/rtsp-digest-compatibility`) | Pending PR | Integrated | Integrated | Inherited |
| ONVIF Push events (`feat/onvif-push-events`) | Pending review | Held in topic branch | Integrated | Inherited |
| ONVIF Media1 ProfileToken validation (`fix/onvif-profile-validation`) | Pending review | Held in topic branch | Not present | Inherited |
| NV12 JPEG strip cache & speaker onset ramp | Pending benchmarks | Held in topic branches | Integrated | Inherited |
| Mac HomeKit prototype (`go2rtc` + iPhone Home pairing/live view) | Not present | Not integrated | Not present | Verified on Mac |
| Standalone on-camera ARMv6 HomeKit / HKSV | Not present | Not present | Not present | Not implemented |

## Credits & Attribution

- **Harrison Campbell (`hcampbell98`)**: Original `nest-cam-local` author and upstream maintainer.
- **`@jadn123`**: Identified shared AR6233/WM8974 I2S clock contention (GPIO 42), WM8974 attenuation defaults, and original snapshot-interval / capture-buffering patches (Issue #6).
- **`@6twenty`**: Corroborated Outdoor (`hwver=5`) audio findings and reported the `amixer sset` simple-mixer control name issue (Issue #6).
- **`Thomas-Vos`**: macOS WebUSB archive filter fix (PR #4).
- **Upstream tools**: `Dropcam-Rooter`, `gopro-usb-tools`, `Dropbear SSH`.
