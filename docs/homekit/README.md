# Apple HomeKit Prototype (`feature/native-homekit`)

Experimental HomeKit work for Gen 1 Nest Cam Local.

## Current Status Summary

| Scope | Status | Notes |
| --- | --- | --- |
| **Mac-hosted prototype (`go2rtc` + `homekit/camera.js`)** | **Verified on Intel macOS** | Bonjour `_hap._tcp` discovery, iPhone Apple Home pairing, encrypted Pair Verify reconnect, synthetic 720p H.264 + Opus streaming, and live read-only Camera 1 RTSP H.264 + PCMU-to-Opus streaming with clean resource teardown confirmed. |
| **Offline ARMv6 media & events C components** | **Unit/fixture verified** | `homekit/media/` (H.264 AU relay, session lifecycle, Opus-to-PCMU talkback packetizer) and `homekit/events/` (ONVIF PullMessages-to-HAP event reducer) pass ASan/UBSan and compile to freestanding ARMv6 soft-float objects. |
| **HomeKit motion notifications & talkback in Apple Home** | **Offline fixtures only** | Tested in memory against ONVIF/RTSP C code; not yet wired into a live Apple Home speaker service or evented `MotionDetected` characteristic. |
| **Standalone on-camera ARMv6 HomeKit service** | **Not implemented** | Linux 2.6.38.8 kernel constraints exclude modern Go (`1.24+` requires Linux `3.2+`); requires a single-threaded C/native HAP + SRTP implementation and full camera qualification. |
| **HomeKit Secure Video (HKSV)** | **Not implemented** | Only synthetic fragmented MP4 container structure checks exist (`homekit/bench.py`). |

## Configuration Environment Variables

- `NEST_HAP_STATE`: State directory for private `go2rtc.yaml`, `setup.png`, and `camera1-rtsp.json` (default `~/.local/state/nest-homekit`, mode `0700`).
- `GO2RTC_BIN`: Path to pinned `go2rtc` binary (default `/usr/local/bin/go2rtc`).
- `NEST_FFMPEG_DIR`: Directory containing `ffmpeg` and `ffprobe` with `libopenh264` and `libopus` (default `/usr/local/bin`).
- `NEST_FFMPEG_LIB_DIR`: Optional `DYLD_LIBRARY_PATH` override for bundled FFmpeg dylibs.
- `NEST_DIGEST_TEST_DIR`: Directory containing `test_digest.py` for `homekit/digest.py` (default `../tests`).

See [Architecture](ARCHITECTURE.md), [Research](RESEARCH.md), [Implementation](IMPLEMENTATION.md), [Test Results](TEST_RESULTS.md), [Deployment Plan](DEPLOYMENT.md), and [Rollback](ROLLBACK.md).
