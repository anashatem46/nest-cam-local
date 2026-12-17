# Verification & Regression Suites

- `tests/test_digest.py` (on `develop` / `fix/rtsp-digest-compatibility`): Compiles `nest_rtsp/nest_rtsp.c` in-memory harness and tests HiLook, LIVE555, exact-track, and negative Digest/Basic auth sequences (`TEST_TCP_ONLY=1` skips UDP socket checks in restricted sandboxes).
- `web/src/__tests__/flasher.test.ts`: Vitest suite verifying generated `local_start.sh`, `ubiatt2048`, CPIO packaging, and shadow hashing.
- `homekit/check.sh` (on `feature/native-homekit`): Runs Node startup/identity checks, ASan/UBSan C media tests, ARMv6 freestanding object compilation, talkback Opus-to-PCMU fixture, and ONVIF-to-HAP motion fixture.
