# Changelog

All fork-specific changes are tracked relative to upstream [`hcampbell98/nest-cam-local`](https://github.com/hcampbell98/nest-cam-local).

## Unreleased (Fork Branches)

### `develop`
- Integrated `fix/rtsp-digest-compatibility`: HiLook and LIVE555/VLC RTSP Digest URI compatibility for `DESCRIBE` and `/stream1` receive-track `SETUP`, absolute SDP controls, and userinfo stripping, with regression suite `tests/test_digest.py`.
- Integrated `fix/alsa-mixer-controls`: Use ALSA simple mixer control names (`'ALC Enable'`, `'Capture PGA'`) in `local_start.sh` and `web/src/flasher/payload.ts` and preserve stderr diagnostics.
- Added fork documentation (`PROJECT_OVERVIEW.md`, `DEVELOPMENT.md`, `BRANCH_STRATEGY.md`, `ROADMAP.md`, `SECURITY.md`, `CONTRIBUTING.md`, `AGENTS.md`), sanitized templates, and expanded `.gitignore`.

### `candidate/a0005`
- Reconstructed the Gen 1 Nest Cam Indoor (`A0005`, `hwver=4`) source lineage on `v1.2.1-local`: hardware-gated GPIO 42 BT reset, WM8974 mixer initialization, 2 s ALSA capture buffer, 5 ms speaker onset ramp, ordered IAV teardown, NV12 JPEG strip optimization, ONVIF Push events, and HiLook/LIVE555 RTSP Digest fix.

### `feature/native-homekit`
- Added sanitized Mac `go2rtc` HomeKit prototype (`homekit/camera.js`, `startup.js`, `pairing.js`) with Unix-socket HTTP isolation, QR generation, and automated tests.
- Added freestanding ARMv6 media relay (`homekit/media/relay.c`), session lifecycle (`session.c`), talkback packetizer (`talkback.c`), and offline ONVIF-to-HAP motion fixtures (`homekit/events/`).
