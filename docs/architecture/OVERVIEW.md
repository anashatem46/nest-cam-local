# Architecture Notes

- `nest_rtsp/`: Single-threaded `select()` RTSP server interfacing with Ambarella IAV (`H.264` main stream, `NV12` preview/JPEG, motion grid) and ALSA `libasound` (`WM8974` 8 kHz PCMU capture and backchannel playback).
- `nest_onvif/`: Single-threaded ONVIF Profile S HTTP/SOAP + WS-Discovery daemon (`port 80`, `UDP 3702`), reading `/tmp/nest_motion.state` and invoking `SIGUSR1` on `nest_rtsp` for snapshots.
- `web/`: Client-side TypeScript + Vite WebUSB DFU flasher using a 1.2 KB ARMv6 EP1 bulk-out loader (`web/firmware/fast_loader.c`) and non-destructive UBIFS `mtd9` mounting.
- `homekit/` (on `feature/native-homekit`): Mac `go2rtc` HAP prototype launcher plus freestanding ARMv6 C media relay, session pool, talkback packetizer, and ONVIF-to-HAP motion adapter.
