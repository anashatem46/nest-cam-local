# Handover — Nest Cam Local (`192.168.1.15`)

Updated: 2026-12-08 UTC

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

## 3. Next Development Phase (Ready After Baseline Rollback Confirmation)

Full design and review of community patches (`issuecomment-7490947472`, `issuecomment-7492049299`) are documented in [AUDIO_INVESTIGATION.md](AUDIO_INVESTIGATION.md#review-of-community-improvements--next-development-phase-plan):
1. **Permanent `hwver 4` GPIO 42 boot init** in `local_start.sh` before `init.sh --ar0330` and `nest_rtsp` (gated on `hwver=4` and `board_bt_reset_gpio_id=42`; zero `killall nest_rtsp`).
2. **Left-channel microphone selection** (`pcm[i * 2]`, recovering `+6.02 dB` SNR on `hwver 4`).
3. **2.0 s (`2000 ms`) ALSA capture ring buffer** in `20 ms` (`160`-frame) `snd_pcm_hw_params` periods (upgraded from community `1000 ms`, which is smaller than our measured `1,357–1,463 ms` snapshot stalls; well within `ambarella_pcm.c`'s `128`-period / `2,560 ms` hardware limit) + explicit `-EPIPE` overrun-driven `mic_ts` resync so buffered samples keep exact `+160` RTP timestamp continuity.
4. **On-demand JPEG snapshots (`--snapshot-interval 0`)** + cached MCU row-strip reads in `nv12_jpeg.h` (100% compatible with `6 Hz` `/tmp/nest_motion.state` ONVIF Push/Pull motion events while cutting on-demand `SIGUSR1` snapshot encode stalls).
5. **Speaker playback buffering & quality**: `600–800 ms` ALSA playback buffer (`20 ms` periods, `80–100 ms` start threshold, `400 ms` queue), `5 ms` (`40`-sample) onset ramp-in to eliminate the startup pop, and controlled speaker mixer gain (`PCM 255`, `Speaker 54–57`) active only when `--speaker` is enabled.
6. **IAV shutdown ordering**: stop encoding before `audio_close()` on shutdown and avoid unnecessary encoder restarts. Keep production `audio.mode = off` and do not modify source or camera files until the cold-boot rollback baseline is confirmed and changes are approved.
