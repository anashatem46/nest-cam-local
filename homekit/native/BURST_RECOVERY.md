# Native HomeKit Talk Burst Recovery, 1080p Advertisement, and 600/2000/1200 Qualification Report

Root-cause investigation, implementation, and automated validation following the Step 2 (`6d6ff32e...`) and 30-minute IDR-paced (`ae2b5957...`) hardware trials. No camera staging, flash writes, or permanent installation were performed during this work.

---

## 1. Root-Cause Findings (From Archived Logs & Automated Replay)

### 1.1 Why Two-Way Speech Dropped 36.4% of Original Frames (And Why Step 2 Shares the Same Bug)
Replaying the archived `step2-supervisor-full.log` and `trial30m-supervisor.log` (`t = 0..897 s`, all 4 Talk summaries intact) via `homekit/native/test-burst.py` confirms:

| Trial / Session | Received (`rx`) | Generated PLC | Delivered (`ok`) | Original Sent (`real`) | Stale Real Dropped | Max Gap (`dt`) | Max Burst | Max `rtsp_cb` | Max `tlat` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Step 2 (1 session) | `537` | `15` | `536` | `521..536` *(unsplit)* | `<= 16` *(unsplit)* | `642 ms` | `18` | `128 ms` | `95 ms` |
| IDR-paced Talk 1 | `1,488` | `105` | `1,040` | `952` | `536` | `677 ms` | `47` | `56 ms` | `392 ms` |
| IDR-paced Talk 2 | `1,138` | `62` | `661` | `613` | `525` | `692 ms` | `39` | `31 ms` | `164 ms` |
| IDR-paced Talk 3 | `1,527` | `90` | `1,144` | `1,069` | `458` | `748 ms` | `44` | `28 ms` | `220 ms` |
| IDR-paced Talk 4 | `581` | `38` | `399` | `376` | `205` | `863 ms` | `47` | `25 ms` | `303 ms` |
| **IDR-paced Total** | **`4,734`** | **`295`** | **`3,244`** | **`3,010` (`63.6%`)** | **`1,724` (`36.4%`)** | **`863 ms`** | **`47`** | **`56 ms`** | **`392 ms`** |

- **Exact accounting:** `3,010 + 1,724 = 4,734` (`100%` decoded, `0` ring overflows). Step 2's previously quoted `99.8%` (`536/537`) mixed real and PLC frames and is superseded (`521..536/537` real).
- **Step 2 vs IDR-paced comparison (ARM1176 QEMU, forced HYBRID `0x68`, 4-burst envelope `677/47`, `692/39`, `748/44`, `863/47`):**
  - `nest-hap-cam.step2-known-good` (`6d6ff32e...`): **`4/24` spectral cues**, `stale=143`, `burst=47`, `unf=5`.
  - `nest-hap-cam.idr-paced` (`ae2b5957...`): **`4/24` spectral cues**, `stale=143(r=143 p=0)`, `burst=47`, `unf=5`.
  - Both binaries share the exact same unbounded `on_audio_udp_readable()` drain loop and destructive `talk_pacer_clamp_stale()` (`count > 20 -> keep 8 = 160 ms`), so reverting to Step 2 does **not** fix burst speech loss.
- **Origin attribution without guessing from RSSI:** Existing userspace `dt` maxima cannot separate network/driver batching from local event-loop starvation. New `talk_rx.h` captures kernel arrival timestamps (`SO_TIMESTAMP` / `SCM_TIMESTAMP`), socket drop counters (`SO_RXQ_OVFL`), and monotonic clock-jump checks to classify every `>= 400 ms` gap as `pre` (pre-socket/network/driver), `queued` (local socket backlog), `mixed`, or `unknown`.

### 1.2 Why Live Video Quality Was Poor
1. **HAP advertisement cap:** `SupportedVideoStreamConfiguration` in `homekit/native/camera.c` previously advertised `1280×720` as the highest resolution even when `nest_rtsp` encoded `1920×1080`.
2. **Mid-stream `vbr=132` misclassified as thumbnail Preview:** Audited all HAP R2 video TLV tags, field widths, and little-endian byte orders in `camera.c` — `vbr=299` and `vbr=132` are authentic Apple Home values. Archived `/tmp/rtsp.log` shows `15:27:26 PLAY hk_vbr=299` → `15:27:30 (+4 s) SET_PARAMETER hk_vbr=132` → `15:28:42` automatic upward `SET_PARAMETER hk_vbr=299` → `15:28:47 (+5 s) SET_PARAMETER hk_vbr=132`. This confirms iOS `AVConference` stayed in Live View and was applying bandwidth pressure (likely reacting to `900 kbps` exceeding its `299 kbps` hint and `1920×1080` SPS into an advertised `1280×720` stream). Previously, `nest_abr` treated any `hk_req_kbps <= 200` as thumbnail `hk-preview` (`400 kbps`), and `parse_selected_video_rtp()` overwrote omitted `RECONFIGURE` fields (`MTU`/`RTCP`/dimensions) with defaults.

---

## 2. Implemented Local Fixes (Opt-In, Preserving All Known-Good Defaults)

- **Explicit HAP session-state tracking & H.264 SPS logging (`homekit/native/camera.c`, `rtsp_client.{h,c}`, `nest_rtsp/nest_abr.{h,c}`, `nest_rtsp/nest_rtsp.c`):**
  - `parse_selected_video_rtp()` tracks per-field presence flags so mid-stream `RECONFIGURE` (`cmd == 4`) preserves omitted `MTU`, `RTCP`, `width`, `height`, and `fps`.
  - Explicitly classifies streams as `preview` (`START_SESSION` `<= 640px`), `live` (`START_SESSION` HD), `constrained` (mid-stream bitrate-only drop keeping HD width), or `lowres` (mid-stream resolution downgrade `<= 640px`), and sends loopback-only `X-HomeKit-Mode` alongside `X-HomeKit-Bitrate` on `PLAY` and `SET_PARAMETER`.
  - `nest_abr` maps `preview`/`lowres` → `hk_preview_bps` (`600`/`400 kbps`), `constrained` → `hk_constrained_bps` (`1,200`/`700 kbps`), and `live` → `hk_live_bps` (`2,000`/`900 kbps`), restores the active mode after Talk cooldown, never raises bitrate above `preview`/`lowres` during Talk, and keeps legacy `NONE` fallback intact.
  - Parses incoming H.264 SPS NALs (ISO/IEC 14496-10 §7.3.2.1.1, Baseline/Main/High + 4:2:0 crop) and logs `[hap] video-sps svc=%d sps=%ux%u requested=%ux%u mode=%s` once per stream.
- **`--burst-talk` (`homekit/native/talk_rx.h`, `talk_pacer.{h,c}`, `camera.c`, `state.c`):**
  - Bounds inbound Talk UDP reads to `TALK_RX_LIMIT = 4` packets and `TALK_RX_BUDGET_US = 8000` us per event-loop turn (preventing 47-packet decode bursts from blocking the 20 ms pacer).
  - Replaces the destructive `160 ms` depth clamp with time-compressed crossfade recovery (`joins`) on queued real speech + PLC thinning (`thin_plc`) and a bounded `TALK_BURST_MAX_AGE_MS = 720 ms` local queue age ceiling.
  - Fixes a timer re-arm edge case when a long burst drains after the `300 ms` grace period.
  - Extends `--half-duplex-talk` hold window across sub-`900 ms` inbound gaps so microphone encoding does not toggle on and off between bursts.
  - Logs `[hap] talk-rx(...)` with `stamp`, `kernel_gap`, `queue`, `overflow`, `gaps(pre/queued/mixed/unknown)`, `cb`, `yields`, `beat_late`, `train`, `joins`, `thin_plc`.
- **`--rtsp-1080p` (`homekit/native/camera.c`, `state.c`, `native.h`):**
  - Opt-in flag (requires `--rtsp`) adding `1920×1080 @ 30 fps` to `SupportedVideoStreamConfiguration` without transcoding or changing the RTSP encoder.
  - Logs `[hap] video-window` (delivered payload `kbps`, `fps_x10`, `send_fail`, `relay_loss`, `wait_idr`) alongside controller-requested dimensions (`stream start: ... w=... h=... fps=...`).
- **Clean TEARDOWN shutdown under heavy video load (`homekit/native/rtsp_client.c`):**
  - After sending authenticated `TEARDOWN` + `shutdown(SHUT_WR)`, keeps the half-closed fd for a non-blocking `75 ms` `finish_close` timer so concurrent inbound RTP cannot RST the peer before it reads `TEARDOWN` (`30/30` across `3` stress runs).
- **Supervisor opt-in flags (`homekit/native/trial-supervisor.sh`, `test-supervisor.sh`):**
  - Supports `TRIAL_TALK_MODE=default|burst-full|burst-half` and `TRIAL_RTSP_1080P=0|1` while keeping all strict safety guards intact (`MIN_MEMFREE_KB=65536`, `MAX_HAP_RSS_KB=16384`, `MAX_RTSP_RSS_KB=12288`, `MAX_DVR_TXQ_BYTES=150000`, `MAX_CPU_PCT=85` × `2` ticks).

---

## 3. Target `600 / 2000 / 1200 kbps` 1080p Evaluation & Full vs Half-Duplex Comparison

### 3.1 Video Quality & Delivered Throughput (`homekit/native/test-quality.py`, `1920×1080 @ 30 fps`, 1 IDR/s)
| Phase | Old Target (`400/900/700`) | New Target (`600/2000/1200`) | SSIM Gain | PSNR Gain | Verified Encrypted Loopback Receiver |
| --- | --- | --- | --- | --- | --- |
| Preview | `400 kbps` (`0.96040` / `33.11 dB`) | **`600 kbps`** (`0.96376` / `33.63 dB`) | `+0.00336` | **`+0.52 dB`** | `90` frames, `29.6–29.96 fps`, `640–656 kbps`, `0` loss |
| Live View | `900 kbps` (`0.97108` / `35.01 dB`) | **`2000 kbps`** (`0.98335` / `38.31 dB`) | `+0.01227` | **`+3.30 dB`** | `90` frames, `29.0–29.76 fps`, `2,037–2,092 kbps`, `0` loss |
| Active Talk | `700 kbps` (`0.96373` / `33.51 dB`) | **`1200 kbps`** (`0.97624` / `36.01 dB`) | `+0.01251` | **`+2.50 dB`** | `180` frames, `29.1–29.57 fps`, `1,253–1,273 kbps`, `0` loss |

### 3.2 Full-Duplex vs Half-Duplex Under Identical 4-Burst HYBRID `0x68` Stress (ARM1176 QEMU)
| Binary & Mode | Spectral Cues Retained | Speaker Frames Sent | Stale Real Dropped | Local Queue Age Peak | Mic Packets Sent During Talk | `tlat` Max |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| `step2-known-good` (full) | `4/24` | `82` | `143` | `142 ms` | `218` | `22 ms` |
| `idr-paced` (full) | `4/24` | `82` | `143` | `161 ms` | `219` | `20 ms` |
| **`burst-1080p` (`--burst-talk`, full)** | **`24/24`** | **`160`** | **`0`** | **`616 ms`** | **`221`** | **`11 ms`** |
| **`burst-1080p` (`--burst-talk --half-duplex-talk`, half)** | **`24/24`** | **`160`** | **`0`** | **`621 ms`** | **`1`** | **`6 ms`** |

*Note: QEMU/macOS timings do not measure physical ARM1176 camera CPU load. Half-duplex does not remove pre-socket network bursts (that is solved by `--burst-talk`), but it eliminates concurrent mic Opus encoding and acoustic echo during `1,200 kbps` Talk, creating the CPU headroom needed for higher-bitrate 1080p video.*

---

## 4. Automated Verification Commands

```bash
# 1. Historical log verification + ASan/UBSan 1800s RTP endurance & gap attribution
python3 homekit/native/test-burst.py
# 2. Bit-exact incremental relay parity
cc -std=c99 -O2 -Wall -Wextra -Werror homekit/media/relay.c homekit/media/test.c -o /tmp/t_relay && /tmp/t_relay
# 3. ABR state machine (including 600/2000/1200 + 299->132 reconfigure)
cc -std=c99 -O2 -Wall -Wextra -Werror nest_rtsp/nest_abr.c nest_rtsp/test_abr.c -o /tmp/t_abr && /tmp/t_abr
# 4. Intel + ARMv6 builds, static ARMv6 audit, 6/6 Intel + 3x30 teardown stress, 7/7 QEMU ARM1176
python3 homekit/native/build.py cam
homekit/build/native/py/bin/python homekit/native/build.py arm cam
homekit/build/native/py/bin/python homekit/native/audit-arm.py nest-hap-cam
bash homekit/native/test-qemu-arm.sh
# 5. BusyBox supervisor (13/13) & rollback (11/11) suites
bash homekit/native/test-supervisor.sh
bash homekit/native/test-rtsp-rollback.sh
```

---

## 5. Consolidated Hardware Qualification Result (PASSED — Known-Good Half-Duplex Candidate)

Completed on an Indoor A0005 (RAM-only, `ext_rtsp=0`, zero flash writes) using:
- `nest-hap-cam.burst-1080p-v2-known-good` (`e4cc7d37...`, `--burst-talk --half-duplex-talk --rtsp-1080p`)
- `nest_rtsp.hk-mode-known-good` (`f08b50c7...`, clean `HEAD` without unstaged LIVE555 edits, experimental `--homekit-abr --hk-preview-kbps 600 --hk-live-kbps 2000 --hk-talk-kbps 1200`)

Measured hardware highlights:
- **Video:** Actual H.264 SPS `1920×1080` across all streams; Apple Home requested `640×360 (hint=132)` for Preview and `1280×720 (hint=299)` for Live View with `0` mid-stream `RECONFIGURE` downgrades (`Wi-Fi -72..-75 dBm`). Delivered `1,539–2,369 kbps` (`1,882 kbps` steady) in Live and `1,194–1,249 kbps` steady during Talk at `29.9–30.1 fps`, `0` `send_fail`, `0` `relay_loss`.
- **Speech (`8` sessions, `95.9 s`, `4,793` frames, `24 kHz` HYBRID `0x68`):** `4,675` real frames sent + `118` time-compressed joins = **`4,793/4,793` (`100.0%`)**, `2` PLC, **`0` stale drops**, **`0` ring/socket overflows**. Main `64.4 s` Talk: `lat avg 114 ms / peak 181 ms`, `dt_max 59 ms`, `tlat 30 ms/0`, `rtsp_cb 29 ms (g40=0)`.
- **Burst attribution (`talk-rx`):** Session 1 showed a `300 ms` local queue spike (`kernel_gap=27 ms`) absorbed with `0` stale drops; Session 3 captured a `1,080 ms` pre-socket gap (`kernel_gap=1080 ms`, `queue=20 ms`, `gaps=1(pre=1, queued=0)`).
- **Resources & Rollback:** Idle `7.5%` CPU, Live `2,000 kbps` `66.0%` avg (`60–71%`), sustained `64.4 s` half-duplex Talk `1,200 kbps` `55.6%` avg (`50–60%`), `hap_rss <= 1,744 kB`, `rtsp_rss <= 1,404 kB`, `MemFree >= 103,448 kB`. Automatic rollback restored stock `/mnt/dropcam/nest_rtsp` cleanly with zero `/tmp` leftovers and unchanged `/mnt/dropcam` checksums.

### 5.1 Run 3 Full-Duplex (`hd=0`) A/B Trial & Final Recommendation
Repeated on Camera 1 with the exact same binaries (`e4cc7d37...` + `f08b50c7...`), `600/2000/1200 kbps`, `--burst-talk --rtsp-1080p`, changing **only** duplex mode to full-duplex (`hd=0`, Wi-Fi `-65..-68 dBm`):
- **Speech & Video:** `2,020 + 101 joins = 2,121/2,121` (`100%`) original frames across `9` sessions (`42.4 s`), `1` PLC, `0` stale drops, `0` overflows, `0` video `send_fail`/`relay_loss`. Caught a live `RECONFIGURE` (`640×360 hint=132 mode=lowres` → `600 kbps (hk-lowres)` → upward recovery `1280×720 hint=299 mode=live` → `1200/2000 kbps`) proving `vbr=132` is an explicit `640×360` downgrade and verifying post-reconfigure `[hap] video-sps` (`sps=1920x1080`). Captured a `1,247 ms` gap attributed cleanly to `pre=1, queued=0` (`kernel_gap=1,246 ms`).
- **CPU Cost of Full-Duplex:** Active Talk CPU jumped from **`55.6%` avg (`60%` max)** in Run 2 (`hd=1`) to **`74.9%` avg (`66–88%` max; `79.0%` avg in final Talk segment)** in Run 3 (`hd=0`), hitting **`88%`** on one 5 s tick (one tick from the `85% × 2` safety abort) even at strong `-65 dBm` Wi-Fi.
- **Recommendation:** Adopt **Half-Duplex (`--burst-talk --half-duplex-talk --rtsp-1080p`, `600/2000/1200 kbps`)** as the primary standalone candidate for sustainable CPU headroom (`~25–30%` below `85%`) and echo-free audio on hardware without AEC. Full-duplex at `1,200 kbps` + `24 kHz` leaves insufficient safety headroom under movement or weak Wi-Fi.
