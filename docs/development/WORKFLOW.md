# Workflow & Build Quick Reference

- **WebUSB Flasher**: `cd web && npm ci && npm test && npm run build`
- **ARMv6 Cross-Build**: `make -C nest_rtsp ROOTFS="$ROOTFS"` and `make -C nest_onvif ROOTFS="$ROOTFS"` (requires `arm-linux-gnueabi-gcc` and extracted glibc 2.13 sysroot).
- **ABI Verification**: Confirm `readelf -V` shows only `GLIBC_2.4`..`GLIBC_2.13` and `NEEDED` does not include `libpthread.so.0`.
