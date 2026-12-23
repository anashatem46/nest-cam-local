# Standalone native HomeKit targets

This directory builds two single-process C accessories using [Apple HomeKit ADK](https://github.com/apple/HomeKitADK) and Mbed TLS 2.28.10 (with no go2rtc or runtime FFmpeg dependency):

1. `nest-hap` (TCP 51928, category 5): minimal virtual light (`Nest Native Dev`) for pairing and control validation.
2. `nest-hap-cam` (TCP 51930, category 17): standalone IP camera (`Nest Native Cam`) exposing two `CameraRTPStreamManagement` services, `Microphone` (`Mute`), `MotionSensor` (`MotionDetected` via optional `--motion-file <path>` parsed by `homekit/media/relay.c`), encrypted `POST /resource` JPEG snapshots, RFC 3711 SRTP/SRTCP via [Cisco libsrtp 2.6.0](https://github.com/cisco/libsrtp) (Mbed TLS backend, AES-128 & AES-256), synthetic H.264/Opus fallback, and an opt-in single-threaded RFC 2617 HTTP Digest RTSP TCP interleaved client (`--rtsp <0600-conf>`) that passes H.264 through `homekit/media/relay.c` without video transcoding and converts 8 kHz G.711 PCMU to 16 kHz Opus in-process via fixed-point [Xiph libopus 1.5.2](https://github.com/xiph/opus) (`FIXED_POINT=1`).

Builds verify archive digests and generate adapted copies and synthetic H.264/JPEG fixture headers under the ignored `homekit/build/native` directory. The ADK is archived and Mbed TLS 2.28.10 is a legacy dependency. Review maintenance, security and licenses before any deployment.

## Reproduce on an Intel Mac

From the project root with Python 3.11, Clang, Node 20 and FFmpeg (for build-time fixture generation) available, run

```sh
cd homekit
python3.11 native/build.py
npm install --prefix build/native/controller --ignore-scripts --no-audit --no-fund hap-controller@0.10.2 dns-packet@5.6.1
NEST_MEASURE=1 node native/test.js
NEST_MEASURE=1 node native/test-camera.js
NEST_MEASURE=1 node native/test-rtsp-ingest.js
python3.11 -m venv build/native/py
build/native/py/bin/pip install ziglang==0.13.0
build/native/py/bin/python native/build.py arm
python3.11 native/audit-arm.py
native/test-qemu-arm.sh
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

The store is a private, versioned binary snapshot with SHA-256 corruption detection, a directory lock and synced atomic replacement. It contains secrets. No encryption at rest or rollback protection is provided. The Linux build seeds Mbed TLS CTR_DRBG from `/dev/random` (verifying `S_ISCHR` and polling `O_NONBLOCK` up to 10 s before failing closed — never falling back to weak PRNGs). Check entropy, kernel compatibility, syscall and threading behavior before a trial.

## Integration and rollback (A0005 embedded readiness)

**No physical camera deployment is authorized without explicit owner approval.** Never touch Camera 1, the HiLook DVR, `local_start.sh`, `ie_auto.sh`, `nest_rtsp`, `nest_onvif`, GPIO 42, or rootfs during a trial.

### Pre-trial qualification gates
1. **Emulation & kernel check:** Run the static ARMv6 binary under ARM1176 QEMU when available, then qualify Linux 2.6.38.8 on an authorized target unit (read-only checks: `uname -a`, `/proc/meminfo`, `df -k /mnt/dropcam /tmp`, `/proc/sys/kernel/random/entropy_avail`, `/proc/net/igmp`, UDP 5353 availability).
2. **Entropy check:** `state.c` seeds Mbed TLS CTR_DRBG exclusively from `/dev/random` (`S_ISCHR`, `O_NONBLOCK` with a bounded 10 s `poll()` wait before failing closed). Confirm `entropy_avail >= 384` bits on the target Linux 2.6.38.8 kernel before pairing.
3. **Resource budget:** `nest-hap-cam` (with ADK, Mbed TLS, libsrtp, fixed-point libopus, RTSP Digest client, and MotionSensor) is `624,876` B on disk (~14% of historical 4.3 MiB free flash) and `1.44` MiB `PT_LOAD` MemSiz (~1.1% of 132 MiB RAM; Intel live iPhone streaming RSS was `1.26` MiB, loopback RTSP + fixed-point Opus Peak RSS `2.93` MiB). Stage in `/tmp` tmpfs first (0 flash writes) before any persistent flash installation.

### Reversible temporary trial & rollback
1. **Stage in `/tmp` only (no startup hooks, no flash writes):** Copy only the SHA-256-verified ARMv6 `nest-hap-cam` binary to `/tmp/nest-hap-trial/nest-hap-cam` (`0700`) and initialize a dedicated temporary state dir `/tmp/nest-hap-trial/state` (`0700`) via `--init`. Record the trial PID, `/proc/<PID>/exe`, and baseline `nest_rtsp`/`nest_onvif` PIDs and RSS.
2. **Run bounded trial:** Launch on the target's private Wi-Fi IPv4 with `--enroll`, pair once in Apple Home, verify snapshot, live video, audio, and RSS/CPU/DVR continuity. Stop immediately on any watchdog, kernel, RAM, or RTSP/DVR anomaly.
3. **Clean rollback (zero encoder restart):** Remove only the temporary test accessory in Apple Home (confirming `nest-hap-cam` exits `0`), or send `SIGTERM` strictly to the verified trial PID after checking `/proc/<PID>/exe`. Confirm TCP `51930`, ephemeral SRTP UDP sockets, and `_hap._tcp` mDNS advertisements are gone, then remove `/tmp/nest-hap-trial`. Verify `nest_rtsp`, `nest_onvif`, `local_start.sh`, `ie_auto.sh`, and `/mnt/dropcam` checksums/PIDs are unchanged. Never restart `nest_rtsp` or reboot to roll back. See also [deployment plan](../../HOMEKIT_DEPLOYMENT.md) and [rollback record](../../HOMEKIT_ROLLBACK.md).

## Checkpoint measurements

- **Intel `nest-hap` (light):** 302,224 bytes, `libSystem` only. Loopback Peak RSS 2.40–2.49 MiB. Passed full controller suite, LAN mDNS, and full physical iPhone Apple Home acceptance (pairing, encrypted toggle, stop "No Response", restart reconnect without `--enroll`, clean `exit 0` on pairing removal; macOS firewall was off during iPhone run).
- **Intel `nest-hap-cam` (camera):** 616,528 bytes, `libSystem` only. Synthetic loopback Peak RSS 2,859,008 bytes (2.73 MiB); authenticated RTSP + live fixed-point Opus loopback Peak RSS 3,076,096 bytes (2.93 MiB). Passed `test-camera.js` (synthetic video + 20 ms/60 ms Opus audio, AES-128 & AES-256 SRTP/SRTCP, `POST /resource` JPEG, `SetupEndpoints` write-response, `Mute`, abrupt disconnect 0 UDP leaks, restart, revocation), `test-rtsp-ingest.js` (0600 config enforcement, 0 idle RTSP connections, RFC 2617 Digest auth, zero-transcode H.264 passthrough via `relay.c`, live 8 kHz PCMU → 16 kHz fixed-point Opus encoding, sendonly `track3` ignored, `TEARDOWN` + socket close across repeated sessions, `MotionSensor` transitions via `motion_parse()`), and LAN mDNS (`ci=17`, port 51930). **Physical iPhone live acceptance passed** for synthetic mode (pairing, restart persistence without `--enroll`, moving 30 fps H.264 video, audible 16 kHz Opus audio, clean post-view SRTP socket teardown).
- **ARMv6 `nest-hap`:** 314,940 bytes, SHA-256 `ef9338e6381fafa2bd8f735962e5ce5aecb73aa82da9a4dd58d0175cc7da85b7`, `PT_LOAD` MemSiz 900.3 KiB. Passed `audit-arm.py` and full `test.js` under `qemu-arm -cpu arm1176`.
- **ARMv6 `nest-hap-cam`:** 625,772 bytes (`611.1` KiB), ELF32 ARMv6 EABI5 soft-float (`0x5000200`), static, non-executable stack, SHA-256 `60dd29a8771729a59caf9f888db9ea302b21543165801f653e43bc7dd81a0a95`. Sections: `.text` 494,184 B, `.rodata` 117,984 B, `.data` 1,000 B, `.bss` 881,036 B (`PT_LOAD` MemSiz 1,508,720 B / 1,473.4 KiB). Static audit (`audit-arm.py`) verified 0 forbidden ARMv7/VFP/unknown instructions across 123,566 disassembled lines, 0 `pthread`/`clone` symbols across 259 ARM object files, and only fallback-verified or ARM-private syscalls above Linux 2.6.38 (`397`, `403`, `983045`).
- **ARM1176 QEMU runtime validation (`test-qemu-arm.sh`):** Passed `test-entropy` (`EAGAIN`+`poll()` trickle recovery, fail-closed timeout/EOF, `/dev/random` `S_ISCHR`), `test.js`, `test-camera.js` (0 UDP socket leaks), and `test-rtsp-ingest.js` (authenticated RFC 2617 Digest RTSP ingest, zero-transcode H.264 passthrough, live fixed-point ARMv6 `libopus` PCMU→Opus encoding, `TEARDOWN` cleanup, `MotionSensor`) inside an isolated `--network none` container.
- **Pending:** Live non-blocking HTTP Digest JPEG snapshot support (>32 KiB safe, fail-closed in production mode), firewall-enabled LAN acceptance, and owner-authorized real camera RTSP/hardware trial.
