# Handover — Nest Cam Local (`192.168.1.15`)

Updated: 2026-12-08 UTC (Post-`@jadn123` Patch Integration & Offline Verification)

---

## 1. ONVIF Push Motion Events (Deployed Baseline Reference)

- **Detailed record**: [MOTION_INVESTIGATION.md](MOTION_INVESTIGATION.md)
- **Modified source files** (only `nest_onvif/`):
  - [nest_onvif/nest_events.h](nest_onvif/nest_events.h)
  - [nest_onvif/nest_events.c](nest_onvif/nest_events.c)
  - [nest_onvif/nest_onvif.c](nest_onvif/nest_onvif.c)
- **Regression test harness**: [workspace/test_onvif_push.py](workspace/test_onvif_push.py) (`12/12` suites passing natively on macOS and under ARMv6 QEMU)
- **Deployed ARMv6 binary**: [workspace/hilook-motion/nest_onvif](workspace/hilook-motion/nest_onvif) (`/mnt/dropcam/nest_onvif`)
  - Size: `83,768` bytes
  - SHA-256: `b67f6cf32c90d6a68a6683a4d2b4dec6a6ef390681a95280ffa877a694f78b82` ([workspace/hilook-motion/SHA256SUMS](workspace/hilook-motion/SHA256SUMS))
  - ELF / ABI: ARMv6 soft-float, `/lib/ld-linux.so.3`, `libc.so.6` (`GLIBC_2.4`, `GLIBC_2.7` <= `2.13`)
- **Verified pre-deployment backup (on Mac and camera)**:
  - Mac: [backups/before-onvif-push/nest_onvif](backups/before-onvif-push/nest_onvif)
  - Camera: `/mnt/dropcam/nest_onvif.before-hilook-motion`
  - Size: `132,644` bytes, SHA-256: `a8e84b9ea5c28bab1a837bddf956924863b8ab8088f6471f3e893466d2d739db`
- **Live verification**: Authenticated ONVIF `GetDeviceInformation`, `GetServices`, `GetEventProperties`, and live `MotionAlarm=true/false` Push delivery to the HiLook DVR (`192.168.1.12:30960`) verified (`6/6` transitions pushed cleanly during the two-way audio trial).

---

## 2. Active Workstream: Nest Cam Indoor `hwver 4` Audio Investigation

- **Post-trial rollback baseline — VERIFIED (2026-12-08)**:
  - Cold boot `b9667ee4-4702-4ec6-9f5f-582b822e6280` verified `GPIO 42: out set` (unexported), `audio.mode = off`, Wi-Fi `1`, original `camera.conf` (`b564cb76…`), ALSA mixer (`99c275ed…`), `nest_rtsp` PID `936` (`2e11500f…`, rollback `953ee9ed…`), `nest_onvif` PID `947` (`b67f6cf3…`, rollback `a8e84b9e…`), `2` active RTSP client sessions (`.12` HiLook DVR and `.8` OBS host), RTSP `OPTIONS 200`, and authenticated ONVIF `GetDeviceInformation`, `GetServices`, and `GetEventProperties` (`HTTP 200`). Recorded in `bt-audio-two-way.4xlgQMY6/rollback.txt` and `rollback-SHA256SUMS`.
- **Minimal production GPIO 42 + two-way audio deployment — STAGED (awaiting cold boot to activate)**:
  - **Binaries & camera.conf untouched**: `/mnt/dropcam/nest_rtsp` (`2e11500f…`), `/mnt/dropcam/nest_onvif` (`b67f6cf3…`), `/mnt/dropcam/camera.conf` (`b564cb76…`), and running encoder PID `936` were left untouched.
  - **Verified backups & rollback**: Mac [backups/before-two-way-audio/SHA256SUMS](backups/before-two-way-audio/SHA256SUMS) + camera `/mnt/dropcam/{local_start.sh,audio.mode,camera.conf}.before-two-way-audio` (`f3615a1b…`, `b470b84c…`, `b564cb76…`). Rollback helper: `bash workspace/two-way-audio-prod.sh rollback` + cold boot.
  - **Staged files**: `/mnt/dropcam/local_start.sh` (`ff5a67d218d76bdfde3074987d7f0906fb0cae478485ecd5e722b944f561b623`, preserving live LED config and asserting GPIO 42 low before `init.sh --ar0330` / `nest_rtsp` when `hwver=4` and `board_bt_reset_gpio_id=42`) and `/mnt/dropcam/audio.mode` (`fecc6190cec5355f84c7c95134000725c06f15e362a473f3afb3acb39fcc8337`, `two-way`).
  - **Documented existing limitations (deferred to separate enhancement phase)**: Periodic `5.0 s` JPEG snapshot (`~0.83–1.46 s`) and `1.0 s` IDR Wi-Fi (`~0.06–0.22 s`) audio dropouts over the `120 ms` ALSA buffer; low volume (`-6.02 dB` mic stereo-averaging attenuation; `-40 dB` default boot speaker mixer `PCM 215` / `Speaker 37`).
  - **Immediate next action**: Owner cold power cycle to activate production two-way audio, followed by live verification of OBS microphone audio, authenticated speaker backchannel, HiLook video, ONVIF motion events, Wi-Fi, and SSH.
- **Records**: [AUDIO_INVESTIGATION.md](AUDIO_INVESTIGATION.md) and [ANTIGRAVITY_REVIEW.md](ANTIGRAVITY_REVIEW.md)
- **Standalone cold-boot trial (`~/Library/Caches/nest-audio-analysis/bt-audio-standalone.R8FJCsFz/`) — COMPLETE & ROLLED BACK**:
  - Verified multi-bit PCM in left channel (`804` values at 16 kHz, `2,797` values at 8 kHz, `0` XRUNs, right slot all `0`; stereo averaging costs `6.02 dB`), audible `-27 dBFS` 660 Hz speaker tone (`PCM 255`, `Speaker 57`), and clean post-power-cycle rollback (`boot_id = fbe1a6a3…`).
- **Two-way cold-boot trial (`~/Library/Caches/nest-audio-analysis/bt-audio-two-way.4xlgQMY6/`) — CAPTURED & ANALYZED (rollback boot pending)**:
  - **RTSP video + mic (`capture/`)**: Authenticated Digest `DESCRIBE`/`SETUP` (`track1` + `track2` `PCMU/8000`)/`PLAY` succeeded (`3,597` video packets, `1,048` frames at `30.39 fps`; `1,252` audio packets, `0` RTP sequence gaps). Decoded `capture/mic.wav` (`f716e86b…`, `25.040 s`) has `77` PCMU codes / `76` PCM levels, `0` clipping, `-52.69 dBFS` overall AC RMS (`-58.27` to `-45.07 dBFS` across 200 ms windows, `13.19 dB` dynamic range, still attenuated `6.02 dB` by `(L+R)/2` downmix). Over `34.962 s` wall span, **`9.94 s` (`28.42%`) of audio was lost upstream** across `35` ALSA overrun / RTP timestamp jumps: `7` major stalls (`831.5–1,356.8 ms` arrival gap, `860–1,350 ms` RTP step) every `5.0 s` from in-loop software JPEG encoding (`nv12_save_jpeg`), and `28` minor stalls (`120.7–308.4 ms` arrival gap, `60–220 ms` RTP step) every `1.0 s` during `44–74 KB` H.264 IDR keyframe Wi-Fi bursts. Audio-minus-video RTCP SR clock mapping offset (`p10/p50/p90`) was `-32.0 / +28.0 / +198.3 ms`.
  - **Authenticated ONVIF speaker backchannel (`talk/`)**: Temporary mixer window (`PCM 255`, `Speaker 57`, auto-restored and verified) + `Require: www.onvif.org/ver20/backchannel` negotiated `track2` + `track3`. All `75` transmitted 20 ms packets (`1.000 s` 660 Hz tone at `-27 dBFS` + `2×250 ms` silence) were confirmed by RTCP RR (`highest_seq = 74`, `cumulative_lost = 0`, jitter `16.38 ms`) and heard by the owner. Simultaneously, `talk/mic.wav` (`9c34d75d…`) recorded the speaker output acoustically across **`50` packets (`1.000 s` exact duration)** at **`660.0 Hz`** (`99.0%` band power, `-27.9 dBFS` steady RMS) with **`154 ms`** TX-to-mic-RX round-trip latency, an initial `pkt 94` onset click (`peak 6,908` vs `1,884`), and one post-tone `1,462.7 ms` 5 s JPEG stall.
  - **ONVIF Push (`push-camera-log.txt`, `push.txt`)**: HiLook DVR (`192.168.1.12:30960`) received `6/6` `MotionAlarm=true/false` notifications. The additional Mac test listener (`push-check.py` on `192.168.1.8:64555`) failed inbound callbacks with `7` `OSError: [Errno 57] Socket is not connected` (`ENOTCONN`) exceptions on accept (macOS Seatbelt sandbox inbound-socket restriction; macOS firewall is disabled) plus one Wi-Fi timeout window, while `nest_onvif` cleanly isolated the failing callback without delaying DVR pushes.
- **Remaining uncertainties**:
  - Final cold-boot rollback verification for `bt-audio-two-way.4xlgQMY6` (pending owner power cycle + SSH renewal).
  - Subjective speech/music clarity of `capture/mic.wav` and live OBS/HiLook client audio playback (no stimulus log accompanied `capture/mic.wav`).
  - Physical A/V lip-sync offset (RTCP SR mapping skew is `+28 ms` median, but no physical clap/flash cue has been measured).
  - Outdoor (`hwver 5`) GPIO 42 and channel mapping (keep GPIO 42 startup fix strictly gated to `hwver 4` + `board_bt_reset_gpio_id = 42`).

## 3. Integrated `@jadn123` Audio & Snapshot Enhancement Candidate (Built & Verified Offline — Awaiting Deployment Approval)

Full review of GitHub Issue #6 (`issuecomment-7490947472`, `issuecomment-7492049299`, `issuecomment-7499628986`; upstream `hcampbell98/nest-cam-local` still at `d4480ec` / `1.2.1-local`) and implementation details are documented in [AUDIO_INVESTIGATION.md](AUDIO_INVESTIGATION.md#december-8-2026--offline-integration-of-jadn123-patches--indoor-hwver-4-enhancements).

- **Git repository & checkpoints** (initialized in `/Users/aanshatem/nest-cam-local-main`):
  - Pre-integration backup: [backups/before-jadn123-integration/](backups/before-jadn123-integration/) (`35` files verified via [SHA256SUMS](backups/before-jadn123-integration/SHA256SUMS))
  - Tag `deployed-camera-src` (`e1e6d05`): exact source matching the currently deployed `/mnt/dropcam/nest_rtsp` (`2e11500f…`), `/mnt/dropcam/nest_onvif` (`b67f6cf3…`), and staged `local_start.sh`
  - Tag `pre-jadn123-task` / branch `main` (`b7dab68`): pre-session working tree checkpoint
  - Active feature branch: `feat/jadn123-indoor-audio-patches`
  - Extracted `@jadn123` upstream patches preserved in [workspace/jadn123-patches/](workspace/jadn123-patches/)
- **Implemented & integrated changes** (6 tracked source files modified; zero changes to `nest_onvif/`):
  1. **Hardware-gated GPIO 42 BT reset (`local_start.sh`)**: Preserved existing boot-time assertion holding GPIO 42 (`BT_RST_L`) low before `init.sh --ar0330` and `nest_rtsp` strictly when `hwver=4`, `board_bt_reset_gpio_id=42`, `active_low=0`, and `! pidof nest_rtsp` (`hwver 5` untouched; zero `killall nest_rtsp`).
  2. **Hardware-gated WM8974 mixer initialization (`local_start.sh`, `examples/camera.conf.example`, `workspace/hwver4_audio_mixer.sh`)**: When `hwver=4` and `audio.mode` is `speaker` or `two-way`, saves boot ALSA state once to `/tmp/wm8974-boot.state` and configures `PCM Volume=255` (`0 dB`), `Speaker Playback Volume=${SPEAKER_VOLUME:-57}` (`0 dB`), `Speaker Playback ZC Switch=on`, `Speaker Playback Switch=on`, and `Speaker Mixer PCM Playback Switch=on`; restores `/tmp/wm8974-boot.state` automatically if switched to `off`/`mic`; supports optional `WM8974_CAPTURE_PROFILE=clean` in `camera.conf`.
  3. **Microphone active-channel selection (`nest_rtsp/nest_audio.h`, `nest_rtsp/nest_audio.c`, `nest_rtsp/nest_rtsp.c`)**: Selects `MIC_CH_LEFT` (`pcm[i * 2]`) automatically on `hwver=4` (recovering `+6.02 dB` SNR lost to `(L+R)/2` stereo averaging where `R=0`), with packet-level zero-crossing-safe active-slot auto-detection on other revisions and CLI `--mic-channel left|right|mix|auto`. Preserves 2-argument `audio_capture()` API compatibility alongside `audio_capture_ex(..., &overrun)`.
  4. **2.0 s (`2000 ms`) ALSA capture buffer + sample-accurate RTP clock (`nest_rtsp/nest_audio.h`, `nest_rtsp/nest_audio.c`, `nest_rtsp/nest_rtsp.c`)**: Integrates `@jadn123` Patch 2 using `snd_pcm_hw_params_*` with `20 ms` (`160`-frame) periods, upgraded from `1000 ms` to `2000 ms` (`100` periods = `64,000` bytes, within `ambarella_pcm`'s `128`-period / `2560 ms` limit) to absorb `831–1,463 ms` full-frame snapshot stalls and `120–308 ms` 1 s IDR Wi-Fi bursts; advances `mic_ts` strictly by `+160` across buffered packets and resyncs only on stream start or actual `-EPIPE`/`-ESTRPIPE` overrun (dropping partial pre-overrun fragments).
  5. **On-demand JPEG snapshots (`--snapshot-interval`) + `nv12_jpeg.h` optimization (`nest_rtsp/nest_rtsp.c`, `nest_rtsp/nv12_jpeg.h`, `local_start.sh`)**: Integrates `@jadn123` Patch 1 (`--snapshot-interval SECONDS`, `SNAPSHOT_INTERVAL=0` default in `local_start.sh` so snapshots run once at boot via `g_snap_req=1` and on-demand via `SIGUSR1` from `nest_onvif` `/snapshot.jpg`, keeping `6 Hz` `/tmp/nest_motion.state` ONVIF Push/Pull motion detection completely unaffected). Optimizes `nv12_save_jpeg()` with 16-row cached BSS strip `memcpy` bursts from uncached `MAP_DSP` YUV, single-pass `Cb`/`Cr` deinterleave, and bit-exact fast-zero bypass before software `__aeabi_idiv` on ARM1176 (`100%` SHA-256 bit-identical JPEG output).
  6. **Speaker playback buffering, onset pop ramp & IAV shutdown ordering (`nest_rtsp/nest_audio.h`, `nest_rtsp/nest_audio.c`, `nest_rtsp/nest_rtsp.c`)**: Configures playback via `snd_pcm_hw_params_*` with `20 ms` periods, `800 ms` (`6,400`-frame) ALSA buffer, and `80 ms` (`640`-frame) start threshold; expands userspace `TALK_BUFFER_SAMPLES` to `3,200` (`400 ms`), `TALK_IDLE_MS` to `1,200 ms`, and UDP drain batch to `32` packets; adds a `5 ms` (`40`-sample) linear ramp-in on playback start/recovery to suppress onset clicks; reverses shutdown order (`IAV_IOC_STOP_ENCODE_EX` -> `IAV_IOC_ENTER_IDLE` **before** `audio_close()`, guarded by `alarm(5)`).
- **Candidate build artifacts & checksums** ([workspace/jadn123-candidate/SHA256SUMS](workspace/jadn123-candidate/SHA256SUMS)):
  - `workspace/jadn123-candidate/nest_rtsp`: `67,312` bytes, SHA-256 `679a63357430b6f42741ac31bc3e499ebdf2f078e2a4dde25985ea836c8bb027`
    - ELF/ABI verified: `ARM`, `Version5 EABI, soft-float ABI`, `Tag_CPU_arch: v6`, `/lib/ld-linux.so.3`, `NEEDED: [libasound.so.2, libc.so.6]`, strictly `GLIBC_2.4` and `GLIBC_2.7` (`<= 2.13`), `0` warnings under `-Wall -Wextra -Werror`
  - `workspace/jadn123-candidate/local_start.sh` (generic / Camera 2 / upstream): `2,670` bytes, SHA-256 `84b7f520741cdb5ad01b568489900c0e97008852e96b1ef02a842066500bde2b`
  - `workspace/jadn123-candidate/local_start.camera1.sh` (preserves Camera 1 green LED `lp5521:channel1`): `2,772` bytes, SHA-256 `84f4cbce4b774083a166356147d08539e82d1d41a4deba8a629f203c81a4657d`
  - `workspace/jadn123-candidate/hwver4_audio_mixer.sh`: `4,722` bytes, SHA-256 `4d1346a018e108864ac448ad871f4848e98b24b9c8707d3862a452607390e173`
  - Reusable cached Docker cross-toolchain image: `nest-armv6-toolchain:bookworm` (`sha256:6f977f778f3b38903b174936b58e35689e225debd62bc52917502e7f15286fe3`)
- **Offline verification results (100% passing; neither physical camera touched)**:
  - Native macOS host suites: `test_digest.py` (all ~85 assertions), `test_setup_connections.py`, `test_onvif_push.py` (`12/12`), `test_audio_ch1_channel.py` (`+6.02 dB` on real 8 kHz capture), `test_audio_ch2_gain_hiss.py` (`47` WM8974 controls), `test_audio_ch3_buffering.py` (`11 -> 1` RTP jumps), `test_patches_regression.py` (`5/5` suites), and `test_deploy_rollback_plan.py` (Camera 1 + Camera 2 stage/verify/rollback).
  - QEMU ARM1176 (`qemu-arm -cpu arm1176 -L /camera-rootfs -E LD_BIND_NOW=1`): dynamic linker smoke test, `test_patches_regression.py` (`Suites 1–4` compiled for ARMv6 against camera `libc-2.13.so`), `test_onvif_push.py` (`12/12`), and full stripped production-binary E2E (`63` H.264 pkts, `36` PCMU mic pkts with `0` RTP jumps across live ONVIF `SIGUSR1` `/snapshot.jpg`, `1,600` ramped speaker frames, shutdown order `STOP_ENCODE -> ENTER_IDLE -> ALSA_CLOSE_CAP -> ALSA_CLOSE_PLAY -> CLOSE_IAV`).
  - Local `go2rtc 1.10.0` (`e220416`) integration test against QEMU ARM1176 candidate: negotiated `['video, recvonly, H264', 'audio, recvonly, PCMU/8000', 'audio, sendonly, PCMU/8000']`, relayed `33` H.264 + `20` PCMU mic packets, and delivered `4,000` two-way backchannel speaker frames into ARMv6 `nest_rtsp`.
- **Exact next steps (for owner / future agent)**:
  1. **Obtain explicit owner approval** before connecting to `192.168.1.15` (Camera 1). Keep Camera 2 completely untouched as reference until Camera 1 live validation succeeds.
  2. Run `bash workspace/deploy-jadn123-patches.sh status root@192.168.1.15` to confirm current baseline (`nest_rtsp` `2e11500f…`, `nest_onvif` `b67f6cf3…`, `camera.conf` `b564cb76…`), then run `bash workspace/deploy-jadn123-patches.sh stage root@192.168.1.15` (automatically preserves `.before-jadn123` backups on `/mnt/dropcam` and Camera 1's green LED without killing the running encoder).
  3. Have the owner perform **one cold power cycle** on Camera 1, then run `bash workspace/deploy-jadn123-patches.sh verify root@192.168.1.15` and validate live:
     - `30–60 s` RTSP video + microphone capture (`0` periodic 5 s dropouts, `0` 1 s IDR dropouts, `+6 dB` clearer mic level, continuous `+160` RTP timestamps even while requesting `http://192.168.1.15/snapshot.jpg`).
     - Two-way audio talkback via `go2rtc` / Home Assistant (audible speaker output at boot without manual `amixer`, reduced onset pop, zero underruns across 1080p streaming).
     - Concurrent HiLook DVR video/audio + ONVIF Push motion notifications (`MotionAlarm=true/false`) + Wi-Fi/SSH stability.
  4. **Rollback if any regression occurs**: run `bash workspace/deploy-jadn123-patches.sh rollback root@192.168.1.15` followed by one cold power cycle (restores `/mnt/dropcam/{nest_rtsp,local_start.sh}.before-jadn123` atomically).
