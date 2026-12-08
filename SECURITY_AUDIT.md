# Comprehensive Security Audit — Nest Cam Local Firmware

**Target Device:** Nest Cam Indoor Gen 1 (`A0005`, `Coconut`, `hwver=4`, Ambarella A5s ARMv6)  
**Firmware Version:** `1.2.1-local` on stock Linux `2.6.38.8` / `glibc 2.13`  
**Repository Audited:** `/Users/aanshatem/nest-cam-local-main` (upstream `hcampbell98/nest-cam-local`)  
**Audit Date:** 2026-12-07  
**Audit Mode:** Offline source/build review, read-only live device inspection (`192.168.1.15`), and isolated local ASan/UBSan harness verification. No production camera files, services, audio settings, or network settings were modified.

---

## 1. Executive Summary

The `nest-cam-local` (`1.2.1-local`) firmware successfully eliminates Nest/Google cloud dependencies on this unit, replaces open Wi-Fi Telnet with modern-crypto Dropbear SSH (`v2026.94`, Curve25519 + Ed25519 + ChaCha20-Poly1305), and delivers local 1080p H.264 RTSP streaming and ONVIF Profile S support without breaking OBS or HiLook DVR (`192.168.1.17`) operation.

However, the audit identified **1 Critical**, **6 High**, and **7 Medium** security findings—alongside important legacy-platform constraints (`Linux 2.6.38.8` without `CONFIG_NETFILTER`, `glibc 2.13`, unsynchronized system clock stuck in `2004-01-10`) and pre-implementation guardrails for upcoming ONVIF Push (`Subscribe`/`ConsumerReference`) development:

1. **Critical Authentication & Root RCE Chain (`FIND-001`):** `nest_onvif`'s HTTP Digest verification (`verify_auth`) computes expected hashes using the client-supplied `realm`, `nonce`, and `uri` without validating `nonce` against a server-issued challenge, enforcing the `NestCamOutdoor` realm, or matching `uri` against the requested HTTP path. Any LAN attacker who captures one `POST /onvif/...` Digest `Authorization` header can replay it verbatim against `POST /update` to upload a malicious firmware `.tar.gz` and gain persistent `root` code execution.
2. **High-Impact Replay, Fail-Open, and DoS Risks (`FIND-002`–`FIND-007`):**
   - ONVIF WS-Security `UsernameToken` lacks a nonce replay cache and `Created` timestamp validation (compounded by the camera clock remaining at `2004-01-10` without NTP), and permits cleartext `PasswordText`.
   - `nest_rtsp` uses a single process-lifetime static nonce (`g_rtsp_nonce`) derived from `time(NULL)` and `getpid()` with no `nc` tracking, enabling indefinite Digest replay, and advertises cleartext `Basic` auth alongside `Digest`.
   - Both `nest_rtsp` and `nest_onvif` fail open (unauthenticated access to live video, mic audio, snapshots, and ONVIF configuration) if `/mnt/dropcam/onvif.conf` is absent or has an empty password (only `/update` blocks empty passwords).
   - `nest_onvif` handles HTTP connections synchronously inside its `select()` loop (allowing a single stalled client to freeze all ONVIF, snapshots, and events), and `local_start.sh` redirects `nest_onvif` stdout/stderr to an unrotated `/tmp/onvif.log` (already `1.2 MB` on the `66.1 MB` tmpfs due to repeated `Subscribe` requests from `192.168.1.12`).
   - `nest_rtsp` has `MAX_CLIENTS = 8` with no idle/unauthenticated timeout, allowing 8 idle TCP connections to port `554` to permanently block OBS and the HiLook DVR.
3. **HiLook Compatibility Assessment:** The existing HiLook RTSP Digest patches (`digest_uri_matches`, connection-scoped `described_stream1_url` + `setup_alias`, `public_rtsp_url`) **do not** introduce an authentication bypass and properly bind `SETUP` track aliases to an authenticated `DESCRIBE` on the same TCP connection. They should be preserved.
4. **Cloud Isolation Verified:** Stock `photon` is absent on this rootfs and `/usr/bin/connect` is bind-mounted over by `/tmp/dummy_sleep`; no outbound cloud connections were observed. However, DHCP sets external DNS servers (`94.140.14.14`, `94.140.15.15`) and a default gateway (`192.168.1.1`), so router/VLAN egress blocking is still necessary to guarantee isolation.

---

## 2. Threat Model

| Threat Scenario | Realistic Risk? | Primary Exposure / Path | Current Posture & Verdict |
|---|---|---|---|
| **Unauthorized access from local network** | **High (Realistic)** | LAN clients reaching TCP `80`, `554`, `22`, UDP `3702` | **Exposed.** Unauthenticated `GetSystemDateAndTime`, WS-Discovery, and fail-open behavior if `onvif.conf` is blank; `FIND-001`–`FIND-004` allow replay/bypass by LAN observers. |
| **Compromised IoT devices on same network** | **High (Realistic)** | Compromised LAN peer scanning/sniffing/replaying traffic | **High Risk.** No host firewall (`CONFIG_NETFILTER` disabled); unencrypted HTTP/RTSP traffic allows Digest/Basic sniffing and `FIND-001` escalation to root RCE. |
| **Accidental internet exposure** | **Critical (Realistic if port-forwarded)** | UPnP or manual router port forwarding of `80`, `554`, or `22` | **Severe.** Cleartext HTTP/RTSP, static/unverified Digest nonces, `POST /update` RCE via replay (`FIND-001`), and password SSH on port `22`. |
| **Unauthorized video or audio streaming** | **High (Realistic)** | TCP `554` (`nest_rtsp`), TCP `80` (`/snapshot.jpg`) | **Weakened.** Replayable Digest nonces (`FIND-002`, `FIND-003`), cleartext Basic auth, and unencrypted RTP/RTSP/HTTP streams. Audio is currently `off`. |
| **Credential theft** | **High (Realistic)** | On-wire sniffing, browser `localStorage`, `/mnt/dropcam/onvif.conf` | **Exposed.** HTTP Basic / WS-Security `PasswordText` send raw/base64 credentials in cleartext; `/update` UI caches Basic header in `localStorage`; `onvif.conf` stores plaintext password. |
| **Remote command execution** | **Critical (Realistic on LAN)** | `POST /update` in `nest_onvif` (`FIND-001`, `FIND-007`) | **Confirmed Chain.** Sniffed `POST /onvif/*` Digest header replays to `POST /update`, allowing arbitrary `ie_auto.sh` / ELF upload as `root`. |
| **Malicious ONVIF or RTSP requests** | **Medium–High (Realistic)** | TCP `80` (`nest_onvif`), TCP `554` (`nest_rtsp`), UDP `3702` | **DoS & Injection.** Synchronous HTTP freeze (`FIND-005`), 8-slot RTSP starvation (`FIND-006`), XML injection in WSD/SOAP errors (`FIND-012`), `Session:` length bypass (`FIND-011`). Memory parsers (`nv12_jpeg`, `receive_talk_rtp`) held up cleanly under ASan/UBSan. |
| **Persistent compromise** | **High (Realistic post-RCE)** | Writable `/mnt/dropcam` (`mtd9`) and writable `/` (`ubi0:rootfs`) | **No Integrity Lock.** Both `mtd9` and `/` (`ubi0:rootfs` via `/etc/ambrwfs`) are mounted `rw,sync`; `ie_auto.sh`, `local_start.sh`, `/etc/inittab`, and `/etc/shadow` can be modified persistently as root. |
| **Unauthorized firmware modification** | **High (Realistic)** | `POST /update` (LAN) or physical DFU USB (`4255:0001`) | **Unsigned Bundles.** `/update` only checks a self-supplied `SHA256SUMS` inside the `.tar.gz` (integrity, not authenticity) and extracts via BusyBox `tar` before validation (`FIND-007`). Physical DFU is an unauthenticated hardware bootloader capability (expected/residual). |
| **Supply-chain compromise** | **Medium (Realistic)** | `dropbear/build.sh`, GitHub release / `gopro-usb-tools` | `pages.yml` pins `gopro-usb-tools` commit and SHA-256 hashes; `web/` verifies `HD2-firmware.bin` + `manifest.json` SHA-256. However, `dropbear/build.sh` fetches `dropbear-2026.94.tar.bz2` over HTTPS without checksum/GPG verification (`FIND-010`). |
| **Privacy leakage / cloud contact** | **Low–Medium (Mostly Mitigated, LAN Risk)** | Stock `connect`/`photon` vs unencrypted LAN streams & `syslogd` | Stock cloud daemons are neutralized (`dummy_sleep` / absent). Remaining risks: unencrypted RTSP/HTTP on Wi-Fi, DHCP external DNS (`94.140.14.14`), and world-readable stock Nest certs/keys (`keycert.pem`, `weave_private_key`, `secret`) on `/mnt/dropcam`. |
| **Denial of service against camera** | **High (Realistic)** | TCP `80`, TCP `554`, `/tmp` tmpfs (`66.1 MB`) | **Multiple Practical Vectors.** 8 idle sockets exhaust `nest_rtsp` (`FIND-006`); 1 slowloris socket freezes `nest_onvif` (`FIND-005`); unrotated `/tmp/onvif.log` (`1.2 MB`) risks filling `/tmp` (`FIND-005`); 8 PullPoint subscriptions (`PT1H`) starve NVR motion events (`FIND-013`). |

---

## 3. Firmware and Service Inventory

### 3.1 Live Device & OS Baseline (Observed Read-Only on `192.168.1.15`)

| Attribute | Observed Value | Notes / Discrepancy |
|---|---|---|
| **Hardware / SoC** | Ambarella A5s (`ARMv6-compatible rev 5 (v6l)`, `Coconut`), `hwver=4` | `README.md` documents Nest Cam Outdoor (`hwver=5`); this unit is Nest Cam Indoor Gen 1 (`A0005`). |
| **Firmware `VERSION`** | `1.2.1-local` | `/mnt/dropcam/VERSION` |
| **Kernel** | `Linux NestCam 2.6.38.8 #81 PREEMPT Tue Apr 2 18:49:38 UTC 2019` | EOL; `CONFIG_NETFILTER`, `CONFIG_SYN_COOKIES`, `CONFIG_STRICT_DEVMEM`, `CONFIG_SECURITY` all **unset**. `randomize_va_space=2`. |
| **C Library** | `glibc 2.13` (`/lib/libc-2.13.so`, `/lib/ld-2.13.so`) | EOL legacy runtime. |
| **Userland / Tools** | `BusyBox v1.19.3` (SUID `04755` `/bin/busybox`), `OpenSSL 1.0.2e`, `wpa_supplicant v2.0-Nest_2017a` | No `iptables` kernel support despite `/usr/sbin/iptables` binary existing on rootfs. |
| **System Clock** | `2004-01-10` (no NTP daemon running) | Breaks real-time timestamp freshness checks (`WS-Security Created`) and log correlation. |
| **Filesystems** | `ubi0:rootfs` mounted `rw,sync` on `/`; `ubi1_0` (`mtd9`) mounted `rw,sync` on `/mnt/dropcam`; `tmpfs` (`66.1 MB`) on `/tmp` | Rootfs is writable (`/etc/ambrwfs` remounts `/` `rw,sync`). |
| **Audio Mode** | `off` (`/mnt/dropcam/audio.mode`) | Audio investigation paused; `nest_rtsp` started without `--mic` or `--speaker`. |
| **Deployed Hashes** | `nest_rtsp`: `2e11500f...` (`67,256 B`, matches `workspace/hilook-mic/nest_rtsp`)<br>`nest_onvif`: `a8e84b9e...` (`132,644 B`)<br>`dropbear`: `ea7080eb...` (`133,004 B`)<br>`ie_auto.sh`: `39d3f737...` (`2,981 B`, matches repo)<br>`local_start.sh`: `f3615a1b...` (`1,550 B`, differs from repo: sets `lp5521:channel1` LED & `MIRROR_MODE=0` fallback) | Local repo `nest_rtsp/nest_rtsp` (`63,160 B`) is an older binary; `nest_rtsp/nest_rtsp.c` source matches the `hilook-mic` logic. |

### 3.2 Listening Network Services Inventory

| Proto | Bind Address:Port | Process (PID, User) | Auth Required | Intended Clients | Necessary? | Exposure & Risk |
|---|---|---|---|---|---|---|
| **TCP** | `0.0.0.0:554` | `nest_rtsp` (2339, `root`) | RTSP Digest + Basic (fail-open if `onvif.conf` empty) | OBS, HiLook DVR (`192.168.1.17`), NVR (`192.168.1.8`) | **Yes** | Primary video/audio stream. Static nonce (`FIND-003`), 8-client idle DoS (`FIND-006`). |
| **TCP** | `0.0.0.0:80` | `nest_onvif` (950, `root`) | WS-Security / HTTP Digest + Basic (`GetSystemDateAndTime`, `/update` HTML, fallback `200` unauthenticated) | HiLook DVR, NVR (`192.168.1.12`), Admin browser | **Yes** | **Critical** Digest replay -> `/update` RCE (`FIND-001`), WS-Security replay (`FIND-002`), synchronous DoS (`FIND-005`). |
| **UDP** | `0.0.0.0:3702` | `nest_onvif` (950, `root`) | None (WS-Discovery spec) | LAN NVRs (`239.255.255.250:3702`) | Optional (disable once adopted) | Unauthenticated device fingerprinting, XML injection in `<wsa:RelatesTo>` (`FIND-012`), UDP amplification. |
| **TCP** | `0.0.0.0:22` & `:::22` | `dropbear` (879, `root`) | SSH password + Ed25519 pubkey | Admin workstation | **Yes** (if restricted) | Exposed on `wlan0` (both IPv4 and IPv6 link-local); password auth enabled; built with `--disable-harden` (`FIND-009`). |
| **TCP** | `192.168.75.2:23` | `telnetd` (873, `root`) | `/bin/login` (`root` `$6$` shadow) | Physical USB `usb0` rescue only | Rescue only | Not reachable over `wlan0`; requires physical USB access. |
| **UDP** | `0.0.0.0:59592` | `syslogd` (853, `root`) | N/A (outbound client socket) | `127.0.0.1:514` (`-R 127.0.0.1`) | **No** (`-R 127.0.0.1` unnecessary) | Opened by stock `bootstrap.sh` `syslogd -C128 -S -R 127.0.0.1 -L -u <UUID>`; no incoming listener handler. |

*Non-listening / local processes:* `udevd` (root), `dbus-daemon --system` (`dbus`), `getty` (`ttyS0` UART `115200`), `wpa_supplicant` (`root`), `udhcpc` (`root`), `klogd` (`root`), `ie_auto.sh` watchdog loop (`root`), `local_start.sh` supervisor (`root`), and `{connect}` (`/tmp/dummy_sleep` sleeping 3600s).

### 3.3 Component Versions & Applicable CVEs

| Component | Exact Version | Applicable CVEs / Advisories | Non-Applicable / Mitigated CVEs |
|---|---|---|---|
| **Linux Kernel** | `2.6.38.8` (2011) | Legacy kernel lacks `CONFIG_NETFILTER`, `STRICT_DEVMEM`, `SYN_COOKIES`. Local priv-esc (e.g., **CVE-2016-5195** Dirty COW) applies *if* an attacker achieves unprivileged local execution (currently all exposed services run as `root`, so compromise is already `root`). | Netfilter/iptables CVEs (module absent). |
| **glibc** | `2.13` | **CVE-2015-7547** (`getaddrinfo` stack buffer overflow via crafted DNS response): **Not currently triggered** (neither `nest_rtsp` nor `nest_onvif` calls `getaddrinfo`), **but directly applicable if upcoming ONVIF Push resolves DNS hostnames** from `ConsumerReference`. | **CVE-2015-0235** (GHOST `gethostbyname` not used by custom daemons). |
| **BusyBox** | `v1.19.3` | **CVE-2011-5325** / symlink & path-traversal behavior in legacy BusyBox `tar` extraction: **Applicable** via `nest_onvif` `POST /update` (`system("tar -xzf ...")`) before `lstat()` checks run (`FIND-007`). **CVE-2011-2716** (`udhcpc` option sanitization) if hostile DHCP server present on LAN. | Unused applets (`httpd`, `ftpd`, `wget`) not running. |
| **Dropbear** | `v2026.94` | No known protocol CVEs at time of audit; modern crypto only (`Curve25519`, `Ed25519`, `ChaCha20-Poly1305`). Weakened by `--disable-harden` (`FIND-009`) and unverified download in `dropbear/build.sh` (`FIND-010`). | **CVE-2023-48795** (Terrapin) / legacy CBC/RSA/DH CVEs mitigated by `2026.94` + `localoptions.h`. |
| **wpa_supplicant** | `v2.0-Nest_2017a` | **CVE-2017-13077..13088** (KRACK) & **FragAttacks** (2021) if unpatched in Nest's `v2.0` fork (requires RF proximity; note WPA2-PSK key is also stored in `/mnt/dropcam/wpa_supplicant.conf`). | Enterprise EAP / SAE (WPA3) CVEs not applicable (WPA2-PSK only). |
| **OpenSSL** | `1.0.2e` (3 Dec 2015) | EOL with multiple historical TLS CVEs; however, **not exposed on network** (only invoked locally at boot by `bootstrap.sh` `openssl x509` on `/mnt/dropcam/keycert.pem`). | Remote TLS exploits not applicable (no TLS listener/client active). |

---

## 4. Attack Surface

1. **Wi-Fi / LAN Surface (`wlan0`, `192.168.1.15`):**
   - **TCP 80 (`nest_onvif`):** SOAP endpoints (`/onvif/device_service`, `/onvif/media_service`, `/onvif/imaging_service`, `/onvif/events_service`, `/onvif/deviceio_service`), HTTP `GET /snapshot.jpg`, `GET /update` (and `/admin`), `GET /update/status`, `POST /update`, and catch-all `200 OK`.
   - **TCP 554 (`nest_rtsp`):** RTSP control + interleaved RTP/RTCP (`$`), plus dynamic ephemeral **UDP** ports opened during `SETUP` for RTP/RTCP (and speaker backchannel receive when enabled).
   - **UDP 3702 (`nest_onvif`):** Multicast `239.255.255.250:3702` and unicast `*:3702` WS-Discovery `Probe`.
   - **TCP 22 (`dropbear`):** IPv4 and IPv6 SSH with password and public-key auth.
   - **Wi-Fi RF / DHCP:** `wpa_supplicant` WPA2-PSK client, `udhcpc` DHCP client (accepts gateway and DNS servers from DHCP).
2. **Physical / USB / Hardware Surface:**
   - **USB DFU (`4255:0001`):** Holding the internal tactile DFU button at power-on allows arbitrary RAM kernel/initrd execution via Ambarella USB boot (`web/src/usb/ambarella.ts`). Expected hardware behavior.
   - **USB Ethernet (`usb0`, `192.168.75.2`):** Runs `telnetd` on port `23` and `dropbear` on port `22`.
   - **UART Serial (`ttyS0`, `115200`):** `inittab` runs `/sbin/getty -L ttyS0 115200 vt100` (login prompt requiring root password).
   - **USB Gadget Serial (`enable_gadget_serial`):** If `/mnt/dropcam/enable_gadget_serial` exists, `/usr/bin/usb_serial.sh` spawns an **unauthenticated root shell** (`getty -n -l /bin/ash`) on `ttyGS0` (currently disabled/file absent).

---

## 5. Severity-Ranked Vulnerability & Finding Summary

| ID | Severity | Component | Summary | Status |
|---|---|---|---|---|
| **FIND-001** | **Critical** | `nest_onvif` | HTTP Digest skips nonce/realm/URI validation -> sniffed ONVIF Digest replays to `POST /update` for root RCE | **Confirmed** |
| **FIND-002** | **High** | `nest_onvif` | WS-Security lacks nonce replay cache & timestamp check (`2004` clock); allows `PasswordText` | **Confirmed** |
| **FIND-003** | **High** | `nest_rtsp` | Single static predictable `g_rtsp_nonce` (`time^pid`), no `nc` replay check; Basic auth offered | **Confirmed** |
| **FIND-004** | **High** | `nest_rtsp`, `nest_onvif` | Fail-open authentication when `onvif.conf` is missing/empty (all streams/ONVIF/snapshots) | **Confirmed** |
| **FIND-005** | **High** | `nest_onvif`, `local_start.sh` | Synchronous HTTP client loop freezes daemon; unrotated `/tmp/onvif.log` (`1.2 MB`) risks tmpfs DoS | **Confirmed** |
| **FIND-006** | **High** | `nest_rtsp` | `MAX_CLIENTS=8` with no idle/unauthenticated timeout allows trivial permanent RTSP DoS | **Confirmed** |
| **FIND-007** | **High** | `nest_onvif` (`/update`) | Unsigned `.tar.gz` bundles, BusyBox `tar` extraction prior to manifest/type checks, `localStorage` password exposure | **Confirmed** |
| **FIND-008** | **Medium** | Kernel / OS | No kernel `netfilter`/`iptables`, `SYN_COOKIES`, or `STRICT_DEVMEM`; `ubi0:rootfs` mounted `rw,sync` | **Confirmed** (Platform/OS) |
| **FIND-009** | **Medium** | Build / ELF hardening | `dropbear` (`--disable-harden`) & `nest_onvif` `No-PIE`/`No-RELRO`; `nest_rtsp` lacks canary; `FORTIFY_SOURCE=0` | **Confirmed** |
| **FIND-010** | **Medium** | Supply Chain / Flasher | `dropbear/build.sh` downloads tarball without hash/GPG check; `shadow.ts` permits 4-char root password | **Confirmed** |
| **FIND-011** | **Medium** | `nest_rtsp` | `extract_digest_param` substring match (`cnonce` matches `nonce`); `Session:` >=64B bypasses `session_matches` | **Confirmed** |
| **FIND-012** | **Medium** | `nest_onvif` | Unescaped XML in WSD `<wsa:RelatesTo>` and SOAP error `<s:Text>`; `onvif_xml_get_tag` parses XML comments | **Confirmed** |
| **FIND-013** | **Medium** | `nest_events`, Auth | PullPoint 8-slot `PT1H` exhaustion; hidden `root` username alias; `wpa_supplicant` `update_config=1` | **Confirmed** |
| **FIND-014** | **Low** | Network / Filesystem | Cleartext RTSP/HTTP on Wi-Fi; `0644` stock keys/certs in `/mnt/dropcam`; SSH password auth + `:::22` | **Confirmed** |
| **FIND-015** | **Info (Design)** | `nest_events` (Push) | Guardrails for upcoming ONVIF Push (`ConsumerReference` SSRF, redirects, `glibc 2.13` `getaddrinfo` CVE-2015-7547) | **Design Review** |

---

## 6. Detailed Technical Findings

### FIND-001 — HTTP Digest Cross-Endpoint & Arbitrary-Nonce Replay Leading to Root RCE
- **Severity:** Critical
- **Affected Component:** `nest_onvif` (`nest_onvif/nest_onvif.c`)
- **Exact Location:** `verify_auth()` lines `432–462`; `send_401()` lines `525–528`; `handle_update_upload()` line `1441`.
- **Supporting Evidence:**
  - `send_401()` generates a predictable nonce (`"nestcam-%ld-%d"`, `time(NULL)`, `getpid()`) and immediately discards it without storing it anywhere.
  - `verify_auth()` extracts `user`, `realm`, `nonce`, `uri`, `resp`, `qop`, `nc`, `cnonce` from the `Authorization: Digest` header and computes `HA1 = MD5(user:realm:g_auth_pass)`, `HA2 = MD5(method:uri)`, and `expected`. It **never** validates that `nonce` was issued by the server, **never** checks `realm == "NestCamOutdoor"`, and **never** checks that `uri` matches the HTTP request path.
  - Confirmed via local ASan harness (`test_onvif_audit.c`): a `Digest` header signed for `POST /onvif/device_service` with `realm="FakeRealm"` and `nonce="arbitrary-forged-nonce"` returned `ACCEPTED` when passed to `verify_auth("POST", ...)` for `POST /update`.
- **Attack Prerequisites:** Ability to observe one `POST` HTTP Digest header on the LAN (e.g., from an NVR/DVR polling `/onvif/device_service` or `/onvif/events_service`, which happens continuously over unencrypted HTTP), OR ability to MITM/sniff Wi-Fi traffic.
- **Potential Impact:** Complete bypass of HTTP Digest URI/nonce binding. A LAN attacker replays a sniffed ONVIF `POST` Digest header against `POST /update` (`method` is identically `POST`) with a crafted `.tar.gz` containing a valid self-computed `SHA256SUMS` and malicious `ie_auto.sh` / `local_start.sh` / ELF binary, achieving **persistent root Remote Code Execution**.
- **Confidence Level:** Confirmed (source + ASan unit verification).
- **Safe Verification Method:** Offline unit test calling `verify_auth("POST", hdrs_for_update_with_onvif_uri, "")` against `nest_onvif.c`.
- **Recommended Mitigation:**
  1. Maintain a bounded ring buffer (e.g., 16–32 slots) of server-issued random 128-bit nonces from `/dev/urandom` with monotonic creation timestamps (e.g., 5-minute TTL) and `nc` tracking (or single-use/sliding window).
  2. Enforce `strcmp(realm, "NestCamOutdoor") == 0`, `qop == "auth"`, and exact `uri` matching against the HTTP request target (`path`).
  3. **Require a dedicated confirmation or fresh nonce/method-bound Digest for `/update`** (and disallow cross-service Digest reuse).
- **Compatibility Implications:** Standard HTTP Digest clients (browsers, `curl --digest`, NVRs) automatically sign the exact `uri` they request and use the server-supplied `nonce` and `realm`. Re-challenge with `stale=true` on unknown/expired nonces ensures seamless NVR re-auth.
- **Regression Test Requirements:** Test `POST /update` rejects Digest headers signed for `/onvif/*`, rejects unknown/expired nonces, rejects wrong realm, and accepts fresh `stale=true` retry flows.

---

### FIND-002 — ONVIF WS-Security Lacks Nonce Replay Protection, Timestamp Validation, and Disables Clock Synchronization
- **Severity:** High
- **Affected Component:** `nest_onvif` (`nest_onvif/nest_onvif.c`), Camera OS clock
- **Exact Location:** `verify_auth()` lines `381–409`; live camera clock (`2004-01-10`).
- **Supporting Evidence:**
  - `verify_auth()` parses `<Username>`, `<Password>`, `<Nonce>`, and `<Created>` via `onvif_xml_get_tag()`.
  - If `<Password>` equals `g_auth_pass` (`PasswordText`), it returns `true` immediately (line `388`)—sending the password in cleartext.
  - For `PasswordDigest`, it computes `Base64(SHA1(Base64Decode(Nonce) || Created || Password))`, **never checks whether `Nonce` was previously seen**, and **never parses or validates `Created` against current time**.
  - Confirmed via ASan harness: a WS-Security token with `<wsu:Created>1999-01-01T00:00:00Z</wsu:Created>` was accepted twice (`ok=1 replay=1`).
  - On the live camera, system date is `2004-01-10` because no NTP client runs, even though `GetSystemDateAndTime` (`nest_onvif.c:797`) advertises `<tt:DateTimeType>NTP</tt:DateTimeType>`.
- **Attack Prerequisites:** LAN traffic visibility (sniffing any ONVIF SOAP `POST` request from HiLook/UniFi/HA).
- **Potential Impact:** Any captured ONVIF SOAP request can be replayed indefinitely across sessions and reboots to invoke `SetImagingSettings` (blinding/toggling IR-cut/LEDs), `GetStreamUri`, `GetUsers`, `CreatePullPointSubscription`, etc.
- **Confidence Level:** Confirmed.
- **Safe Verification Method:** Offline test submitting identical WS-Security XML with `1999-01-01T00:00:00Z` twice to `verify_auth()`.
- **Recommended Mitigation:**
  1. Add a bounded LRU/ring-buffer WS-Security nonce replay cache (e.g., 64 recent `(nonce_hash, created)` entries).
  2. Enforce clock-skew/freshness validation on `Created` **only when** system time is valid (or optionally via NTP / `SetSystemDateAndTime`, or relative drift per-client once synced; note offline isolated LAN cameras without NTP may stay at 2004 unless an NVR/router provides NTP or `SetSystemDateAndTime` is implemented—see Compatibility!).
  3. Provide a config flag to disable `PasswordText` once all local NVRs are confirmed to use `PasswordDigest` or HTTP Digest.
- **Compatibility Implications:** **High care needed!** Because the camera has no RTC battery and currently lacks an NTP client (clock = `2004-01-10`), strict `|now - Created| < 300s` would **immediately break HiLook DVR and UniFi Protect** unless either: (a) local NTP sync (`ntpd` to router/NVR) is confirmed active, (b) ONVIF `SetSystemDateAndTime` is supported, or (c) freshness uses a sliding window anchored to synchronized time while **always** enforcing the nonce replay cache regardless of wall clock.
- **Regression Test Requirements:** Test duplicate `(Nonce, Created)` rejection, old timestamp rejection (when synced), and HiLook/NVR WS-Security `GetStreamUri` + `GetProfiles` acceptance.

---

### FIND-003 — `nest_rtsp` Static Predictable Digest Nonce, Missing `nc` Replay Protection, and Basic Auth Exposure
- **Severity:** High
- **Affected Component:** `nest_rtsp` (`nest_rtsp/nest_rtsp.c`)
- **Exact Location:** `g_rtsp_nonce` line `203`, `2459–2464`; `rtsp_verify_auth()` lines `377–435`; `handle_rtsp_request()` line `1057`.
- **Supporting Evidence:**
  - `g_rtsp_nonce` is computed once at startup from `md5_hex("nest-rtsp-<time>-<pid>")` (`time(NULL)` and `getpid()` are predictable).
  - It never rotates or expires during process lifetime, and `nc` (nonce count) is not checked for uniqueness/monotonicity or even required when `qop=auth` is sent (`qop[0]` check at line `428` accepts empty `nc`/`cnonce`).
  - Line `1057` sends `WWW-Authenticate: Basic realm="NestCamOutdoor"` in every `401`, prompting some clients to send `user:pass` in cleartext base64 on every RTSP request.
- **Attack Prerequisites:** LAN sniffing or offline brute-force / replay of captured RTSP `Authorization` headers.
- **Potential Impact:** Indefinite replay of captured RTSP `DESCRIBE`/`SETUP`/`PLAY` headers (unauthorized video/audio access); cleartext credential exposure if a client picks `Basic`.
- **Confidence Level:** Confirmed.
- **Safe Verification Method:** Inspect `401` challenges across multiple connections (same static nonce) and verify in `test_digest.py` harness that replaying identical `nc=00000001` succeeds repeatedly.
- **Recommended Mitigation:**
  1. Seed nonce secret from `/dev/urandom` at startup; issue per-connection nonces (or time-bucketed HMAC/MD5 nonces with `stale=true` on expiry) and enforce monotonic/non-reused `nc` when `qop=auth`.
  2. Disable `Basic` auth by default (keep an explicit `--allow-basic` or config option only if a legacy client requires it).
- **Compatibility Implications:** **Test carefully with HiLook DVR (`192.168.1.17`) and OBS!** HiLook DVR keeps one TCP connection or opens periodic connections; per-connection nonces with `401 stale=true` work with standard Digest clients, and HiLook already uses `Digest` (not `Basic`).
- **Regression Test Requirements:** Run `workspace/test_digest.py`, `workspace/test_setup_connections.py`, plus new tests for nonce rotation, `nc` replay rejection, and live HiLook + OBS verification.

---

### FIND-004 — Fail-Open Unauthenticated Access When `onvif.conf` Is Missing or Empty
- **Severity:** High
- **Affected Component:** `nest_rtsp` (`nest_rtsp/nest_rtsp.c`), `nest_onvif` (`nest_onvif/nest_onvif.c`)
- **Exact Location:** `nest_rtsp.c:371` (`if (!g_auth_pass[0]) return true;`); `nest_onvif.c:379` (`if (!g_auth_pass[0]) return true;`); `nest_rtsp.c:2441` (`--no-auth`).
- **Supporting Evidence:**
  - If `/mnt/dropcam/onvif.conf` is absent, unreadable, truncated without `:`, or contains `admin:\n`, both daemons silently allow **all** RTSP video/mic streaming, JPEG snapshots (`/snapshot.jpg`), and ONVIF SOAP actions (`GetUsers`, `SetImagingSettings`, `CreatePullPointSubscription`, `GetStreamUri`) without any credentials. (Only `/update` and `/update/status` reject empty passwords with `403`, and `--speaker` disables playback).
  - Live camera currently has a 13-character password configured (`pass_len=13`), so it is **not currently in the fail-open state**, but any config corruption or fresh manual deployment without `onvif.conf` silently exposes the camera wide open.
- **Attack Prerequisites:** Missing/corrupted/blank `onvif.conf`.
- **Potential Impact:** Unauthenticated live video, mic audio, snapshots, and ONVIF control.
- **Confidence Level:** Confirmed (code inspection; mitigated on current live unit by configured 13-char password).
- **Safe Verification Method:** Pass empty/missing `-c` config to isolated local test build (without `--no-auth`).
- **Recommended Mitigation:** Fail **closed** (reject all requests with `401`/`403` and log an error) whenever `-c` is enabled and `g_auth_pass[0] == '\0'`. Allow unauthenticated mode **only** if explicitly requested via `--no-auth` (for isolated lab debugging).
- **Compatibility Implications:** None for properly configured deployments; protects against accidental misconfiguration.
- **Regression Test Requirements:** Verify empty/missing `onvif.conf` causes `401`/`403` on RTSP `DESCRIBE`, ONVIF `POST`, and `GET /snapshot.jpg`.

---

### FIND-005 — Synchronous Blocking HTTP Loop & Unbounded `/tmp/onvif.log` Tmpfs Exhaustion (`nest_onvif`)
- **Severity:** High
- **Affected Component:** `nest_onvif` (`nest_onvif/nest_onvif.c`), `local_start.sh`
- **Exact Location:** `nest_onvif.c:1632–1688, 1871–1875`; `local_start.sh:20`.
- **Supporting Evidence:**
  - `main()` calls `handle_http_client(cfd, &cli.sin_addr)` synchronously (line `1873`). `handle_http_client` sets `SO_RCVTIMEO = 3s` and loops `while (total + 1 < sizeof(req))` reading headers (lines `1643–1650`) and body (`1681–1687`). A client trickling 1 byte every 2 seconds without `\r\n\r\n` stalls the **entire** `nest_onvif` process (HTTP, snapshots, WS-Discovery, and all PullPoint event deliveries) for hours; even a stalled `/update` upload blocks for 30 seconds (`1466`).
  - On the live camera, `local_start.sh:20` runs `nest_onvif ... >/tmp/onvif.log 2>&1` with no log rotation. Because `192.168.1.12` is repeatedly sending `Subscribe` (`ActionNotSupported`), `/tmp/onvif.log` was observed at **`1,217,935` bytes (~1.2 MB)** and growing on `/tmp` (`66.1 MB` tmpfs).
- **Attack Prerequisites:** Unauthenticated TCP connection to port `80` (for slowloris freeze), or sustained ONVIF logging (already happening passively from `192.168.1.12`).
- **Potential Impact:** Complete DoS of ONVIF, motion events, and snapshots; eventual `/tmp` tmpfs exhaustion breaking `/tmp/snapshot.jpg`, `/tmp/nest_motion.state`, `/tmp/rtsp.log`, and `wpa_supplicant` runtime files.
- **Confidence Level:** Confirmed (source + live `/tmp/onvif.log` size `1,217,935 B`).
- **Safe Verification Method:** Check `/tmp/onvif.log` growth on camera; inspect `handle_http_client` blocking `recv` loop.
- **Recommended Mitigation:**
  1. Port `nest_onvif` HTTP header/body reading to non-blocking `select()` client slots (like `nest_rtsp`'s `poll_rtsp` or a small fixed HTTP client table with a strict total request deadline, e.g., 2–5s for headers/SOAP, non-blocking or separate rate-limited state for `/update`).
  2. Implement bounded rotating file logging inside `nest_onvif` (matching `nest_rtsp`'s 32 KB `rtsp.log` / `rtsp.log.old` rotation) instead of unbounded shell `>/tmp/onvif.log` redirection.
- **Compatibility Implications:** Improves reliability for concurrent NVR + DVR connections.
- **Regression Test Requirements:** Test slow/partial HTTP client does not block concurrent `GetCapabilities` or `PullMessages` requests; verify `/tmp/onvif.log` rotates cleanly at 32–64 KB.

---

### FIND-006 — Unauthenticated RTSP Client Slot Exhaustion DoS (`MAX_CLIENTS = 8`)
- **Severity:** High
- **Affected Component:** `nest_rtsp` (`nest_rtsp/nest_rtsp.c`)
- **Exact Location:** `MAX_CLIENTS` line `461`; `poll_rtsp()` lines `1308–1358`.
- **Supporting Evidence:**
  - `nest_rtsp` supports at most `8` concurrent TCP connections (`g_clients[MAX_CLIENTS]`).
  - `TCP_STALL_MS` (`15000 ms`, line `635`) is only evaluated inside `flush_tcp()` when `c->tx_len > 0`. Connected clients that send nothing (or send `OPTIONS` and stay idle) never accumulate `tx_len` and **never time out**.
- **Attack Prerequisites:** Ability to open 8 TCP connections to port `554` (no authentication required).
- **Potential Impact:** Permanently blocks OBS, HiLook DVR, and any legitimate RTSP client from connecting (`accept()` immediately `close(cfd)`s new clients when `slot < 0`).
- **Confidence Level:** Confirmed.
- **Safe Verification Method:** Code audit of `poll_rtsp()` and `flush_tcp()` (no live DoS executed).
- **Recommended Mitigation:** Track `connected_ms` and `last_activity_ms` per `rtsp_client_t`. Disconnect unauthenticated/non-playing idle TCP connections after a short timeout (e.g., 10–15 seconds without valid RTSP activity), and if `slot < 0` on `accept()`, optionally evict the oldest unauthenticated idle socket before rejecting new clients.
- **Compatibility Implications:** Playing clients send `GET_PARAMETER` / `OPTIONS` keep-alives or receive continuous RTP/RTCP (`c->playing == true` is exempt from short pre-auth timeout). Ensure HiLook/OBS idle-before-PLAY takes < 5s (observed HiLook handshake takes < 1s).
- **Regression Test Requirements:** Test 8 idle unauthenticated sockets are reaped after timeout and a 9th authenticated client connects cleanly.

---

### FIND-007 — Firmware `/update` Unsigned Bundles, Pre-Validation `tar` Extraction, and `localStorage` Credential Exposure
- **Severity:** High
- **Affected Component:** `nest_onvif` (`/update` handler and web UI, `nest_onvif/nest_onvif.c`)
- **Exact Location:** `handle_update_page()` lines `1322–1339`; `handle_update_upload()` lines `1503–1615`.
- **Supporting Evidence:**
  - **Unsigned bundles:** `SHA256SUMS` inside the `.tar.gz` only verifies download integrity against itself—there is no cryptographic signature (e.g., Ed25519) verifying bundle origin. Anyone who authenticates (or exploits `FIND-001`) can craft a valid bundle containing a custom `ie_auto.sh` alone (`core_count == 1`).
  - **Unsafe BusyBox `tar` extraction:** Line `1503` runs `tar -xzf /tmp/nest_update.tar.gz -C /tmp/nest_update_stage` as `root` *before* inspecting entries. Although lines `1511` and `1546` check `lstat()` + `S_ISREG` on the 7 whitelisted names afterwards, BusyBox `v1.19.3` `tar` runs before those checks and could process crafted symlinks/hardlinks or unusual member paths during extraction.
  - **Cleartext `Basic` auth in `localStorage`:** Line `1328` executes `localStorage.setItem('nest_auth', a)` where `a` is `'Basic ' + btoa(user + ':' + pass)`. Anyone with browser profile access (or any future XSS) can trivially decode the ONVIF/RTSP password.
  - **CSRF surface if browser caches HTTP auth:** `POST /update` does not require a custom header or CSRF token (only checks `X-Requested-With` to format 401 JSON vs HTTP 401).
- **Attack Prerequisites:** Exploitation of `FIND-001`, compromised admin credential, or XSS/local browser access.
- **Potential Impact:** Arbitrary persistent root code execution via `/mnt/dropcam/{ie_auto.sh,local_start.sh,nest_onvif,nest_rtsp,dropbear}` or path/symlink abuse during extraction; credential theft from `localStorage`.
- **Confidence Level:** Confirmed.
- **Safe Verification Method:** Source review of `nest_onvif.c:1322–1615` and live `tar --help` inspection.
- **Recommended Mitigation:**
  1. Fix `FIND-001` first (strict Digest nonce/URI/realm validation).
  2. Before extracting `tar -xzf`, run `tar -tzf` and verify in C that **every** archive member is a plain basename (no `/`, no `..`, no leading `-`) within the 7-file whitelist (`SHA256SUMS`, `VERSION`, `nest_rtsp`, `nest_onvif`, `dropbear`, `ie_auto.sh`, `local_start.sh`), and reject archives with any extra members, symlinks, or hardlinks (`tar -tvzf` check or minimal in-process tar/zlib/minigzip validation).
  3. Store session auth in memory only (or `sessionStorage` with explicit sign-out), not persistent `localStorage`, and require `X-Requested-With: web-ui` on `POST /update` to block simple cross-site form CSRF.
  4. Long-term: sign release bundles with an Ed25519 key embedded in `nest_onvif` (or keep `/update` disabled by default via flag unless explicitly enabled by admin).
- **Compatibility Implications:** `scripts/build-update-bundle.sh` already packs only plain basenames of the 7 allowed files, so strict `tar -tzf` whitelist validation has zero impact on legitimate bundles.
- **Regression Test Requirements:** Test valid bundle succeeds; test bundle with `../evil`, symlink entry, or extra unlisted file is rejected with `400`; test `POST /update` without `X-Requested-With` is rejected when CSRF protection is enabled.

---

### FIND-008 — Legacy Kernel & Rootfs Limitations (No `iptables`, No `SYN_COOKIES`, Writable `/`)
- **Severity:** Medium (Legacy-Platform Limitation)
- **Affected Component:** Stock Linux `2.6.38.8` kernel & `/etc/ambrwfs`
- **Exact Location:** Live kernel `/proc/config.gz`, `/etc/ambrwfs`, `/proc/mounts`.
- **Supporting Evidence:**
  - `/usr/sbin/iptables` exists on disk, but `/proc/config.gz` confirms `# CONFIG_NETFILTER is not set`, `# CONFIG_SYN_COOKIES is not set`, `# CONFIG_STRICT_DEVMEM is not set`, `# CONFIG_SECURITY_DMESG_RESTRICT is not set`, and `# CONFIG_SECURITY is not set`.
  - `/etc/ambrwfs` executes `mount -o remount,rw,sync /`, leaving `ubi0:rootfs` mounted read-write (`rw,sync`) alongside `/mnt/dropcam`.
  - `/usr/bin/usb_serial.sh` spawns an unauthenticated root shell if `/mnt/dropcam/enable_gadget_serial` exists (currently absent).
- **Potential Impact:** Host-level IP filtering (`iptables`), rate limiting, and SYN flood cookies are unavailable in the kernel. Any root compromise can alter both `/mnt/dropcam` and the stock rootfs `/`.
- **Confidence Level:** Confirmed (verified on live camera).
- **Recommended Mitigation:** Because replacing the Ambarella `2.6.38.8` kernel is high-risk for camera hardware drivers (`iav.ko`, `ath6kl_sdio.ko`), enforce **network-level isolation** at the router/VLAN firewall (allow only DVR/NVR/admin IPs to camera ports `80`/`554`/`22`, block WAN egress/ingress completely), and add lightweight application-level IP allowlisting (`--allow-cidr` / `camera.conf`) or bind restrictions (`dropbear -p 192.168.75.2:22` when LAN SSH isn't needed) in `nest_rtsp`/`nest_onvif`/`dropbear`. Do **not** remount `/` read-only blindly without testing stock scripts (`S30dbus` writes `/etc/machine-id`, `bootstrap.sh` touches `/usr/bin/connect_verified`).

---

### FIND-009 — Missing Binary Exploit Mitigations (`No-PIE`, `No-RELRO`, Missing Stack Canaries, `FORTIFY_SOURCE=0`)
- **Severity:** Medium
- **Affected Component:** Build configuration (`dropbear/build.sh`, `nest_onvif/Makefile`, `nest_rtsp/Makefile`)
- **Exact Location:**
  - `dropbear/build.sh:66, 85` (`--disable-harden`, `-U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0`, no `-fPIE -pie`, no `-Wl,-z,relro,-z,now`).
  - `nest_onvif/Makefile:6-9, 20-26` (no `-fPIE -pie`, no `-Wl,-z,relro,-z,now`).
  - `nest_rtsp/Makefile:3, 17-25` (no `-fstack-protector-strong`, no `-Wl,-z,now`).
- **Supporting Evidence:**
  - Inspected ELF headers of the live camera binaries and `/proc/<pid>/maps`:
    - `nest_onvif`: **No-PIE** (`0x00010000` fixed address), **RELRO=False**, NX=`RW`, canary=`True` (toolchain default).
    - `dropbear`: **No-PIE** (`0x00010000` fixed address), **RELRO=False**, NX=`RW`, canary=`True`.
    - `nest_rtsp`: **PIE** (`0x400ad000` randomized), **RELRO=True** (partial only, no `BIND_NOW`), NX=`RW`, **canary=`False`**.
  - Kernel ASLR (`randomize_va_space = 2`) is active, so `No-PIE` leaves the main `.text` and GOT of `nest_onvif` and `dropbear` at fixed addresses (`0x00010000` / `0x0003f000`).
- **Potential Impact:** Makes memory-corruption exploitation (ROP / GOT overwrite) substantially easier if a bug is found in `nest_onvif` or `dropbear`.
- **Confidence Level:** Confirmed (ELF inspection + `/proc/<pid>/maps`).
- **Recommended Mitigation:** Add `-fPIE` (compile) and `-pie -Wl,-z,relro,-z,now` (link) plus `-fstack-protector-strong` to `nest_rtsp/Makefile`, `nest_onvif/Makefile`, and `dropbear/build.sh` (test in QEMU against `libc-2.13.so` to verify `ld-2.13.so` supports `PIE` + `BIND_NOW`—note `nest_rtsp` already runs cleanly as PIE + `LD_BIND_NOW=1` in `build-and-backup.sh`!). Note `_FORTIFY_SOURCE` requires careful testing against `glibc 2.13` symbol availability (`__snprintf_chk` etc. may or may not exist in `libc-2.13.so`—check before enabling!).

---

### FIND-010 — Supply-Chain Checksum Gap (`dropbear/build.sh`) and Weak Flasher Root Password Minimum (`4` chars)
- **Severity:** Medium
- **Affected Component:** `dropbear/build.sh`, `web/src/crypto/shadow.ts`
- **Exact Location:** `dropbear/build.sh:52–60`; `web/src/crypto/shadow.ts:141–144`.
- **Supporting Evidence:**
  - `dropbear/build.sh` downloads `https://matt.ucc.asn.au/dropbear/releases/dropbear-${DROPBEAR_VER}.tar.bz2` via `curl -fsSL` and extracts it **without verifying a pinned SHA-256 checksum or GPG signature** (unlike `.github/workflows/pages.yml` which pins SHA-256 hashes for release binaries and `gopro-usb-tools`).
  - `web/src/crypto/shadow.ts:142` allows root SSH passwords as short as `4` characters (`rootPassword.length < 4`), whereas `buildWpaSupplicantConf` requires 8–63 characters.
- **Potential Impact:** Upstream compromise or MITM during source build could inject backdoored SSH daemon code; weak 4-character root passwords are susceptible to online/offline guessing.
- **Confidence Level:** Confirmed.
- **Recommended Mitigation:** Pin expected `DROPBEAR_SHA256` in `dropbear/build.sh` and verify before extraction; raise minimum `rootPassword` (and `onvifPassword`) length in the WebUSB flasher UI/validator to >= 12 characters (with an advisory warning).

---

### FIND-011 — `nest_rtsp` Digest Parameter Substring Collision & `Session:` Length Bypass
- **Severity:** Medium
- **Affected Component:** `nest_rtsp` (`nest_rtsp/nest_rtsp.c`)
- **Exact Location:** `extract_digest_param()` lines `317–339`; `session_matches()` lines `919–924`.
- **Supporting Evidence:**
  - `extract_digest_param(hdr, "nonce", ...)` searches `strcasestr(hdr, "nonce=")`. If a client places `cnonce="..."` before `nonce="..."` in the `Authorization: Digest` header, `strcasestr` matches inside `cnonce=` (`c` + `nonce=`). Confirmed in `test_rtsp_audit.c` (`nval` became `"abcd"`). (Similar issue in `nest_onvif.c:354-376`).
  - `session_matches()` declares `char session[64];`. If `rtsp_header(req, "Session", session, sizeof(session))` returns `false` because the header is missing **or** `>= 64` bytes (`rtsp_header` line `907` returns `false` on truncation!), `session_matches()` returns `true` (`!rtsp_header(...) return true`). Confirmed in `test_rtsp_audit.c`: a 70-character invalid `Session:` header returned `true`.
- **Potential Impact:** Malformed/overlong `Session:` header bypasses session-ID validation on `SETUP`/`PLAY`/`TEARDOWN` (scoped to an already-authenticated TCP connection, so low exploitation impact, but violates RFC 2326 state enforcement). `cnonce=` ordering causes legitimate Digest rejections for non-standard clients.
- **Confidence Level:** Confirmed (source + ASan harness).
- **Recommended Mitigation:**
  1. In `extract_digest_param()`, require key match to occur at start-of-parameter (preceded by start of string, whitespace, or `,`).
  2. In `session_matches()`, distinguish missing `Session:` header from oversized `Session:` header (reject >=64 byte `Session:` headers with `454 Session Not Found`), and require `Session:` when `c->session[0]` is already established.

---

### FIND-012 — XML Injection & Comment-Parsing Quirks in `nest_onvif`
- **Severity:** Medium
- **Affected Component:** `nest_onvif` (`nest_onvif/nest_onvif.c`)
- **Exact Location:** `onvif_xml_get_tag()` lines `257–288`; `send_soap_unsupported()` lines `551–561`; `handle_wsd_packet()` lines `1767–1802`.
- **Supporting Evidence:**
  - `handle_wsd_packet()` (unauthenticated UDP `3702`) extracts `<MessageID>` into `msg_id[128]` and interpolates it raw into `<wsa:RelatesTo>%s</wsa:RelatesTo>` without stripping `<>&"'` (unlike `nest_events.c:610`, which sanitizes `id`).
  - `send_soap_unsupported()` interpolates `action` raw into `<s:Text xml:lang="en">Action %s not supported</s:Text>` (and `xml_get_soap_action` allows `<` inside `action`).
  - `onvif_xml_get_tag()` skips `<!...` tags at `*p == '!'`, but `strchr(p, '<')` immediately enters the interior of XML comments `<!-- ... -->` and matches tags inside comments. Confirmed in ASan harness: `<!-- <Username>decoy</Username> --><Username>admin</Username>` returned `"decoy"`.
- **Potential Impact:** Unauthenticated XML injection into WS-Discovery `ProbeMatches` responses and authenticated SOAP fault responses; minor UDP amplification on `3702` (~1 KB reply to ~100 B probe); potential XML parsing confusion if comments precede elements.
- **Confidence Level:** Confirmed (source + ASan harness).
- **Recommended Mitigation:** Skip XML comments (`<!-- ... -->`) and `<![CDATA[ ... ]]>` properly in `onvif_xml_get_tag()`; sanitize or XML-escape `msg_id` and `action` before formatting XML responses; rate-limit WS-Discovery responses and ignore unicast probes from non-local subnets.

---

### FIND-013 — PullPoint Exhaustion, Hidden `root` Alias, and `wpa_supplicant` `update_config=1`
- **Severity:** Medium
- **Affected Component:** `nest_events.c`, `nest_rtsp.c`, `nest_onvif.c`, `web/src/flasher/payload.ts`
- **Exact Location:** `nest_events.c:17, 21, 571–589`; `nest_rtsp.c:225`; `nest_onvif.c:350`; `payload.ts:46`.
- **Supporting Evidence:**
  - `nest_events.c` caps total PullPoint subscriptions at `MAX_PULL_POINTS = 8` with leases up to `MAX_LEASE_SEC = 3600` (1 hour). An authenticated client (or attacker replaying `FIND-002`) can create 8 subscriptions and starve legitimate NVR motion alerts for an hour.
  - Both `nest_rtsp` and `nest_onvif` silently accept username `root` with `admin`'s password when `g_auth_user` is `"admin"`, increasing guessing surface and deviating from strict user matching.
  - `wpa_supplicant.conf` sets `ctrl_interface=/var/run/wpa_supplicant` and `update_config=1` (world-writable/mutable config if `wpa_cli` were used, though `/tmp/wpa_supplicant` dir is `0750 root:root`).
- **Recommended Mitigation:** Limit PullPoint subscriptions per peer IP (e.g., max 2–3 per IP, or evict oldest inactive subscription from same IP), cap max idle lease, document/gate the `root` alias, and set `update_config=0` in `wpa_supplicant.conf.example` and `payload.ts`.

---

### FIND-014 — Cleartext LAN Protocols, Sensitive File Permissions on `/mnt/dropcam`, and `dropbear` Exposure
- **Severity:** Low (Defense-in-Depth)
- **Affected Component:** OS configuration, `dropbear`, `nest_rtsp`, `nest_onvif`
- **Exact Location:** Live `/mnt/dropcam` permissions; `dropbear` process (`0.0.0.0:22`, `:::22`); `nest_rtsp` / `nest_onvif` protocols.
- **Supporting Evidence:**
  - RTSP (`554`) and ONVIF/HTTP (`80`) run unencrypted (standard for Profile S compatibility with HiLook/OBS, but exposes media and Basic/PasswordText credentials on the Wi-Fi/LAN segment).
  - `/mnt/dropcam/` contains legacy stock credentials/keys with `0644` (world-readable) permissions: `dropbear_host_key` (`1574 B`, unused legacy RSA/DSS key), `keycert.pem` (`2823 B`), `weave_private_key` (`140 B`), `weave_keycert` (`332 B`), `weave_pairing_code` (`6 B`), `secret` (`32 B`), `softmac` (`17 B`). (`shadow`, `onvif.conf`, `wpa_supplicant.conf`, and `dropbear_ed25519_host_key` are properly `0600`).
  - `dropbear -R` listens on all interfaces (`0.0.0.0:22` and IPv6 `:::22`) with password auth enabled (`DROPBEAR_SVR_PASSWORD_AUTH 1`).
- **Recommended Mitigation:** `chmod 600` sensitive stock key/secret files (or remove unused `dropbear_host_key` after verifying); configure SSH key-only auth (`dropbear -s -g`) once SSH keys are installed in `/root/.ssh/authorized_keys` (note: `/root` is mounted from `ubi0:rootfs` or `tmpfs` via `/etc/ambrwfs`—verify persistence first!); consider `-p 192.168.1.15:22` or USB-only binding if LAN SSH isn't needed continuously.

---

### FIND-015 — Pre-Implementation Security Guardrails for ONVIF Push (`Subscribe` / `ConsumerReference`)
- **Severity:** Informational / High Risk if Unmitigated During Development
- **Affected Component:** `nest_onvif/nest_events.c` (in development by another agent; `Subscribe` requests from `192.168.1.12` already observed in `/tmp/onvif.log`).
- **Context:** No ONVIF Push code exists in `nest_onvif/` yet. Before deploying ONVIF Push (`WS-BaseNotification Subscribe` + outbound `Notify` HTTP POSTs), the implementation **must** enforce:
  1. **No DNS Resolution (`glibc 2.13` CVE-2015-7547 + DNS Rebinding):** `nest_onvif` links against `glibc 2.13`, which is vulnerable to **CVE-2015-7547** (`getaddrinfo` stack buffer overflow via crafted DNS response). Parse `ConsumerReference` strictly as a **numeric IPv4 literal** (`http://<ipv4>[:port]/path` via `inet_pton`)—**reject hostnames** completely! This simultaneously prevents CVE-2015-7547, DNS rebinding, and unexpected outbound DNS traffic.
  2. **SSRF & Destination Restrictions:** Reject loopback (`127.0.0.0/8`), link-local (`169.254.0.0/16`), multicast (`224.0.0.0/4`), `0.0.0.0/8`, and USB rescue subnet (`192.168.75.0/24`). Ideally require the callback IPv4 address to equal the **authenticated `Subscribe` peer IP** (or fall within the same `wlan0` subnet) and disallow non-HTTP schemes (`https://` isn't supported anyway) and HTTP redirects (`3xx` must NOT be followed).
  3. **Authentication & Subscription Ownership:** Require valid WS-Security / HTTP Digest auth (`FIND-001` & `FIND-002` fixed!) on `Subscribe`, `Renew`, and `Unsubscribe`. Bind subscription `Renew`/`Unsubscribe` to the creator's peer IP or subscription secret ID.
  4. **Non-Blocking Outbound Delivery & Queue/Retry Caps:** Because `nest_onvif` is single-threaded (`select()`), outbound `Notify` `connect()`/`send()` **must be non-blocking** with short timeouts (e.g., 1–2s), capped concurrent subscriptions (e.g., 4–8, max 2 per peer IP), bounded notification queue (drop oldest on overflow), and fast auto-unsubscribe after `N` consecutive delivery failures (e.g., 3 failures -> drop subscription).

---

## 7. Audit of Existing HiLook RTSP Compatibility Patches

We audited all changes between `workspace/baseline/nest_rtsp.c` and `nest_rtsp/nest_rtsp.c` (`workspace/hilook-mic/nest_rtsp`, SHA-256 `2e11500f...`, running on the camera):

| Mechanism | File / Lines | Security Assessment | Verdict |
|---|---|---|---|
| `public_rtsp_url()` | `nest_rtsp.c:356–367` | Strips `user:pass@` userinfo from `Content-Base` and SDP `a=control:` lines so credentials are never echoed back in SDP. | **Security Improvement (Keep)** |
| `digest_uri_matches()` | `nest_rtsp.c:341–348` | Allows relative Digest `uri` (`/stream1...`) to match absolute `rtsp://host[:port]/stream1...` ONLY if `path` starts with `/` immediately after non-empty `authority` and matches byte-for-byte. Rejects `rtsp:///stream1` and `rtsp://host?next=/stream1`. | **Sound (Keep)** |
| `setup_alias` (video `track1` & mic `track2`) | `nest_rtsp.c:412–416, 1060–1063, 1080` | Allows HiLook's quirk of signing `uri="/stream1"` during `SETUP .../track1` or `SETUP .../track2` **only if**: (1) on the **same TCP connection**, an authenticated `DESCRIBE` succeeded for exact `/stream1` (`described_stream1_url` set), (2) for `track2`, microphone was advertised in that `DESCRIBE` (`described_mic`), (3) `method == "SETUP"`, and (4) full MD5 Digest response (`SETUP:/stream1`, realm, nonce, password) succeeds. Cleared on `client_close()` and overwritten on new `DESCRIBE`. Speaker (`track3`) does NOT get this alias. | **Sound (Keep)** — Does not weaken auth beyond `FIND-003`'s global static nonce issue. |
| `url_end` whitespace check | `nest_rtsp.c:1037–1040` | Rejects URIs >= 512 bytes with `400 Bad Request` instead of silently truncating. | **Security Improvement (Keep)** |
| `line` overflow guard | `nest_rtsp.c:396` | Returns `false` (`401`) if `Authorization: Digest` line >= 1024 bytes instead of truncating. | **Security Improvement (Keep)** |

---

## 8. Offline Static Analysis, ASan/UBSan Verification & Unresolved Questions

### 8.1 Verification Performed
- **Compiler Warnings (`clang -Wall -Wextra -Wformat=2 -Wformat-security -Wshadow`):**
  - `nest_rtsp/nest_rtsp.c` & `nest_motion.c` & `nest_events.c`: Clean except `-Wformat-nonliteral` on `rtsp_log` (`nest_rtsp.c:534`, valid wrapper) and `snprintf(name, ..., operations[op], type)` (`nest_onvif.c:736`, static array of literal strings).
- **Isolated ASan + UBSan Harness (`test_onvif_audit.c` & `test_rtsp_audit.c`):**
  - Confirmed `FIND-001` (Digest `POST /onvif/device_service` accepted for `POST /update` with forged realm/nonce).
  - Confirmed `FIND-002` (`1999-01-01` WS-Security timestamp accepted and replayed twice).
  - Confirmed `FIND-011` (`cnonce=` before `nonce=` shadows `nonce` extraction; 70-char `Session:` header bypasses `session_matches`).
  - Confirmed `FIND-012` (`onvif_xml_get_tag` matches tags inside `<!-- ... -->` XML comments).
  - Fuzzed `receive_talk_rtp` and `receive_talk_rtcp` (5,000 malformed/boundary packets) and `parse_item_filter` / `duration_ms` under ASan + UBSan: **0 memory errors, 0 integer overflows, 0 out-of-bounds accesses**.
- **Repository Regression Tests (`workspace/test_digest.py`, `workspace/test_setup_connections.py`):**
  - Blocked in sandbox at `socket()`/`connect(127.0.0.1)` (`Operation not permitted` in sandboxed shell), after verifying initial `OPTIONS`/`DESCRIBE`/`SETUP`/`PLAY`/`TEARDOWN` steps. Must be run in an unsandboxed developer terminal during patch verification.

### 8.2 False Positives & Unresolved Questions
- **False Positive — `{connect}` process in `ps`:** Appears as `/bin/sh /usr/bin/connect` because `ie_auto.sh` bind-mounts `/tmp/dummy_sleep` over `/usr/bin/connect`. It sleeps indefinitely and performs no network activity.
- **False Positive — `syslogd` UDP port `59592`:** BusyBox `syslogd -R 127.0.0.1` opens an outbound UDP socket for remote syslog forwarding; it is not an unauthenticated incoming log daemon, though `-R 127.0.0.1` is redundant with `-L` and unnecessary.
- **False Positive — `nest_onvif` `system()` calls:** All 6 `system()` calls pass compile-time string literals; there is no HTTP parameter shell command injection.
- **Unresolved Questions:**
  1. `web/` TypeScript unit tests (`npm test`) could not run because `node_modules` (`vitest`) is not installed in `web/`.
  2. Whether the local LAN router/VLAN blocks WAN access for `192.168.1.15` and whether `ntpd` / local NTP on `192.168.1.1` or `192.168.1.17` is reachable for syncing the camera clock from `2004-01-10`.
  3. Exact implementation details of the other agent's ONVIF Push work (not yet committed/present in `nest_onvif/`).

---

## 9. Prioritized Remediation Roadmap & Network Isolation Strategy

### Immediate (Zero Camera Changes — Router / Network Layer)
1. **Isolate Camera on IoT / Camera VLAN (No WAN Access):**
   - Because the `2.6.38.8` kernel lacks `CONFIG_NETFILTER`, host-based `iptables` cannot run.
   - At the router/firewall: assign `192.168.1.15` a static DHCP lease; **block all WAN inbound and outbound traffic** (including external DNS `94.140.14.14`/`94.140.15.15`, or redirect UDP/53 to a local-only resolver/sinkhole); allow LAN ingress to ports `80` and `554` **only** from the HiLook DVR (`192.168.1.17`), NVR (`192.168.1.8` / `.12`), and admin subnet; restrict TCP `22` to the admin workstation only.
   - Optionally disable UDP `3702` WS-Discovery once all NVRs have adopted the camera by static IP.

### Phase 1 — Critical & High Firmware Fixes (See `SECURITY_HARDENING_PLAN.md`)
1. Fix `nest_onvif` HTTP Digest nonce/realm/URI validation (`FIND-001`) and safe `tar -tzf` whitelist pre-check + `X-Requested-With` CSRF guard + remove `localStorage` password persistence (`FIND-007`).
2. Add WS-Security nonce replay cache (`FIND-002`) and fail-closed empty-password handling in both `nest_onvif` and `nest_rtsp` (`FIND-004`).
3. Fix `nest_onvif` synchronous HTTP DoS & rotate `/tmp/onvif.log` (`FIND-005`), and add `nest_rtsp` idle unauthenticated client timeout (`FIND-006`).
4. Replace `nest_rtsp` static nonce with `/dev/urandom`-seeded rotating/per-connection nonces + `nc` tracking, and disable Basic auth by default (`FIND-003`), plus fix `extract_digest_param` & `session_matches` (`FIND-011`).

### Phase 2 — Medium & Hardening Improvements
- Fix XML comment parsing & WSD/SOAP escaping (`FIND-012`), PullPoint per-IP limits & `root` alias cleanup (`FIND-013`), PIE + Full RELRO + stack protector in Makefiles (`FIND-009`), `dropbear/build.sh` SHA-256 pinning & `shadow.ts` 12-char min password (`FIND-010`), `chmod 600` on `/mnt/dropcam` stock keys and SSH key-only auth (`FIND-014`).
- Enforce all ONVIF Push guardrails (`FIND-015`) before merging Push support.

---

## 10. Residual Risks on Legacy Hardware

Even after full remediation, the following platform constraints remain:
1. **Unencrypted LAN Media & ONVIF Control:** RTSP/RTP (`554`) and ONVIF SOAP (`80`) operate over cleartext TCP/UDP because HiLook DVR and standard ONVIF Profile S NVRs do not negotiate RTSPS/HTTPS without custom provisioning; relies on WPA2-PSK + VLAN isolation.
2. **Legacy Wi-Fi & Kernel Stack (`2.6.38.8` / `ath6kl` / `wpa_supplicant v2.0`):** No kernel netfilter, no `STRICT_DEVMEM`, and unpatched legacy Wi-Fi/kernel CVEs (mitigated by WPA2 strong passphrase + LAN segmentation + no untrusted local users).
3. **Physical Access / DFU & UART (`ttyS0`):** An attacker with physical access can disassemble the housing and boot arbitrary RAM images via Ambarella USB DFU (`4255:0001`) or attach to UART (`ttyS0`). Physical security of the camera mounting location remains essential.
4. **Root Privilege Model:** `nest_rtsp` requires `/dev/iav`, GPIO sysfs, and PWM sysfs, and `nest_onvif` binds port `80` and writes `/mnt/dropcam` during `/update`. Running `nest_onvif` as `root` can only be partially reduced (or kept isolated behind strict input validation and VLAN firewalling).
