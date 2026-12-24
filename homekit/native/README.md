# Standalone native HomeKit targets

This directory builds two single-process C accessories using [Apple HomeKit ADK](https://github.com/apple/HomeKitADK) and Mbed TLS 2.28.10 (with no go2rtc or runtime FFmpeg dependency):

1. `nest-hap` (TCP 51928, category 5): minimal virtual light (`Nest Native Dev`) for pairing and control validation.
2. `nest-hap-cam` (TCP 51930, category 17): standalone IP camera (`Nest Native Cam`) exposing two `CameraRTPStreamManagement` services (`primary: false`, 1-byte `Opus` at `16 kHz` & `24 kHz`, empty initial `SetupEndpoints`), `Microphone` (`Mute`, `Volume`), `Speaker` (`Mute`, `Volume` 0–100% for Apple Home Talkback), `MotionSensor` (`MotionDetected` via optional `--motion-file <path>` parsed by `homekit/media/relay.c`), encrypted `POST /resource` JPEG snapshots (non-blocking RFC 2617 HTTP Digest fetch from the camera's existing `GET /snapshot.jpg` endpoint in `--rtsp` mode, streaming >32 KiB JPEGs up to 128 KiB safely in 16 KiB encrypted chunks and failing closed with HTTP 503 without ever falling back to synthetic images), RFC 3711 SRTP/SRTCP via [Cisco libsrtp 2.6.0](https://github.com/cisco/libsrtp) (Mbed TLS backend, AES-128 & AES-256), synthetic H.264/Opus fallback, and an opt-in single-threaded RFC 2617 HTTP Digest RTSP TCP interleaved client (`--rtsp <0600-conf>`) that passes H.264 through `homekit/media/relay.c` without video transcoding, encodes 8 kHz G.711 PCMU microphone audio directly to RFC 6716 SILK Narrowband Opus (`c=0`, zero upsampling/resampling, -55% ARMv6 CPU) via fixed-point [Xiph libopus 1.5.2](https://github.com/xiph/opus) (`FIXED_POINT=1`), and negotiates ONVIF `track3` speaker backchannel (`Require: www.onvif.org/ver20/backchannel` with graceful `551` 1-way fallback) to decode incoming SRTP Opus (16/24 kHz, 20/60 ms) directly to 8 kHz PCMU via `homekit/media/talkback.c` and `homekit/media/session.c` (full-duplex by default; opt-in `--half-duplex-talk` fallback available).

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
NEST_MEASURE=1 node native/test-snapshot.js
NEST_MEASURE=1 node native/test-seed-lifecycle.js
NEST_MEASURE=1 node native/test-talkback.js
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

### Mac-hosted live camera validation (separate identity, opt-in)

When authorized to test against a local camera without deploying anything to the camera, create a dedicated `0600` config file (reusing the camera's existing RTSP and `GET /snapshot.jpg` endpoints — zero encoder restart) and a separate state directory:

```sh
cd homekit
umask 077
cat > "$HOME/.nest-native-cam-live.conf" <<'EOF'
host=<CAMERA_PRIVATE_IPV4>
port=554
path=/stream1
snapshot_port=80
snapshot_path=/snapshot.jpg
user=<CAMERA_USER>
pass=<CAMERA_PASS>
EOF
chmod 600 "$HOME/.nest-native-cam-live.conf"

bin=build/native/intel/nest-hap-cam
state="$HOME/.nest-native-cam-live"
"$bin" "$state" --init
"$bin" "$state" "$(ipconfig getifaddr en0)" --enroll --rtsp "$HOME/.nest-native-cam-live.conf"
```

In live `--rtsp` mode, `POST /resource` fetches authenticated JPEGs non-blockingly from `GET /snapshot.jpg` (supporting >32 KiB images up to 128 KiB) and fails closed with HTTP `503` if the snapshot endpoint is unreachable, unauthenticated, invalid, or oversized — synthetic fixture images are never served in live mode.

The store is a private, versioned binary snapshot with SHA-256 corruption detection, a directory lock and synced atomic replacement. It contains secrets. No encryption at rest or rollback protection is provided. Mbed TLS is compiled with `-DMBEDTLS_NO_PLATFORM_ENTROPY` so `mbedtls_entropy_init()` never silently downgrades to unseeded `/dev/urandom`. On Linux, default startup requires `/dev/random` (`S_ISCHR`, `O_NONBLOCK` with a 10 s `poll()` deadline) and fails closed if insufficient entropy is available. On embedded Linux 2.6.38.8 kernels where `/proc/sys/kernel/random/entropy_avail` stays at `0`, pass an explicit 64-byte host-CSPRNG `--seed-file <0600-path>` during `--init` (single-use: validated before state creation, mixed via Mbed TLS entropy + CTR-DRBG with `/dev/urandom`, zero-overwritten and unlinked after durable commit).

## Standalone persistent seed lifecycle (design for future cold boots)

For future standalone embedded operation (no Mac or external server after one-time provisioning — persistent camera deployment is not yet enabled):

1. **One-time provisioning (`--init --seed-file <path>`):** Validates a `0600`, `64`-byte, non-degenerate, non-symlink, single-link host CSPRNG seed before creating the `0700` state directory. Seeds Mbed TLS `mbedtls_entropy_context` + `mbedtls_ctr_drbg_context` (mixed with `/dev/urandom`, opportunistic `/dev/random`, and monotonic/realtime timestamps), immediately zeroizes in-memory seed material (`mbedtls_platform_zeroize`), writes a fresh 64-byte `drbg.seed` atomically (`drbg.seed.new` → `fsync` → `rename` → `fsync(dir)`), commits `state`, then zero-overwrites and unlinks the host seed file.
2. **Autonomous cold-boot rotation (no `--seed-file` needed):** On every subsequent startup (`--enroll` or paired restart), unlinks any stale `drbg.seed.new`, strictly validates `drbg.seed` (`0600`, `64` B, `O_NOFOLLOW`, `st_nlink == 1`, non-degenerate — failing closed on tamper), seeds Mbed TLS CTR-DRBG, and **immediately commits a new 64-byte `drbg.seed` atomically before opening TCP/mDNS sockets**. No two normal boots reuse seed material.
3. **In-run reseeding:** Automatic Mbed TLS CTR-DRBG reseeds forward-ratchet an in-memory 512-bit SHA-512 state mixed with `/dev/urandom`, opportunistic `/dev/random`, and `CLOCK_MONOTONIC` jitter, and zeroize all RNG state at exit.
4. **Power-loss recovery & flash wear:** Because `drbg.seed` is rotated via `fsync` + `rename` + `fsync(dir)` *before* serving any HAP/SRTP session, power loss before `rename` leaves the prior valid `drbg.seed` intact without exposing any keystream under it (and personalization differentiates the next boot), while power loss after `rename` preserves the new `drbg.seed`. On future persistent UBIFS storage, one 64-byte rotation per cold boot imposes negligible flash wear (zero runtime writes during streaming).

## Integration and rollback (A0005 embedded readiness)

**No physical camera deployment is authorized without explicit owner approval.** Never touch Camera 1, the HiLook DVR, `local_start.sh`, `ie_auto.sh`, `nest_rtsp`, `nest_onvif`, GPIO 42, or rootfs during a trial.

### Pre-trial qualification gates
1. **Emulation & kernel check:** Run the static ARMv6 binary under ARM1176 QEMU when available, then qualify Linux 2.6.38.8 on an authorized target unit (read-only checks: `uname -a`, `/proc/meminfo`, `df -k /mnt/dropcam /tmp`, `/proc/sys/kernel/random/entropy_avail`, `/proc/net/igmp`, UDP 5353 availability).
2. **Entropy check:** Mbed TLS is built with `-DMBEDTLS_NO_PLATFORM_ENTROPY` (no silent downgrade). If `/proc/sys/kernel/random/entropy_avail` is `0` on Linux 2.6.38.8, initialize with a single-use `0600` 64-byte host CSPRNG `--seed-file`; subsequent restarts rotate the `0600` `drbg.seed` autonomously without requiring the host.
3. **Resource budget:** `nest-hap-cam` (with ADK, Mbed TLS, libsrtp, fixed-point libopus direct 8 kHz SILK NB `c=0` mic encode + 8 kHz talkback decode, RTSP Digest client + ONVIF `track3` backchannel, non-blocking >32 KiB HTTP Digest snapshot client, `Speaker`/`Microphone`/`MotionSensor`, and CTR-DRBG seed lifecycle) is `692,092` B (`675.9` KiB, ~16.2% of `4.08` MiB free persistent flash, `~1.0%` of `64.9` MiB `/tmp` tmpfs) and `1.64` MiB `PT_LOAD` MemSiz (`+17.4` KiB `opus_decoder_get_size(1)` heap; ~1.3% of 132 MiB RAM; real A0005 active two-way `VmRSS` `1.66` MiB). Stage in `/tmp` tmpfs first (0 flash writes) before any persistent flash installation.

### Reversible temporary 5-minute trial & rollback
1. **Stage in `/tmp` only (no startup hooks, no flash writes):** After explicit owner authorization, copy the SHA-256-verified ARMv6 `nest-hap-cam` binary and [trial-supervisor.sh](trial-supervisor.sh) to `/tmp/nest-hap-trial/` (`chmod 0700`), create `0600` loopback config `/tmp/nest-hap-trial/local.conf` (`host=127.0.0.1`, `port=554`, `path=/stream1`, `snapshot_port=80`, `snapshot_path=/snapshot.jpg`, `user=...`, `pass=...`), transfer a one-time `0600` 64-byte host CSPRNG seed file, and initialize `/tmp/nest-hap-trial/state` via `--init --seed-file` (confirming single-use unlink of the seed file). Record baseline `nest_rtsp`/`nest_onvif` PIDs and `/mnt/dropcam` checksums before launch.
2. **Run bounded 5-minute detached trial (`setsid`):** Launch `trial-supervisor.sh` detached from SSH (`setsid ... </dev/null >/tmp/nest-hap-trial/supervisor.log 2>&1 &`). The supervisor enforces a hard 300 s monotonic timeout, cleans up verified-PID `nest-hap-cam` + `rm -rf /tmp/nest-hap-trial` even if SSH disconnects, and aborts immediately if total CPU `>= 85%` (10 s sustained, protecting `/dev/watchdog`), `nest-hap-cam` `VmRSS > 16 MiB`, `MemFree < 64 MiB`, `nest_rtsp`/`nest_onvif` PID disappears, or DVR RTSP disconnects / Wi-Fi `tx_queue > 150 KB` (10 s sustained, protecting weak-RSSI Wi-Fi).
3. **Clean rollback (zero encoder restart):** Remove only the temporary test accessory in Apple Home (exits `0`), let the 300 s supervisor expire, or send `SIGTERM` to the supervisor. Verify `/tmp/nest-hap-trial` is gone, TCP `51930` / UDP `5353` are free, and `nest_rtsp`, `nest_onvif`, `local_start.sh`, `ie_auto.sh`, and `/mnt/dropcam` checksums/PIDs are unchanged. Never restart `nest_rtsp` or reboot to roll back. See also [deployment plan](../../HOMEKIT_DEPLOYMENT.md) and [rollback record](../../HOMEKIT_ROLLBACK.md).

## Checkpoint measurements

- **Intel `nest-hap` (light):** 302,224 bytes, `libSystem` only. Loopback Peak RSS 2.40–2.49 MiB. Passed full controller suite, LAN mDNS, and full physical iPhone Apple Home acceptance (pairing, encrypted toggle, stop "No Response", restart reconnect without `--enroll`, clean `exit 0` on pairing removal; macOS firewall was off during iPhone run).
- **Intel `nest-hap-cam` (camera):** 622,184 bytes, `libSystem` only (ad-hoc signed on macOS for Application Firewall allowance). Synthetic loopback Peak RSS 2.76 MiB (`2,891,776` B); authenticated RTSP + live fixed-point Opus Peak RSS 3.07 MiB (`3,219,456` B); live >32 KiB Digest snapshot + concurrent RTSP/Opus Peak RSS 3.09 MiB (`3,235,840` B); read-only live camera preflight Peak RSS 3.10 MiB (`3,252,224` B; real live JPEG `23.2` KiB idle and `35.1` KiB >32 KiB concurrent during live streaming; zero-transcode H.264 first IDR `709–1,420` ms, real PCMU→Opus first audio `368–1,298` ms with `0` tick drift). Passed `test-camera.js`, `test-rtsp-ingest.js`, `test-snapshot.js`, and LAN mDNS (`ci=17`, port 51930). **Physical iPhone live acceptance passed** for both synthetic mode and **Mac-hosted live camera mode with macOS Application Firewall enabled (`State = 1`)** (real live stream displayed in Apple Home, paired restart reconnection without `--enroll`, `sf=0`, post-view idle RSS `1.59` MiB / `0.0%` CPU, `0` leaked upstream RTSP/HTTP or SRTP UDP sockets).
- **ARMv6 `nest-hap`:** 322,284 bytes (`314.7` KiB), SHA-256 `68693e1b05f3dea5ec4fb09921764a322ef53d24c1f10348df449ee3776d0b7e`, `PT_LOAD` MemSiz 909.4 KiB. Passed `audit-arm.py` (`68,472` lines) and ARM1176 QEMU `test.js`.
- **ARMv6 `nest-hap-cam`:** 692,092 bytes (`675.9` KiB), ELF32 ARMv6 EABI5 soft-float (`0x5000200`), static, non-executable stack, SHA-256 `4657dce0581811eb795cd3cce9772d22b8db48eba8ffe106b74648fd30dd5275`. Sections: `.text` 557,784 B, `.rodata` 119,580 B, `.data` 1,008 B, `.bss` 1,028,292 B (`PT_LOAD` MemSiz 1,721,520 B / 1,681.2 KiB). Static audit (`audit-arm.py`) verified 0 forbidden ARMv7/VFP/unknown instructions across 139,466 disassembled lines, 0 `pthread`/`clone` symbols across 263 ARM object files, and only fallback-verified or ARM-private syscalls above Linux 2.6.38 (`397`, `403`, `983045`).
- **ARM1176 QEMU runtime validation (`test-qemu-arm.sh`):** Passed all 7 suites inside an isolated `--network none` container: `test-entropy` (`EAGAIN`+`poll()` trickle, fail-closed timeout/EOF, `/dev/random` `S_ISCHR`, `MBEDTLS_NO_PLATFORM_ENTROPY` no-downgrade), `test.js`, `test-camera.js` (0 UDP socket leaks), `test-rtsp-ingest.js` (authenticated RFC 2617 Digest RTSP ingest, graceful `551` backchannel fallback, zero-transcode H.264 passthrough, live fixed-point ARMv6 `libopus` PCMU→Opus encoding, `TEARDOWN` cleanup, `MotionSensor`), `test-snapshot.js` (45 KiB / non-blocking concurrent 68 KiB / 110 KiB live Digest JPEGs, fail-closed 503 with zero synthetic leak, abrupt disconnect cleanup), `test-seed-lifecycle.js` (missing/0644/truncated/oversized/degenerate/symlink/hardlink/interrupted init rejection, single-use `--seed-file` unlink, atomic `drbg.seed` rotation across `--init` → `--enroll` → paired restart, tamper rejection, explicit reseed), and `test-talkback.js` (strictly ascending IIDs, `primary: false`, empty initial `SetupEndpoints`, 1-byte `Opus` `16 kHz` & `24 kHz`, `Microphone` + `Speaker` `Mute`/`Volume`, authenticated ONVIF `track3` backchannel with exact per-track Digest URI, full 4-configuration full-duplex verification of `16 kHz / 20 ms`, `24 kHz / 20 ms`, `24 kHz / 60 ms` code-3, and `16 kHz / 60 ms` code-3 across AES-128 & AES-256 with exact RTP timestamps `320`/`480`/`1440`/`960`, 20 ms / 60 ms packet pacing, 440 Hz & closed-loop 660 Hz spectral verification, forged SRTP rejection, `Mute`/`Volume` controls, single-talker exclusivity, opt-in `--half-duplex-talk` pause/resume fallback, and `TEARDOWN` cleanup).
- **Standalone A0005 hardware trial (5-minute RAM-only `/tmp` run, prior 1-way build `f6946808...`, zero Mac/external services):** **PASSED.** On real `Linux 2.6.38.8 armv6l` (`ARM1136J-S`, `entropy_avail = 0`), `--init --seed-file` succeeded natively with single-use seed consumption; `nest-hap-cam` paired via QR code in Apple Home and streamed live 1080p zero-transcode H.264 + live ARMv6 fixed-point Opus over loopback RTSP (`queued=0 skipped=0`, including a 125 s continuous view) while existing DVR recording continued uninterrupted (`50/50` samples, `0` new Wi-Fi retries/missed beacons). Measured on-device footprint: **`1.56 MiB` (`1,600 KiB`) peak `VmHWM`**, `1` thread, `102+ MiB` `MemFree`, total system CPU `20–31%` idle / `60–84%` live streaming (1 peak tick `89%`). Automatic 300 s supervisor cleanly stopped `nest-hap-cam`, removed `/tmp/nest-hap-trial`, and left existing services, PIDs, and flash checksums untouched.
- **Standalone A0005 two-way audio hardware trial (Trial 3, RAM-only `/tmp` run, binary `71b64c7e...`, zero Mac/external services):** **TWO-WAY AUDIO VERIFIED ON REAL HARDWARE.** Apple Home displayed the **Talk** button and negotiated `24 kHz / 20 ms` Opus (`apt=110`, `sr=24000`, `ptime=20`) with authenticated loopback RTSP `track3` (`video=1 mic=1 spk=1`, `queued=0 skipped=0`). Six repeated Talk activations/releases (`1,159` inbound SRTP Opus packets → `1,159` RTSP `track3` PCMU frames, ~23.2 s total talkback) completed with **`0` drops, `0` auth errors, and `0` decoder errors** while DVR recording continued uninterrupted (`13/13` samples, `dvr_txq 0–74,815 B`, `0` new Wi-Fi retries/missed beacons) and `nest-hap-cam` `VmRSS` peaked at **`1.68 MiB` (`1,716 KiB`)** (`101.5+ MiB` `MemFree`). During sustained simultaneous 1080p H.264 + 24 kHz mic Opus encoding + active talkback decoding + ALSA playback, total CPU peaked at `83–97%` and cleanly triggered the strict `>=85%` 10 s supervisor safety guard (`abort-cpu-92pct` at `t=84 s`), with complete automatic `/tmp` teardown and unchanged PIDs/flash checksums.
- **Standalone A0005 Trial 5 diagnostic profiling (300 s RAM-only `/tmp` run, binary `d8370b47...` + single-`awk` instrumented `trial-supervisor.sh`, full-duplex `hd=0`, DVR connected):** **PASSED FULL 300 s (`timeout-300s`, 0 safety aborts).** Verified tight sampling intervals (`53/53` recorded ticks at `dt = 5–6 s`, avg `5.2 s`, `sum(dt) = 277 s`, supervisor self-CPU `sup = 2.0%`), `1,284` full-duplex talkback packets (~25.7 s across 2 bursts) with `0` drops/auth/dec errors, `1.66 MiB` (`1,704 KiB`) peak `VmRSS`, `101.4+ MiB` `MemFree`, and `100%` DVR continuity (`53/53` recorded samples, `0` new Wi-Fi retries/beacons). Per-process attribution cleanly separated idle (`18.7%` CPU: `hap=0%`, `rtsp=6.9%`, `sup=2.0%`), live 1-way at `600 kbps` (`46.5%` CPU: `hap=24.8%`, `rtsp=9.2%`), live 1-way/recovery at `650–900 kbps` (`64.7%` CPU: `hap=29.7%`, `rtsp=12.0%`, `sys=36.7%`, `1,762 IRQs/s`), and active full-duplex Talk at `650–900 kbps` (`81.5%` avg / `83%` peak: `hap=43.0%`, `rtsp=11.0%`, `sys=36.5%`, `1,737 IRQs/s`) — proving `nest_rtsp`/ALSA/kernel `sys%`/IRQs add ~0% during Talk while 100% of the `+16.8 pp` Talkback delta occurs in `nest-hap-cam` userspace (`usr% +17.8 pp`, `hap% +13.3 pp`).
- **Standalone A0005 Trial 6 qualification WITHOUT DVR (RAM-only `/tmp` run, binary `4657dce0...` + single-`awk` instrumented `trial-supervisor.sh` in no-DVR mode, full-duplex `hd=0`):** **PASSED (`41/41` gap-free ticks, `0` external RTSP clients, `0` safety aborts).** Confirmed `2.3%` avg CPU (`292 IRQs/s`) on 60 s standalone baseline and `3.0%` quiet paired idle. Standalone 1080p live + mic ran **`36.0%` avg / `39%` peak** at `600–900 kbps` (`hap=23.3%`, `rtsp=4.9%`, `770 IRQs/s`), and `52.8%` avg / `63%` peak even after ABR ramped cleanly to **`1,500–2,100 kbps`** (`max_q <= 4,155 B`). Sustained full-duplex Talk (`43.7 s` across 2 bursts, `2,187` inbound packets, `0` drops/auth/dec errors, `1.66 MiB` peak `VmRSS`) averaged **`71.5%` CPU** (`69.3%` at `900–1,350 kbps`, `78.0%` at `1,350–1,500 kbps`, peak `81%`) and confirmed **`100%` (`2,187/2,187`) of iPhone's `24 kHz / 20 ms` talkback packets are `toc=0x68` (`HYBRID SWB 24 kHz`, `avgB=72–74 B`)**. Ready for owner-approved controlled standalone A/B voice comparison against Trial 3 (`71b64c7e...`) and optional Hybrid 8 kHz high-band decode optimization before any persistent deployment plan (not deployed).
