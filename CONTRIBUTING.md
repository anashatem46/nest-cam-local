# Contributing

1. **Check Existing Branches & Upstream**: Sync with `upstream/main` (`hcampbell98/nest-cam-local`) before starting new work so fixes are not duplicated.
2. **Keep Changes Focused**: One logical fix or feature per branch/PR, with automated host tests (and ARMv6 cross-build / QEMU verification for C changes).
3. **Respect Kernel & ABI Constraints**: Target code in `nest_rtsp/` and `nest_onvif/` must compile cleanly with `-Wall -Wextra -Werror`, stay single-threaded (`select()`, no `libpthread`), and link only symbols `<= GLIBC_2.13`.
4. **Sanitize Before Committing**: Use RFC 5737 test IPv4s (`192.0.2.x`), placeholder credentials, and environment variables instead of personal paths or LAN addresses.
