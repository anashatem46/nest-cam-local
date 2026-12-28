# Apple HomeKit Prototype (`feature/native-homekit`)

Experimental HomeKit work for Gen 1 Nest Cam Local.

## Current Status Summary

| Scope | Status | Notes |
| --- | --- | --- |
| **Mac-hosted prototype (`go2rtc` + `homekit/camera.js`)** | **Verified on Intel macOS** | Bonjour `_hap._tcp` discovery, iPhone Apple Home pairing, encrypted Pair Verify reconnect, synthetic 720p H.264 + Opus streaming, and live read-only Camera 1 RTSP H.264 + PCMU-to-Opus streaming with clean resource teardown confirmed. |
| **Offline ARMv6 media & events C components** | **Unit/fixture verified** | `homekit/media/` (H.264 AU relay, session lifecycle, Opus-to-PCMU talkback packetizer) and `homekit/events/` (ONVIF PullMessages-to-HAP event reducer) pass ASan/UBSan and compile to freestanding ARMv6 soft-float objects. |
| **Standalone ARMv6 camera** | **Experimental** | RAM-only Indoor A0005 trials covered Apple Home video, microphone and Talk. The half-duplex burst-recovery profile was preferred in the recorded comparison. |
| **Motion and DVR coexistence** | **Simulated** | Encrypted event subscriptions, filtering, reconnects and resource guard behavior have loopback coverage. Physical DVR coexistence still needs validation. |
| **Persistent installation** | **Experimental** | Local simulation exercises installation, upgrade and rollback. Keep per-device pairing files outside Git. |
| **HomeKit Secure Video** | **Future work** | Synthetic fragmented MP4 tests cover container structure only. |

## Native development

Start with the [native build guide](../../homekit/native/README.md). Fixture generation uses FFmpeg from PATH with libopenh264 and libopus. The [burst recovery report](../../homekit/native/BURST_RECOVERY.md) describes the earlier hardware trials. Those measurements apply to the recorded builds. The public RTSP build applies the adaptive bitrate changes to this branch’s RTSP baseline.

Run the offline checks from the repository root after building the host and ARM camera targets and installing the controller test dependencies. The installer simulation needs an ARM RTSP build supplied through `RTSP_BIN`.

```sh
python3 homekit/native/test-burst.py
bash homekit/native/test-supervisor.sh
bash homekit/native/test-rtsp-rollback.sh
RTSP_BIN="$PWD/nest_rtsp/nest_rtsp" bash homekit/install/test-install-lifecycle.sh
```

See the [experimental installation runbook](../../homekit/install/PERMANENT_INSTALL_RUNBOOK.md) and the [WebUSB provisioning proposal](WEB_FLASHER_DESIGN.md). The proposal describes future browser work.

## Mac prototype configuration

- `NEST_HAP_STATE`: State directory for private `go2rtc.yaml`, `setup.png`, and `camera1-rtsp.json` (default `~/.local/state/nest-homekit`, mode `0700`).
- `GO2RTC_BIN`: Path to pinned `go2rtc` binary (default `/usr/local/bin/go2rtc`).
- `NEST_FFMPEG_DIR`: Directory containing `ffmpeg` and `ffprobe` with `libopenh264` and `libopus` (default `/usr/local/bin`).
- `NEST_FFMPEG_LIB_DIR`: Optional `DYLD_LIBRARY_PATH` override for bundled FFmpeg dylibs.
- `NEST_DIGEST_TEST_DIR`: Directory containing `test_digest.py` for `homekit/digest.py` (default `../tests`).

See [Architecture](ARCHITECTURE.md), [Research](RESEARCH.md), [Implementation](IMPLEMENTATION.md), [Test Results](TEST_RESULTS.md), [Deployment Plan](DEPLOYMENT.md), and [Rollback](ROLLBACK.md).
