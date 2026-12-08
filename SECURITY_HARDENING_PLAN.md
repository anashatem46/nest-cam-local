# Security Hardening Plan — Nest Cam Local Firmware

**Target Codebase:** `/Users/aanshatem/nest-cam-local-main` (`1.2.1-local`)  
**Companion Report:** [SECURITY_AUDIT.md](file:///Users/aanshatem/nest-cam-local-main/SECURITY_AUDIT.md)  
**Operational Constraints:**
- Preserve working 1080p H.264 video for **OBS** and **HiLook DVR (`192.168.1.17`)** (including HiLook RTSP Digest, `/stream1/track1`, `/stream1/track2`, and aggregate `PLAY /stream1` compatibility).
- **Do NOT touch** `audio.mode`, WM8974 registers, I²S, DSP, or ALSA settings.
- Coordinate with concurrent **ONVIF Push** development in `nest_onvif/`.
- Test all C changes offline with ASan/UBSan + QEMU ARMv6 + `workspace/test_digest.py` / `workspace/test_setup_connections.py` before any staged deployment (`workspace/switch-rtsp.sh`-style atomic swap + verified rollback).

---

## 1. Implementation Order & Milestones

| Phase | Scope | Target Findings | Risk to Existing Video / DVR |
|---|---|---|---|
| **Stage 0 (Immediate)** | Router/VLAN isolation & DHCP DNS lockdown (zero camera edits) | `FIND-008`, `FIND-014` | None |
| **Stage 1 (Critical Auth & DoS)** | `nest_onvif` Digest nonce/realm/URI validation, `/update` `tar` pre-check & CSRF/UI fixes, WS-Security nonce cache, fail-closed auth, log rotation | `FIND-001`, `FIND-002`, `FIND-004`, `FIND-005`, `FIND-007` | Low (test `stale=true` Digest & WS-Security with HiLook + `.8`/`.12` NVR) |
| **Stage 2 (RTSP Auth & Availability)** | `nest_rtsp` idle connection timeout, `extract_digest_param` & `session_matches` fixes, fail-closed auth, `/dev/urandom` per-connection nonces + `nc` check, disable Basic by default | `FIND-003`, `FIND-004`, `FIND-006`, `FIND-011` | Medium (must verify HiLook DVR Digest flow + OBS reconnects) |
| **Stage 3 (Non-Blocking ONVIF & Events)** | Non-blocking `nest_onvif` HTTP state machine, XML comment/escaping fixes, PullPoint per-IP cap, ONVIF Push security guardrails | `FIND-005`, `FIND-012`, `FIND-013`, `FIND-015` | Low–Medium (test concurrent PullMessages + `GetSnapshotUri`) |
| **Stage 4 (Compiler, Dropbear, OS Hygiene)** | PIE + Full RELRO + stack canaries, `dropbear/build.sh` SHA-256 pinning, `shadow.ts` min length, `/mnt/dropcam` file perms, SSH pubkey hardening, `syslogd` `-R` cleanup | `FIND-009`, `FIND-010`, `FIND-013`, `FIND-014` | Low (test ELF compatibility with `ld-2.13.so` in QEMU first) |

---

## 2. Detailed Proposed Fixes & Compatibility Analysis

### Stage 0 — Network Isolation Strategy (Zero Camera Changes)
- **Action:**
  1. Reserve static DHCP IP `192.168.1.15` for camera MAC `18:b4:30:5f:89:01`.
  2. Place camera on an isolated Camera/IoT VLAN with **default-deny WAN egress and WAN ingress** (blocks all internet access, prevents accidental port exposure, and blocks external DNS `94.140.14.14`/`94.140.15.15`).
  3. Permit stateful LAN firewall rules **only** from trusted endpoints:
     - `192.168.1.17` (HiLook DVR) & NVR hosts (`192.168.1.8`, `192.168.1.12`) -> `192.168.1.15` TCP `80`, TCP `554`, and associated UDP RTP/RTCP ports (if UDP transport is used) + UDP `3702` (only if discovery needed).
     - Admin workstation -> `192.168.1.15` TCP `22` (SSH) and TCP `80` (for `/update`).
  4. Optionally provide a **local** NTP server on the router/NVR (`192.168.1.1`) if clock synchronization is desired without WAN access.
- **Acceptance Criteria:** Camera cannot reach any WAN IP or public DNS (`nc`/`ping` test fails); HiLook DVR and OBS continue streaming 1080p video uninterrupted.

---

### Stage 1 — `nest_onvif` Critical Authentication, `/update`, & Log Hardening

1. **Fix HTTP Digest Authentication (`FIND-001`):**
   - Maintain a static ring buffer of `32` issued challenges: `{ char nonce[33]; uint32_t issued_ms; uint32_t last_nc; }`, seeded from `/dev/urandom` (128-bit hex).
   - In `verify_auth(method, headers, body, req_path)`:
     - Require `strcmp(realm, "NestCamOutdoor") == 0`.
     - Look up `nonce` in the issued ring buffer and require age `<= 300000 ms` (5 minutes). If expired/unknown and `response` would otherwise match (or simply on unknown/expired nonce), return `401` with `stale="true"` in `WWW-Authenticate` so legitimate NVRs seamlessly re-authenticate.
     - Enforce `qop`: if present, require `strcmp(qop, "auth") == 0`, non-empty `cnonce`, and valid 8-hex-digit `nc` strictly greater than `slot->last_nc`.
     - Enforce **exact URI binding**: `uri` in the Digest header must match `req_path` (the path from the HTTP request line, or full `http://<host>[:port]<req_path>`). **Never** allow a Digest header signed for `/onvif/*` or `/snapshot.jpg` to authenticate `/update`.
   - Separate or tighten `/update`: optionally require `X-Requested-With: web-ui` on `POST /update` and issue/verify `/update` nonces from a dedicated flag or strict path check.

2. **Fix WS-Security Replay Protection (`FIND-002`):**
   - Maintain a `64`-entry circular replay cache storing `uint8_t token_hash[20]` (`SHA-1(Nonce || Created)`) and `uint32_t seen_ms`. Reject any duplicate `(Nonce, Created)` pair immediately.
   - **Compatibility Guardrail (Clock = `2004-01-10`):** Because the camera has no battery RTC and currently has no NTP daemon, do **not** enforce strict `|time(NULL) - Created| <= 300s` until system time is verified synced (`time(NULL) > 1700000000`), OR sync via local NTP / `SetSystemDateAndTime` first. Once synced, enforce `±300s` skew window; until synced, rely on the `64`-entry nonce replay cache + monotonic sequence/TTL.
   - Add an optional `-W` / `--no-plaintext-wsse` flag (or config option) to reject WS-Security `PasswordText` for deployments where all NVRs use `PasswordDigest` or HTTP Digest.

3. **Fail-Closed Authentication (`FIND-004`):**
   - Remove `if (!g_auth_pass[0]) return true;` in `nest_onvif.c:379` (and `nest_rtsp.c:371`).
   - Require `g_auth_pass[0] != '\0'` by default; return `401`/`403` on all authenticated endpoints if `onvif.conf` is missing/empty unless `--no-auth` is explicitly passed on the CLI.

4. **Harden `/update` Staging & Web UI (`FIND-007`):**
   - Before executing `tar -xzf`, run `tar -tzf /tmp/nest_update.tar.gz` via `popen()` and verify every entry:
     - Reject empty output or `>= 16` entries.
     - Strip optional `./` prefix, reject any remaining `/`, `..`, leading `-`, or whitespace, and verify every entry is in `{SHA256SUMS, VERSION, nest_rtsp, nest_onvif, dropbear, ie_auto.sh, local_start.sh}`.
     - Also run `tar -tvzf` (BusyBox `tar -tvzf` outputs mode flags starting with `-` for regular files; reject `l`/`h`/`d`/`c`/`b`/`p` links/specials) *before* extraction!
   - Replace `localStorage.setItem('nest_auth', ...)` in `handle_update_page()` with in-memory JS state (or `sessionStorage` cleared on unload/sign-out).
   - Enforce `X-Requested-With: web-ui` header on `POST /update` to prevent browser-cached HTTP-auth CSRF.

5. **Bound `/tmp/onvif.log` (`FIND-005`):**
   - Add an `onvif_log()` helper inside `nest_onvif.c` identical to `rtsp_log()` (writes to `/tmp/onvif.log` and rotates to `/tmp/onvif.log.old` at 32 KB), removing unbounded shell `>/tmp/onvif.log` growth.

- **Compatibility Risk:** Low–Medium. HiLook DVR, UniFi Protect, and `.12` NVR must be tested with `stale="true"` Digest re-challenges and WS-Security replay cache (different nonces per SOAP call).
- **Acceptance Criteria:**
  - Replaying a `POST /onvif/device_service` Digest header to `POST /update` returns `401`.
  - Replaying an identical WS-Security `(Nonce, Created)` SOAP request returns `401`.
  - Missing/empty `onvif.conf` returns `401`/`403` on RTSP, ONVIF, and `/snapshot.jpg`.
  - Malicious `.tar.gz` containing `../` or symlink is rejected with `400` before extraction.
  - `/tmp/onvif.log` stays bounded `<= 64 KB` total (`onvif.log` + `onvif.log.old`).

---

### Stage 2 — `nest_rtsp` Authentication, Parser Fixes, & Idle-Client DoS Protection

1. **Idle / Unauthenticated Client Timeout (`FIND-006`):**
   - Add `uint32_t connected_ms;` and `uint32_t last_rx_ms;` to `rtsp_client_t`.
   - In `poll_rtsp()`, if `!c->playing && (now - c->last_rx_ms >= 15000u)`, close the idle connection (`close_tcp(c, "RTSP idle timeout")`).
   - If `MAX_CLIENTS` is full on `accept()`, evict the oldest `!c->playing` client (if any) rather than refusing new connections.

2. **Fix Digest Parameter Substring Match & `Session:` Length Bypass (`FIND-011`):**
   - Update `extract_digest_param()` (in both `nest_rtsp.c` and `nest_onvif.c`) so `key=` only matches when preceded by start-of-string, space, tab, or `,`.
   - Update `session_matches()` so `rtsp_header()` distinguishes "header absent" vs "header buffer overflow (`len >= cap`)". Return `false` (`454 Session Not Found`) if `Session:` is oversized, and return `false` if `c->session[0]` is set and `Session:` is omitted on `PLAY`/`TEARDOWN`/`GET_PARAMETER`/`SET_PARAMETER`.

3. **Rotate Nonces & Enforce `nc` / Disable Basic Auth (`FIND-003`):**
   - Seed a 128-bit server secret from `/dev/urandom` at startup.
   - Generate nonces per connection (`rtsp_client_t.nonce[33]`) or time-bucketed HMAC/MD5 nonces with a per-client monotonic `last_nc` counter when `qop="auth"` is used (add `qop="auth"` to `WWW-Authenticate: Digest` challenge, while still verifying legacy RFC 2069 responses for the per-connection nonce if a client omits `qop`, so HiLook compatibility is guaranteed).
   - Remove `WWW-Authenticate: Basic` by default (gate behind `--allow-basic` if ever needed).
   - **Preserve HiLook Patches:** Keep `digest_uri_matches()`, `public_rtsp_url()`, and `described_stream1_url` + `setup_alias` intact!

- **Compatibility Risk:** Medium (touches RTSP auth path used by HiLook DVR and OBS).
- **Acceptance Criteria:**
  - `workspace/test_digest.py` and `workspace/test_setup_connections.py` pass 100% (expanded with `cnonce=`-before-`nonce=`, 70-byte `Session:`, `nc` replay, and 8-idle-client DoS tests).
  - Live HiLook DVR (`192.168.1.17`) and OBS display live moving video cleanly.

---

### Stage 3 — Non-Blocking `nest_onvif`, XML Sanitization, & ONVIF Push Guardrails

1. **Non-Blocking HTTP Request Parsing (`FIND-005`):**
   - Move HTTP header/body reading into a small fixed array of non-blocking client slots (e.g., `MAX_HTTP_CLIENTS = 8`) driven by `select()`, with a strict 5-second header/SOAP inactivity timeout (and non-blocking or chunked `/update` timeout), so slowloris cannot freeze `nest_onvif` or PullPoint events.
2. **XML Parser & Escaping Hardening (`FIND-012`):**
   - Skip `<!-- ... -->` comments and `<![CDATA[...]]>` in `onvif_xml_get_tag()`.
   - XML-escape (or strip `<>&"'` from) `msg_id` in `handle_wsd_packet()` and `action` in `send_soap_unsupported()`.
3. **PullPoint & Alias Hardening (`FIND-013`):**
   - Store `struct in_addr peer_addr;` on `subscription_t`; cap active PullPoint subscriptions at `2` per peer IP (evicting the oldest idle subscription from the same IP if exceeded).
   - Gate the `admin` -> `root` username alias behind an explicit flag or remove it if unused by NVRs.
4. **ONVIF Push (`Subscribe` / `ConsumerReference`) Security Guardrails (`FIND-015`):**
   - For the separate ONVIF Push implementation:
     - **Strict numeric IPv4 `ConsumerReference` only** (`inet_pton` on parsed host, reject hostnames -> prevents `glibc 2.13` `getaddrinfo` **CVE-2015-7547**, DNS rebinding, and unexpected DNS queries).
     - Require callback IP == authenticated `Subscribe` client IP (or explicitly configured subnet), port `1..65535`, HTTP only, no redirects (`3xx` treated as delivery error).
     - Non-blocking `Notify` socket with 1.5s connect/send timeout, max 8 notifications queued per subscription, auto-drop subscription after 3 consecutive failures.

- **Compatibility Risk:** Low–Medium.
- **Acceptance Criteria:** Slowloris connection on port `80` does not delay concurrent `GetCapabilities` or `PullMessages`; ASan/UBSan XML comment & PullPoint tests pass; Push rejects `127.0.0.1`, `169.254.x.x`, `192.168.75.x`, and hostname URLs.

---

### Stage 4 — Compiler Hardening, Supply Chain, & OS Hygiene

1. **Compiler & Linker Flags (`FIND-009`):**
   - Update `nest_rtsp/Makefile`, `nest_onvif/Makefile`, and `dropbear/build.sh` to compile with `-fPIE -fstack-protector-strong` and link with `-pie -Wl,-z,relro,-z,now`.
   - Remove `--disable-harden` from `dropbear/build.sh` (test in QEMU `arm1176` against `libc-2.13.so` + `ld-2.13.so` to verify full `PIE` + `RELRO` + `BIND_NOW` + `__stack_chk_fail` startup).
2. **Supply-Chain & Flasher Validation (`FIND-010`, `FIND-013`):**
   - Pin `DROPBEAR_SHA256` in `dropbear/build.sh` and verify before extracting.
   - Increase minimum `rootPassword` length in `web/src/crypto/shadow.ts` from `4` to `12` (and warn on weak passwords in `web/src/main.ts`).
   - Change `update_config=1` to `update_config=0` in `examples/wpa_supplicant.conf.example` and `web/src/flasher/payload.ts`.
3. **Device OS Hygiene (`FIND-014`):**
   - `chmod 600` on `/mnt/dropcam/{keycert.pem,weave_private_key,weave_keycert,weave_pairing_code,secret}` and remove unused `dropbear_host_key` (`0644`) after confirming only `dropbear_ed25519_host_key` (`0600`) is used.
   - Install SSH public key in persistent storage (e.g., `/mnt/dropcam/authorized_keys` linked or copied at boot by `ie_auto.sh` since `/etc/ambrwfs` behavior varies by rootfs) and consider `dropbear -R -s -g` (disable password logins).
   - Remove `-R 127.0.0.1` from `syslogd` if possible (note: `bootstrap.sh` is on rootfs; low priority).

- **Compatibility Risk:** Low (QEMU `LD_BIND_NOW=1` verification catches any `glibc 2.13` dynamic-linker issues before touching the camera).
- **Acceptance Criteria:**
  - `readelf`/ELF check confirms `ET_DYN (PIE)`, `NX`, `RELRO` + `BIND_NOW`, and `__stack_chk_fail` on `nest_rtsp`, `nest_onvif`, and `dropbear`.
  - QEMU smoke test passes with camera `libc-2.13.so` and `ld-2.13.so`.
  - Live validation (only after explicit owner approval) via `workspace/switch-rtsp.sh`-style staged atomic swap confirms OBS + HiLook DVR moving video and untouched audio settings (`audio.mode=off`).
