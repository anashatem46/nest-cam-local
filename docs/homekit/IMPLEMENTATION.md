# HomeKit Prototype Implementation Guide

## Host Offline Verification

From `homekit/`:

```sh
npm ci --offline --ignore-scripts --no-audit --no-fund
sh check-intel.sh
sh check.sh
```

- `build.sh`: Compiles `replay` (host) and `replay.arm` (freestanding static ARMv6 soft-float ELF via Clang + `ld.lld`).
- `check.js`: Verifies identity generation, HAP QR payload encoding (`X-HM://`), pairing persistence across IP changes, strict file permission checks (`0700`/`0600`), unsafe route rejection, and offline FFmpeg H.264/Opus/JPEG pipeline invariants.
- `startup.test.js`: Verifies TCP-only LAN readiness, Unix-socket private HTTP probes, `ECONNRESET` retry bounds, and redacted log filtering under Node HTTP serialization.
- `media/check.sh`: Runs ASan/UBSan tests on `relay.c` and `session.c` and compiles ARMv6 soft-float objects (`relay.o`, `session.o`, `talkback.o`).
- `media/check-talkback.py`: Encodes Opus via FFmpeg, decodes to 8 kHz mono PCMU, packetizes 20 RTP frames, and verifies byte-for-byte acceptance by the speaker receiver.
- `events/check.py`: Compiles `fixture.c` against `nest_onvif/nest_events.c` and verifies `MotionState` initialization, deduplication, stale rejection, and `EVENT/1.0` HAP framing.

## Running the Mac Synthetic Prototype

1. Set `GO2RTC_BIN`, `NEST_FFMPEG_DIR` (and `NEST_HAP_STATE` if desired).
2. On a trusted private LAN with Bonjour multicast available:
   ```sh
   node homekit/camera.js <MAC_LAN_IPV4>
   ```
3. Open `<NEST_HAP_STATE>/setup.png` locally and scan the QR code in Apple Home. Never commit or share `go2rtc.yaml`, `setup.png`, or `camera1-rtsp.json`.

## Optional Read-Only Camera RTSP Mode

Create `<NEST_HAP_STATE>/camera1-rtsp.json` with mode `0600` (`{"host":"<CAMERA_IP>","username":"...","password":"..."}`, see `examples/homekit-camera.example.json`), verify with `node homekit/camera.js <MAC_LAN_IPV4> --check-camera1`, and run `--camera1`. Audio backchannel remains disabled (`#backchannel=0`).
