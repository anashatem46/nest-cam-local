# Standalone native HomeKit targets

This directory builds two single-process C accessories using [Apple HomeKit ADK](https://github.com/apple/HomeKitADK) and Mbed TLS 2.28.10 (with no go2rtc or runtime FFmpeg dependency):

1. `nest-hap` (TCP 51928, category 5): minimal virtual light (`Nest Native Dev`) for pairing and control validation.
2. `nest-hap-cam` (TCP 51930, category 17): standalone IP camera (`Nest Native Cam`) exposing two `CameraRTPStreamManagement` services, `Microphone`, encrypted `POST /resource` JPEG snapshots, RFC 3711 SRTP/SRTCP via [Cisco libsrtp 2.6.0](https://github.com/cisco/libsrtp) (Mbed TLS backend, AES-128 & AES-256), and a 30 fps synthetic Constrained Baseline H.264 stream routed through `homekit/media/relay.c` and `homekit/media/session.c`.

Builds verify archive digests and generate adapted copies and synthetic H.264/JPEG fixture headers under the ignored `homekit/build/native` directory. The ADK is archived and Mbed TLS 2.28.10 is a legacy dependency. Review maintenance, security and licenses before any deployment.

## Reproduce on an Intel Mac

From the project root with Python 3.11, Clang, Node 20 and FFmpeg (for build-time fixture generation) available, run

```sh
cd homekit
python3.11 native/build.py
npm install --prefix build/native/controller --ignore-scripts --no-audit --no-fund hap-controller@0.10.2 dns-packet@5.6.1
NEST_MEASURE=1 node native/test.js
NEST_MEASURE=1 node native/test-camera.js
python3.11 -m venv build/native/py
build/native/py/bin/pip install ziglang==0.13.0
build/native/py/bin/python native/build.py arm
python3.11 native/audit-arm.py
node native/test-lan-mdns.js "$(ipconfig getifaddr en0)"
node native/test-lan-mdns.js "$(ipconfig getifaddr en0)" cam
```

The controller runs only in tests. Loopback uses TCP 51928/UDP 51929 (`nest-hap`) and TCP 51930/UDP 51931 (`nest-hap-cam`). LAN mode listens on the selected private IPv4 address for TCP and joins IPv4 mDNS on UDP 5353. The responder publishes PTR, SRV, TXT and A records. It lacks full conflict probing and known-answer suppression. Verify multicast separately.

## Manual Apple Home acceptance

On a trusted isolated LAN, from `homekit`, initialize a separate private directory once (`~/.nest-native-dev` for the light, `~/.nest-native-cam` for the camera). Keep displayed codes private and leave `~/.nest-hap-synthetic` untouched.

```sh
bin=build/native/intel/nest-hap-cam
state="$HOME/.nest-native-cam"
"$bin" "$state" --init
"$bin" "$state" "$(ipconfig getifaddr en0)" --enroll
```

Browse with `dns-sd -B _hap._tcp local.`. Add **Nest Native Cam** in Apple Home with the printed 8-digit code within five minutes. Verify the JPEG preview snapshot, open live view to confirm moving H.264 video, close and reopen live view to verify repeated sessions, restart without `--enroll` to confirm paired reconnect, and remove only the test camera when finished.

The store is a private, versioned binary snapshot with SHA-256 corruption detection, a directory lock and synced atomic replacement. It contains secrets. No encryption at rest or rollback protection is provided. The Linux build seeds Mbed TLS CTR_DRBG from nonblocking `/dev/random` and exits on insufficient input. Check entropy, kernel compatibility, syscall and threading behavior before a trial.

## Integration and rollback

First run the ARM artifact in isolation under ARM1176 emulation, then qualify the actual kernel separately. Verify available RAM, flash, multicast and recovery access under explicit authorization. Stage only a verified temporary executable and fresh per-device test state with no startup hook. Measure RSS, CPU, entropy, pairing and reconnect with the Mac lab stopped. Stop on errors or service impact. Remove the test accessory, terminate only the verified trial PID, confirm sockets and advertisement disappear, and remove only approved trial files. Leave existing services, boot files and production identities unchanged.

## Checkpoint measurements

- **Intel `nest-hap` (light):** 302,120 bytes, `libSystem` only. Loopback Peak RSS 2.40–2.49 MiB. Passed full controller suite, LAN mDNS, and full physical iPhone Apple Home acceptance (pairing, encrypted toggle, stop "No Response", restart reconnect without `--enroll`, clean `exit 0` on pairing removal; macOS firewall was off during iPhone run).
- **Intel `nest-hap-cam` (camera):** 409,680 bytes, `libSystem` only. Loopback Peak RSS 2,887,680 bytes (2.75 MiB) across snapshots + repeated SRTP sessions. Passed `ci=17` discovery, plaintext 470 denial (`/accessories` & `/resource`), Pair Setup, encrypted `POST /resource` 12,227 B JPEG snapshot, `SetupEndpoints` write-response (`r:true`) & readback, disabled-SRTP rejection, live RFC 3711 SRTP AES-128 & AES-256 decryption + HMAC-SHA1-80 verification, SRTCP Sender Reports, H.264 SPS/PPS/IDR/FU-A/P-frame depacketization via `relay.c`, inbound SRTCP RR keepalive, suspend/resume, repeated sessions with 0 UDP socket leaks, abrupt HAP disconnect cleanup via `session.c`, paired restart snapshot, pairing removal `exit 0`, and LAN mDNS (`ci=17`, port 51930). Physical iPhone live video acceptance pending owner test.
- **ARMv6 `nest-hap`:** 313,692 bytes, SHA-256 `fe8e6f3d880c39483b2a50300bc1ad1fe51dcac6f74d427f20b82221578b8745`, `PT_LOAD` MemSiz 900.3 KiB.
- **ARMv6 `nest-hap-cam`:** 411,220 bytes, ELF32 ARMv6 EABI5 soft-float (`0x5000200`), static, non-executable stack, SHA-256 `06b9db78ac06d06bf1e2c62ece2822fffdfbd55387adfdab8d6df928a927f8e8`. Sections: `.text` 309,492 B, `.rodata` 90,972 B, `.data` 1,000 B, `.bss` 809,864 B (`PT_LOAD` MemSiz 1,220,464 B / 1,191.9 KiB). Static audit (`audit-arm.py`) verified 0 forbidden ARMv7/VFP/unknown instructions across 77,393 disassembled lines, 0 `pthread`/`clone` symbols across 135 ARM object files, and only fallback-verified or ARM-private syscalls above Linux 2.6.38 (`397`, `403`, `983045`).
- **Pending:** physical iPhone camera snapshot/video test, microphone audio integration into `nest-hap-cam`, ARM1176 QEMU execution (no local `qemu-arm`, Docker daemon stopped), Linux 2.6.38.8 `/dev/random` nonblocking entropy qualification, and firewall-enabled LAN acceptance.
