# HomeKit Prototype Verification Record

## Verified Capabilities (Mac Prototype & Offline Fixtures)

1. **Synthetic Accessory Lifecycle**: Passed `startup.test.js` (Node 18 & Node 20), `check.js` (QR fields, pairing persistence, unsafe config rejection, 90 H.264 frames + 151 Opus packets + JPEG), `media/check.sh` (ASan/UBSan + ARMv6 object compilation), `media/decode.py` (30-frame pixel-exact YUV420p replay), `media/check-talkback.py` (20 PCMU RTP frames), `events/check.py` (ONVIF C formatter -> HAP event frames), and `bench.py` (60 s Opus/AAC CPU + 6-fragment fMP4 structure).
2. **Apple Home Pairing & Live View (Mac-Hosted)**: Confirmed on macOS with `go2rtc` `1.10.0`: iPhone Pair Setup, Pair Verify reconnect after restart, synthetic video/audio playback, and live Camera RTSP video + microphone (H.264 passthrough + PCMU-to-Opus) with verified teardown (zero residual FFmpeg or RTSP connections after closing Apple Home).
3. **ARMv6 Cross-Compilation Artifacts**: `replay.arm` builds as a freestanding static ELF32 ARM EABI5 soft-float binary (`0x5000200`, `Tag_CPU_arch: v6`, non-executable stack).

## Not Yet Verified / Pending

- macOS Application Firewall enabled end-to-end playback test (initial pairing/live view ran with Mac firewall disabled).
- Live Apple Home speaker backchannel and live HomeKit `MotionDetected` push notifications.
- Standalone on-device ARMv6 HAP + SRTP daemon and HomeKit Secure Video (HKSV).
