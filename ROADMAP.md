# Project Roadmap

## Completed / Verified

- **Upstream `v1.2.2-local` (PR #8)**: GPIO 42 Bluetooth reset, left-slot mic extraction, 1 s ALSA capture buffer, and `--snapshot-interval`.
- **Upstream Contribution Wave 1**: RTSP Digest URI compatibility (`fix/rtsp-digest-compatibility`) and ALSA simple mixer names (`fix/alsa-mixer-controls`) tested and ready.
- **Indoor `A0005` Camera Candidate**: Verified working RTSP, HiLook DVR compatibility, two-way audio, and ONVIF Push notifications documented on `candidate/a0005`.
- **Mac HomeKit Prototype**: Apple Home discovery, pairing, reconnect, synthetic streaming, and live Camera 1 RTSP video/mic streaming verified on macOS (`feature/native-homekit`).

## In Progress / Next Milestones

1. **Upstream PR Wave 1**: Submit `fix/alsa-mixer-controls` and `fix/rtsp-digest-compatibility` upstream after final remote verification.
2. **Upstream PR Wave 2 Corrections**: Resolve scoped XML parsing / HTTP fault mapping in `fix/onvif-profile-validation` and credential/retry/isolation fixes in `feat/onvif-push-events`.
3. **Hardware Benchmarks**: Run isolated ARM1176 `MAP_DSP` benchmarks for `perf/jpeg-snapshot` and acoustic onset A/B testing for `fix/speaker-onset-ramp`.
4. **HomeKit Prototype Next Steps**:
   - Validate macOS firewall-enabled live view & reconnect.
   - Integrate synthetic HAP speaker characteristic + `MotionDetected` event notifications on Mac.
5. **Future On-Device ARMv6 HomeKit (Research / Long-Term)**:
   - Select and verify a C HAP + libsrtp stack compatible with Linux 2.6.38.8 and glibc 2.13.
   - Qualify CPU, RAM, entropy, and NVR coexistence before any camera trial.
   - HKSV remains a separate future phase requiring continuous prebuffering and HDS.
