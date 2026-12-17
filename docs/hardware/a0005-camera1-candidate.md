# Nest Cam Indoor (A0005 / hwver 4) Candidate Implementation

This branch (`candidate/a0005`) preserves the historical source lineage associated with the working Nest Cam Indoor (`A0005`, `hwver=4`, WM8974 audio codec) installation prior to upstream PR #8 (`v1.2.2-local`).

## Why `candidate/a0005` (Not Yet `stable/a0005`)

1. Retained deployment logs record verified on-device SHA-256 checksums for the running binaries and startup script:
   - `nest_rtsp`: `8c50f95a5cb6dfdb92ba5a5cea12a22304fde1e461734ccac0df9c2e12664352` (67,312 bytes)
   - `nest_onvif`: `b67f6cf32c90d6a68a6683a4d2b4dec6a6ef390681a95280ffa877a694f78b82` (83,768 bytes)
   - Deployed LED-preserving `local_start.sh` variant: `926881a91d6267a9798ac9a5f68ffc1d64fe8ad718aff859d90a0f203dbe00ae`
2. In the local repository, `local_start.sh` (`6d3fd90d...`) omits the two green-LED `lp5521:channel1` brightness lines and defaults `MIRROR_MODE=3` (which `/mnt/dropcam/camera.conf` can override per unit).
3. A fresh clean-room ARMv6 build from this exact reconstructed tree against the glibc 2.13 sysroot has not yet been bit-for-bit compared against those retained deployment binaries.

## Verified Feature Set on This Candidate

- Hardware-gated GPIO 42 (`BT_RST_L`) low assertion at boot for `hwver=4` before sensor/IAV initialization.
- WM8974 mixer initialization (`PCM 255`, `Speaker 57`, zero-crossing, configurable capture overrides).
- Left-channel microphone extraction (`MIC_CH_LEFT`), 2,000 ms ALSA capture buffer in 20 ms periods, and monotonic sample-counted audio RTP clock.
- On-demand JPEG snapshots (`--snapshot-interval 0` in `local_start.sh`, `SIGUSR1` from `/snapshot.jpg`) plus cached 16-row NV12-to-JPEG strip reads.
- Speaker backchannel buffering (`800 ms` ALSA ring, `400 ms` user queue), 5 ms onset ramp, and ordered IAV teardown (`STOP_ENCODE -> ENTER_IDLE -> audio_close`).
- RTSP Digest URI compatibility for HiLook NVRs and LIVE555/VLC (`nest_rtsp/nest_rtsp.c`).
- ONVIF WS-BaseNotification Push event delivery alongside PullPoint (`nest_onvif/nest_events.c`).

## Hardware Notes

- Ambarella A5s, ARMv6 soft-float, Linux 2.6.38.8, glibc 2.13.
- Single-threaded `select()` event loops in `nest_rtsp` and `nest_onvif` (`no libpthread`).
- Requires `/mnt/dropcam/onvif.conf` (`0600`) for authenticated RTSP/ONVIF and speaker backchannel.
