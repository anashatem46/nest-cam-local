# HomeKit Prototype & Trial Rollback Procedures

## Mac Prototype Rollback

- Stop `camera.js` with `Ctrl-C` / `SIGTERM`; confirm no `go2rtc` or `ffmpeg` child listeners remain.
- Remove the accessory from Apple Home before retiring a test identity. Preserve `<NEST_HAP_STATE>` (`0700`) for persistence tests.

## Future On-Device Trial Rollback Rules

- Never restart `nest_rtsp` to stop an experimental HomeKit process (preserve `STOP_ENCODE -> ENTER_IDLE -> audio_close` ordering and cold-boot GPIO 42 sequencing).
- Terminate only the recorded HomeKit trial PID after verifying `/proc/<PID>/exe` matches the staged binary hash.
- Verify existing `nest_rtsp`, `nest_onvif`, watchdog (`ie_auto.sh`), and NVR/DVR streams remain unaffected.
