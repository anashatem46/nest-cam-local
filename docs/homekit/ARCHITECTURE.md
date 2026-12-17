# HomeKit Architecture

## Design Split: Mac Reference Prototype vs Future Target Service

1. **Mac Reference Prototype (`homekit/camera.js`)**
   - Uses a pinned `go2rtc` `1.10.0` executable as a disposable HAP reference accessory.
   - Serves synthetic 720p Constrained Baseline H.264 + Opus audio by default, or optional read-only authenticated camera RTSP (`/stream1#backchannel=0`) with H.264 passthrough and PCMU-to-Opus transcoding.
   - Isolates all management/readiness HTTP checks onto an ephemeral `0700` Unix domain socket (`api.unix_listen`) with `allow_paths` restricted solely to `/pair-setup` (unpaired) and `/pair-verify` (paired).

2. **Future On-Camera Native Service (Planned)**
   - Target hardware runs Ambarella A5s, ARMv6 soft-float, Linux 2.6.38.8, glibc 2.13, where modern Go runtimes are unsupported and multi-threaded `pthread` workloads risk the stock `futex_wait` kernel oops.
   - Architecture calls for a separate single-thread C process consuming loopback authenticated RTSP (`nest_rtsp`) and `/tmp/nest_motion.state` so encoder stability and NVR/DVR recording remain isolated from HomeKit crashes or slow clients.

## Proposed Native Media & Session Flow

1. Bounded H.264 RTP depacketizer/repacketizer (`homekit/media/relay.c`): PT 96 single-NAL and FU-A collection into a static 192 KiB access-unit buffer (up to 64 NALs), dropping damaged frames before fan-out and gating recovery on the next IDR frame.
2. Session lifecycle (`homekit/media/session.c`): Two-slot non-allocating pool with monotonic timers, owner verification, and callback-driven teardown.
3. Talkback packetizer (`homekit/media/talkback.c`): Session-gated 20 ms PCMU RTP framing over interleaved RTSP backchannel.
4. Motion reducer (`homekit/events/motion.py`): Consumes `tns1:VideoSource/MotionAlarm` (`Initialized` / `Changed`), deduplicates timestamps/topics, and formats `EVENT/1.0 200 OK` (`application/hap+json`) payloads for subscribed HAP sessions.
