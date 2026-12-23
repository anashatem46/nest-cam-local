# Standalone native HomeKit targets

This directory builds two single-process C accessories using [Apple HomeKit ADK](https://github.com/apple/HomeKitADK) and Mbed TLS 2.28.10 (with no go2rtc or runtime FFmpeg dependency):

1. `nest-hap` (TCP 51928, category 5): minimal virtual light (`Nest Native Dev`) for pairing and control validation.
2. `nest-hap-cam` (TCP 51930, category 17): standalone IP camera (`Nest Native Cam`) exposing two `CameraRTPStreamManagement` services, `Microphone` (`Mute`), encrypted `POST /resource` JPEG snapshots, RFC 3711 SRTP/SRTCP via [Cisco libsrtp 2.6.0](https://github.com/cisco/libsrtp) (Mbed TLS backend, AES-128 & AES-256), a 30 fps synthetic Constrained Baseline H.264 stream routed through `homekit/media/relay.c` and `homekit/media/session.c`, and a 16 kHz Opus synthetic microphone stream (20 ms LAN / 60 ms packed LTE) gated by `Microphone.Mute`.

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

## Integration and rollback (A0005 embedded readiness)

**No physical camera deployment is authorized without explicit owner approval.** Never touch Camera 1, the HiLook DVR, `local_start.sh`, `ie_auto.sh`, `nest_rtsp`, `nest_onvif`, GPIO 42, or rootfs during a trial.

### Pre-trial qualification gates
1. **Emulation & kernel check:** Run the static ARMv6 binary under ARM1176 QEMU when available, then qualify Linux 2.6.38.8 on an authorized target unit (read-only checks: `uname -a`, `/proc/meminfo`, `df -k /mnt/dropcam /tmp`, `/proc/sys/kernel/random/entropy_avail`, `/proc/net/igmp`, UDP 5353 availability).
2. **Entropy check:** `state.c` seeds Mbed TLS CTR_DRBG from `open("/dev/random", O_RDONLY | O_NONBLOCK)` and exits on insufficient entropy (`short read`). Confirm `entropy_avail >= 384` bits on the target kernel before pairing, or adapt seeding only after reviewing kernel RNG behavior.
3. **Resource budget:** `nest-hap-cam` is `417,332` B on disk (~9.5% of historical 4.3 MiB free flash) and `1.17` MiB `PT_LOAD` MemSiz (<1% of 132 MiB RAM; Intel live iPhone streaming RSS was `1.26` MiB). Stage in `/tmp` tmpfs first (0 flash writes) before any persistent flash installation.

### Reversible temporary trial & rollback
1. **Stage in `/tmp` only (no startup hooks, no flash writes):** Copy only the SHA-256-verified ARMv6 `nest-hap-cam` binary to `/tmp/nest-hap-trial/nest-hap-cam` (`0700`) and initialize a dedicated temporary state dir `/tmp/nest-hap-trial/state` (`0700`) via `--init`. Record the trial PID, `/proc/<PID>/exe`, and baseline `nest_rtsp`/`nest_onvif` PIDs and RSS.
2. **Run bounded trial:** Launch on the target's private Wi-Fi IPv4 with `--enroll`, pair once in Apple Home, verify snapshot, live video, audio, and RSS/CPU/DVR continuity. Stop immediately on any watchdog, kernel, RAM, or RTSP/DVR anomaly.
3. **Clean rollback (zero encoder restart):** Remove only the temporary test accessory in Apple Home (confirming `nest-hap-cam` exits `0`), or send `SIGTERM` strictly to the verified trial PID after checking `/proc/<PID>/exe`. Confirm TCP `51930`, ephemeral SRTP UDP sockets, and `_hap._tcp` mDNS advertisements are gone, then remove `/tmp/nest-hap-trial`. Verify `nest_rtsp`, `nest_onvif`, `local_start.sh`, `ie_auto.sh`, and `/mnt/dropcam` checksums/PIDs are unchanged. Never restart `nest_rtsp` or reboot to roll back. See also [deployment plan](../../HOMEKIT_DEPLOYMENT.md) and [rollback record](../../HOMEKIT_ROLLBACK.md).

## Checkpoint measurements

- **Intel `nest-hap` (light):** 302,120 bytes, `libSystem` only. Loopback Peak RSS 2.40–2.49 MiB. Passed full controller suite, LAN mDNS, and full physical iPhone Apple Home acceptance (pairing, encrypted toggle, stop "No Response", restart reconnect without `--enroll`, clean `exit 0` on pairing removal; macOS firewall was off during iPhone run).
- **Intel `nest-hap-cam` (camera):** 418,080 bytes, `libSystem` only. Loopback Peak RSS 2,936,832 bytes (2.80 MiB) across snapshots + repeated video/audio SRTP sessions. Passed `ci=17` discovery, plaintext 470 denial (`/accessories` & `/resource`), Pair Setup, encrypted `POST /resource` 12,227 B JPEG snapshot, `SetupEndpoints` write-response (`r:true`) & readback, disabled-SRTP rejection, independent RFC 3711 AES-128 (20 ms Opus) & AES-256 (60 ms packed Opus) SRTP video+audio decryption + HMAC-SHA1-80 verification, video & audio SRTCP Sender Reports, H.264 SPS/PPS/IDR/FU-A/P-frame depacketization via `relay.c`, `Microphone.Mute` gating, inbound SRTCP RR keepalive, suspend/resume, repeated sessions & abrupt HAP disconnect cleanup via `session.c` with 0 UDP socket leaks, paired restart snapshot, pairing removal `exit 0`, and LAN mDNS (`ci=17`, port 51930). **Physical iPhone live acceptance passed** for pairing, encrypted HAP session, and live moving 30 fps H.264 video (`1.24–1.26` MiB live RSS on Mac). Physical iPhone unmuted Opus audio tone check pending restart with updated binary.
- **ARMv6 `nest-hap`:** 313,692 bytes, SHA-256 `fe8e6f3d880c39483b2a50300bc1ad1fe51dcac6f74d427f20b82221578b8745`, `PT_LOAD` MemSiz 900.3 KiB.
- **ARMv6 `nest-hap-cam`:** 417,332 bytes, ELF32 ARMv6 EABI5 soft-float (`0x5000200`), static, non-executable stack, SHA-256 `9b753d20fe0bd226d3b914957a4f0e598c68532425ef1db67154a4a32a6416a8`. Sections: `.text` 311,692 B, `.rodata` 94,844 B, `.data` 1,000 B, `.bss` 811,184 B (`PT_LOAD` MemSiz 1,229,972 B / 1,201.1 KiB). Static audit (`audit-arm.py`) verified 0 forbidden ARMv7/VFP/unknown instructions across 77,943 disassembled lines, 0 `pthread`/`clone` symbols across 135 ARM object files, and only fallback-verified or ARM-private syscalls above Linux 2.6.38 (`397`, `403`, `983045`).
- **Pending:** physical iPhone unmuted Opus audio verification on updated `nest-hap-cam`, ARM1176 QEMU execution (no local `qemu-arm`, Docker daemon stopped), Linux 2.6.38.8 `/dev/random` nonblocking entropy qualification, firewall-enabled LAN acceptance, and future owner-authorized live RTSP ingest integration.
