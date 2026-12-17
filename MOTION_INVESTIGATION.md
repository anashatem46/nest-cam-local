# ONVIF Push Motion Events Investigation & Implementation (`nest_onvif`)

The December 7 sections document the original ONVIF implementation. Camera 1 now runs that ONVIF binary and the later LIVE555/audio encoder.

## December 9 follow-up on the missing Hik-Connect notifications

### Camera and recorder evidence

- Camera 1 was on the same boot `8fde1220-9fc3-4589-9cec-a2ff277e418a` used for the prior live checks. The active binaries were `nest_rtsp` PID 1940, SHA-256 `8c50f95a5cb6dfdb92ba5a5cea12a22304fde1e461734ccac0df9c2e12664352`, and `nest_onvif` PID 945, SHA-256 `b67f6cf32c90d6a68a6683a4d2b4dec6a6ef390681a95280ffa877a694f78b82`. Each used one sleeping thread. The encoder had nine file descriptors and about 1,940 KiB RSS. ONVIF had five descriptors and 764 KiB RSS. Free RAM was about 106 MiB. These observations show no evidence of resource exhaustion during the sample. [Camera baseline](workspace/live-motion-investigation.9Hn8FM/camera-baseline.txt)
- The user reported the last two Hik-Connect Event Messages at 00:28 and 00:29 Cairo time. The earlier capture preserved three acknowledged `MotionAlarm=true/false` pairs, including two additional pairs before the 00:30 test subscription. The full camera log retained six further pairs acknowledged by `192.168.1.11:30960`, for nine pairs total in that log. The firmware emits each `Pushed MotionAlarm` line after an HTTP 2xx callback response. The log has no per-event timestamps, so the individual pairs cannot be matched one-to-one to the two Hik-Connect entries. [Earlier push capture](workspace/live-motion-cam1.WbkZLz/push-before.txt), [Retained ONVIF log](workspace/live-motion-investigation.9Hn8FM/onvif-before.log), [Push response handler](nest_onvif/nest_events.c)
- At baseline the state file contained `0 1796787778`, an idle state published at 05:42:58 Cairo time. The last JPEG was written at 00:36:42. Motion is sampled from preview luma every fifth encoded frame, independently of the JPEG scheduler. The detector examines a 48 × 32 grid, requires at least 16 adjacent changed cells, uses luma delta thresholds of 16 by day and 20 at night, and cancels candidates after a sub-threshold sample. It uses 160 ms onset debounce, 2.5 s idle hold and 1.2 s IR settling. The state file is atomically replaced on initialization or transition, so a stable modification time while idle is expected. Motion state publication hours after the last JPEG confirms operation with `--snapshot-interval 0`. [Detector](nest_rtsp/nest_motion.c), [Preview scheduling](nest_rtsp/nest_rtsp.c)
- A short, read-only syscall trace of the ONVIF process observed two live Renew requests from the DVR, both for subscription prefix `ae9bd881`. They arrived at 03:58:34 and 03:59:04 UTC, requested `PT60S`, and both returned HTTP 200 with a new expiry 60 seconds from the reported current time. The same subscription was created earlier in the retained log, received hundreds of Renew requests, and was active during the six additional acknowledged motion pairs. The camera's reported UTC was about one to two seconds ahead of the Mac during this check. The DVR returned HTTP 404 at the standard time-service path, so its current wall clock remains unverified. The syscall trace saved HTTP metadata only. [DVR renewal responses](workspace/live-motion-investigation.9Hn8FM/dvr-renewals-verified.json), [DVR clock probe](workspace/live-motion-investigation.9Hn8FM/dvr-clock-check.json)
- The separate PullPoint observer received both topics with `Initialized=false`. The first run completed 79 pulls and two successful renewals. The follow-up completed 140 pulls and four successful renewals, extending past its initial 60-second lease. The simultaneous SSH observer saw an unchanged idle state across 214 samples. The physical stimulus was unavailable, so no controlled start/end or cooldown repeat was performed. This confirms polling and renewal on the live camera while idle. Push and PullPoint have separate slot quotas, and the live DVR renewed while the diagnostic observer was polling. [Initial PullPoint](workspace/live-motion-investigation.9Hn8FM/ambient-pull.jsonl), [Follow-up PullPoint](workspace/live-motion-investigation.9Hn8FM/controlled-pull.jsonl), [State samples](workspace/live-motion-investigation.9Hn8FM/camera-motion-samples.txt)

### Finding and remaining evidence

Camera motion state publication, Push delivery through the DVR's HTTP acknowledgement, and DVR subscription renewal all worked after the time of the last reported Hik-Connect message. The user saw movement in DVR video around the later time, with no notification. Video alone does not identify whether that movement triggered a DVR alarm, and HTTP 2xx alone cannot confirm that a recorder stored or forwarded a notification. The DVR's local event record and refreshed Hik-Connect history for the same timestamp are needed to distinguish DVR event processing from notification delivery. No motion threshold, camera configuration, DVR setting, or firmware change was made during this follow-up.

From the repository root, the retained diagnostics can be reused with the active Camera 1 SSH master. The two observers create only a temporary diagnostic PullPoint or attach a bounded trace that detaches automatically.

```sh
ssh -o BatchMode=yes -S ~/.ssh/nest-motion-cam1.sock -O check root@192.168.1.15
python3 workspace/live-motion-investigation.9Hn8FM/pull-observe.py /tmp/nest-motion-pull-new.jsonl 90
python3 workspace/live-motion-investigation.9Hn8FM/dvr-renew-observe.py /tmp/nest-dvr-renew-new.json
```

---

## 1. Live Findings Before Modification

Read-only inspection of the running camera (`root@192.168.1.15`) established:

- **Motion state source**: `nest_rtsp/nest_motion.c` publishes `/tmp/nest_motion.state` (`%d %ld\n`, e.g. `0 1073749259`) cleanly on motion transitions (`MOTION_ON_MS = 160`, `MOTION_OFF_MS = 2500`).
- **Installed `nest_onvif`**: `PID 950` running `/mnt/dropcam/nest_onvif -p 80 -r 554 -i wlan0 -c /mnt/dropcam/onvif.conf`, size `132644` bytes, SHA-256 `a8e84b9ea5c28bab1a837bddf956924863b8ab8088f6471f3e893466d2d739db` (local backup saved at `backups/before-onvif-push/nest_onvif`).
- **`/tmp/onvif.log` action counts** (`15,432` lines observed):
  - `14,908 POST /onvif/events_service action=Subscribe auth=OK peer=192.168.1.12` (~2 requests/sec retry loop against HTTP 500 `ter:ActionNotSupported`)
  - `38 POST /onvif/device_service action=SetSystemDateAndTime auth=OK peer=192.168.1.12`
  - `38 POST /onvif/device_service action=GetSystemDateAndTime auth=OK peer=192.168.1.12`
  - `5 POST /onvif/events_service action=GetEventProperties auth=OK peer=192.168.1.12`
- **Live HiLook `Subscribe` SOAP capture** (3 s read-only `strace -p 950 -e trace=read`):
  - The HiLook DVR (`peer=192.168.1.12`) authenticates with WS-Security `UsernameToken` `PasswordDigest` + `Nonce` + `Created` (`2026-12-07T03:13:11Z`) and sends `wsa:Action = http://docs.oasis-open.org/wsn/bw-2/NotificationProducer/SubscribeRequest`.
  - `<wsnt:ConsumerReference><wsa:Address>` is `http://192.168.1.12:30960/0f01a8c0_80` (little-endian hex encoding of `192.168.1.15` + `_80`), with `<wsnt:InitialTerminationTime>PT60S</wsnt:InitialTerminationTime>`.
  - HiLook alternates two `TopicExpression` filters (both `Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet"`):
    1. `tns1:VideoSource/MotionAlarm`
    2. An empty `<wsnt:TopicExpression ...></wsnt:TopicExpression>` element.
  - **Root cause #1 (empty `TopicExpression`)**: In the existing PullPoint parser (`create_subscription`), `onvif_xml_get_tag(xml, "TopicExpression", ...)` returned `true` with `""`, causing `filter_topics("")` to return mask `0` (suppressing all events instead of subscribing to all topics).
- **Camera Clock Synchronization**:
  - Live `date -u` on the camera returned `Sat Jan 10 15:49:58 UTC 2004`; `ps` confirmed BusyBox `ntpd` is not running (`/mnt/dropcam/local_start.sh` does not launch `ntpd`).
  - `/tmp/nest_motion.state` therefore wrote `2004` epochs (`1073749259`).
  - HiLook sent `SetSystemDateAndTime` 38 times to sync the camera clock, which `nest_onvif` rejected with HTTP 500 `ActionNotSupported`. Leaving event `UtcTime` / `TerminationTime` in `2004` while the DVR runs in `2026` risks stale-event or immediate-expiration rejection.

---

## 2. Implementation Summary

Only ONVIF files under `nest_onvif/` were modified (`nest_events.h`, `nest_events.c`, `nest_onvif.c`).

### `nest_onvif/nest_events.h` (37 lines)
- Added `onvif_now()`, `events_set_trusted_peers()`, and `events_set_motion_path()`.
- Updated `events_request(..., peer_ip, host_ip)`, `events_poll(rfds, wfds, max_fd, timeout)`, and `events_io(rfds, wfds)` so the single-threaded `select()` loop drives both PullPoint reads and non-blocking Push TCP connect/send/read I/O.

### `nest_onvif/nest_events.c` (1,332 lines)
- **WS-BaseNotification Push Engine**:
  - Separate slot quotas: `MAX_PULL_POINTS = 8` PullPoint slots and `MAX_PUSH_SUBS = 8` Push slots (`MAX_SUBSCRIPTIONS = 16`), sweeping expired slots on creation so PullPoint and Push cannot starve each other.
  - Supports `Subscribe` (`/onvif/events_service`, returning `wsnt:SubscribeResponse` with `wsa:Action = http://docs.oasis-open.org/wsn/bw-2/NotificationProducer/SubscribeResponse`, `SubscriptionReference`, `CurrentTime`, `TerminationTime`), `Renew`, `Unsubscribe`, and automatic expiration (`wsnt:ResourceUnknownFault`).
  - Supports `<wsa:To>` subscription-ID fallback lookup for `Renew`/`Unsubscribe` if sent to `/onvif/events_service` without `/<id>`.
  - Empty `<TopicExpression></TopicExpression>` now resolves cleanly to `ALL_EVENTS`; explicit `TopicExpression` (`Concrete` / `ConcreteSet`) and ONVIF `ItemFilter` (`MessageContent`) are preserved for both PullPoint and Push.
- **Notification Structure & Delivery**:
  - Shared `format_notification_message()` generates `<wsnt:NotificationMessage>` for both `tns1:VideoSource/MotionAlarm` (`Source="VideoSource_1"`, `State="true|false"`) and `tns1:RuleEngine/CellMotionDetector/Motion` (`IsMotion="true|false"`), emitting `PropertyOperation="Initialized"` on initial state and `PropertyOperation="Changed"` on `0 -> 1` (motion-start) and `1 -> 0` (motion-end).
  - Outbound `Notify` (`wsa:Action = http://docs.oasis-open.org/wsn/bw-2/NotificationConsumer/Notify`) uses non-blocking sockets integrated into `select()` (`PUSH_IDLE -> PUSH_CONNECTING -> PUSH_SENDING -> PUSH_READING`), `PUSH_CONNECT_MS = 1500`, `PUSH_IO_MS = 1500`, bounded ring queue `EVENT_QUEUE_SIZE = 16` (oldest-drop), batching up to `PUSH_BATCH_LIMIT = 4`, and `MAX_PUSH_RETRIES = 2` (`250 ms`, `1000 ms`, then bounded drop + `2000 ms` cooldown). Unreachable or tarpitted consumers cannot block `nest_onvif`, RTSP streaming, or motion sampling (`POLL_MS = 125 ms`).
- **SSRF Prevention & Callback Validation**:
  - Scoped `xml_get_scoped_tag("ConsumerReference", "Address")` prevents SOAP header `<wsa:ReplyTo><wsa:Address>` from hijacking callback extraction.
  - `validate_push_callback()` enforces `http://` only, strict dotted-quad IPv4 literal (via `inet_pton` + `inet_ntop` roundtrip check; no DNS hostnames), rejects `@` userinfo, fragments (`#`), control chars / CRLF header injection, port `0` or out-of-range, unspecified (`0.0.0.0/8`), link-local (`169.254.0.0/16`), multicast/reserved (`>= 224.0.0.0`), and camera self-IP/port loopback.
  - Trust policy:
    - Default (no allowlist): rejects loopback (`127.0.0.0/8`), requires RFC1918 private LAN (`10/8`, `172.16/12`, `192.168/16`), and requires `callback_ip == authenticated_peer_ip`.
    - Explicit allowlist (`push_allow=...` in `onvif.conf` or CLI `-P`): restricts callbacks strictly to explicitly trusted IPs (and requires caller peer match).
  - Peer authorization check also protects Push `Renew`/`Unsubscribe` from other peers.

### `nest_onvif/nest_onvif.c` (1,961 lines)
- Passed `peer_ip` and `host_ip` into `events_request()`, preserved `verify_auth()` on all actions except `GetSystemDateAndTime`, and wired `wfds` into the main `select()` loop (`events_poll` + `events_io`).
- Added `SetSystemDateAndTime` handler (`Manual` calendar-validated UTC applied via `settimeofday()`, with `g_clock_offset` fallback if `EPERM`, and `NTP` acceptance) and updated `GetSystemDateAndTime` + `nest_events` wall timestamps to use `onvif_now()`.
- Added optional `push_allow=<csv>` parsing in `load_credentials()` (backwards-compatible with 1-line `user:pass` `onvif.conf`) and `-P` / `-M` flags in `main()`.
- Guarded Linux-only `__xstat`/`SIOCGIFHWADDR`/`ifr_netmask` compatibility cleanly under `#ifdef __linux__` for native macOS testability without changing Linux ARMv6 glibc 2.13 behavior.

---

## 3. Build & Verification Results

### Native macOS Build & Regression Suite (`workspace/test_onvif_push.py`)
- Compiler: `/Library/Developer/CommandLineTools/usr/bin/clang -std=gnu99 -Wall -Wextra -Werror` -> **0 warnings, 0 errors**.
- Test results (`12/12` passed):
  - `PASS 1`: ONVIF authentication enforcement (`401` on missing/bad credentials, `WS-Security` SHA-1 digest verified)
  - `PASS 2`: HiLook `Subscribe` #1 (`tns1:VideoSource/MotionAlarm`) + `Initialized` `Notify`
  - `PASS 3`: HiLook empty `TopicExpression` `Subscribe` #2 matches both motion topics
  - `PASS 4`: Motion-start (`Changed` `true`) and motion-end (`Changed` `false`) Push delivery
  - `PASS 5`: `Renew` and `Unsubscribe` (plus `ResourceUnknownFault` after unsubscribe)
  - `PASS 6`: Subscription expiration (`PT1S`)
  - `PASS 7`: Non-blocking behavior with closed port + TCP tarpit consumers (healthy subscriber notified in `10 ms` native / `113 ms` QEMU)
  - `PASS 8`: Callback validation & SSRF rejection (`https://`, DNS hostnames, `169.254.169.254`, `8.8.8.8`, `@` userinfo, self-port loopback, `#frag`, CRLF injection, mismatched peer IP, and default policy blocking `127.0.0.1`)
  - `PASS 9`: PullPoint regression (`CreatePullPointSubscription`, `PullMessages`, `Unsubscribe`)
  - `PASS 10`: `SetSystemDateAndTime` & `GetSystemDateAndTime` + `Notify` `UtcTime` clock sync (normalizing stale `2004` motion file epoch `1073749259`)
  - `PASS 11`: `onvif.conf` `push_allow=`, header `ReplyTo` scope isolation, and ONVIF `ItemFilter`
  - `PASS 12`: Retry exhaustion (`1 + 2 = 3` attempts), bounded drop, cooldown, and clean recovery

### ARMv6 Candidate Binary & QEMU Verification
- Built inside `debian:bookworm-slim` (`linux/amd64`) against camera sysroot `workspace/camera-rootfs.E1xsV5` (`/lib/libc-2.13.so`, `/lib/ld-2.13.so`) using `make ROOTFS=/camera-rootfs`:
  - **0 compiler warnings**
  - ELF check: `Version5 EABI, soft-float ABI`, `Tag_CPU_arch: v6`, `[Requesting program interpreter: /lib/ld-linux.so.3]`, `NEEDED Shared library: [libc.so.6]`
  - Symbol versions: strictly `GLIBC_2.4` and `GLIBC_2.7` (`<= 2.13`)
  - Output artifact: `workspace/hilook-motion/nest_onvif` (`83768` bytes), SHA-256 `b67f6cf32c90d6a68a6683a4d2b4dec6a6ef390681a95280ffa877a694f78b82`
- Full `12/12` regression suite PASSED under `qemu-arm -cpu arm1176 -L /camera-rootfs -E LD_BIND_NOW=1`.

---

## 4. Candidate Deployment & Rollback Procedure (Pending Approval)

Flash space on `/mnt/dropcam` (`ubi1_0`): `4.7M` total, `452.0K` used, `4.3M` free (`9%` used).

### Deployment (Run only after explicit user approval)
1. Verify local backup (`backups/before-onvif-push/nest_onvif` SHA-256 `a8e84b9ea5c28bab1a837bddf956924863b8ab8088f6471f3e893466d2d739db`) matches `/mnt/dropcam/nest_onvif` and preserve an on-camera rollback copy `/mnt/dropcam/nest_onvif.before-hilook-motion`.
2. Stage `workspace/hilook-motion/nest_onvif` onto `/mnt/dropcam/.nest_onvif.new`, verify readback SHA-256 equals `b67f6cf32c90d6a68a6683a4d2b4dec6a6ef390681a95280ffa877a694f78b82`, `chmod 0755`, and atomically `mv /mnt/dropcam/.nest_onvif.new /mnt/dropcam/nest_onvif`.
3. Restart ONLY `nest_onvif` (`kill <old_pid>` so `local_start.sh` respawns `/mnt/dropcam/nest_onvif -p 80 -r 554 -i wlan0 -c /mnt/dropcam/onvif.conf`; leave `nest_rtsp` `PID 2339` and `audio.mode=off` untouched).
4. Verify live HiLook (`192.168.1.12` / `.17`) `SetSystemDateAndTime` + `Subscribe` return `200 OK`, trigger physical motion (`0 -> 1 -> 0` in `/tmp/nest_motion.state`), and confirm `[events] Pushed MotionAlarm=true` / `false`, DVR motion recording playback, and OBS/HiLook RTSP stability.

### Rollback Procedure
```sh
ssh -S ~/.ssh/nest-codex.sock root@192.168.1.15 '
  cp /mnt/dropcam/nest_onvif.before-hilook-motion /mnt/dropcam/.nest_onvif.rollback &&
  chmod 0755 /mnt/dropcam/.nest_onvif.rollback &&
  mv /mnt/dropcam/.nest_onvif.rollback /mnt/dropcam/nest_onvif &&
  killall nest_onvif
'
```
(Fallback if on-camera copy were absent: stream `backups/before-onvif-push/nest_onvif` via SSH to `/mnt/dropcam/.nest_onvif.rollback`, verify SHA-256 `a8e84b9ea5c28bab1a837bddf956924863b8ab8088f6471f3e893466d2d739db`, `mv`, `killall nest_onvif`.)
