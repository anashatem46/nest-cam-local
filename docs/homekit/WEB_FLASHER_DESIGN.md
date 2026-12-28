# Native HomeKit Provisioning in the WebUSB Flasher — Architecture & Implementation Plan

> Design proposal for browser-side provisioning. The current flasher does not implement this flow.

## 1. Product Goal & User Experience

Make native Apple HomeKit camera setup accessible to ordinary non-technical users directly inside the existing 100% client-side WebUSB Flasher (`web/`), with **no additional mobile app, Apple Shortcut, Terminal, SSH, external server, or account registration**.

### Target 6-Step User Flow

1. **Connect camera via USB** in Ambarella DFU mode (`4255:0001`) — unchanged Step 1.
2. **Open the existing WebUSB Flasher** in Chrome/Edge — unchanged static client-side app.
3. **Enter Wi-Fi credentials** (and ONVIF/root credentials, or auto-generated defaults for non-technical users) — existing Step 2.
4. **Enable Apple HomeKit** via an optional checkbox (`Enable Apple HomeKit (Native)` — **unchecked by default** or cleanly toggleable so existing RTSP/ONVIF-only installs remain 100% unchanged). Optional fields when checked:
   - Camera display name (e.g., `Living Room Cam`, default `Nest Cam <4-hex>`).
   - Talk audio mode: **Half Duplex (Recommended)** default, optional Full Duplex toggle under Advanced.
   - Motion notifications: enabled by default (uses on-camera 6 Hz motion detector with 30 s anti-spam cooldown).
   - Re-flash pairing policy: **Preserve existing pairing if already installed** (default) vs **Reset HomeKit pairing & generate new QR code**.
5. **Install firmware** — existing Step 3 WebUSB fast-bulk upload + autonomous UBIFS installer on `/dev/mtd9`.
6. **Scan the automatically generated Apple HomeKit QR code** displayed immediately on the Step 4 installation success screen (alongside the 8-digit manual code `XXX-XX-XXX`, one-click **Download PNG/SVG**, **Print Pairing Card**, and the existing RTSP/ONVIF/NVR tabs).

---

## 2. Why Browser-Side Provisioning Is Required (Architectural Analysis)

In the existing WebUSB Flasher (`web/src/usb/ambarella.ts`, `web/src/flasher/payload.ts`):

- The browser uploads `bld`, `hal`, `zImage`, and a freshly merged gzipped SVR4 `newc` `initrd` over Ambarella USB DFU (`4255:0001`), then jumps into RAM Linux (`autoreflash.sh`).
- Once RAM Linux starts, the Ambarella DFU USB endpoint disconnects (`dfuDisconnected = true`), so the flasher protocol is **unidirectional (browser → camera)** during installation.
- Therefore, generating the HomeKit identity inside `autoreflash.sh` on the camera would leave the browser unable to display the QR code without requiring SSH or a second connection.

### Selected Architecture: 100% Client-Side Browser Provisioning

All cryptographic material is generated **locally inside the user's browser tab** using the W3C Web Crypto API (`crypto.getRandomValues` + `crypto.subtle`) and packed directly into the per-flash initramfs `/payload/homekit/` overlay:

```mermaid
flowchart LR
  subgraph Browser["Browser Tab (100% Local, Zero Server)"]
    RNG["crypto.getRandomValues()"] --> Pin["8-digit Setup Code + 4-char SetupID + 6B Serial"]
    RNG --> Seed["64-byte CSPRNG drbg.seed"]
    Pin --> SRP["Pure-TS SRP-6a 3072-bit Verifier (BigInt modPow, ~15 ms)"]
    SRP --> State["Exact ADK Binary state (19,632 B + SHA-256)"]
    Pin --> QR["HAP R2 X-HM:// URI + Inline SVG/PNG/Print Card"]
  end
  State --> Initrd["Merged initrd.cpio.gz (/payload/homekit/*)"]
  Seed --> Initrd
  Initrd -->|"WebUSB Fast Bulk (DFU 4255:0001)"| Cam["RAM Linux autoreflash.sh"]
  Cam -->|"Verify SHA-256 + Atomic mv on /dev/mtd9 UBIFS"| Flash["/mnt/dropcam/homekit/ (0700)"]
  Flash -->|"Reboot -> local_start.sh -> nest-hap-supervisor.sh"| Runtime["nest-hap-cam (--enroll if unpaired)"]
  Runtime -->|"mDNS _hap._tcp + Pair-Setup"| iPhone["Apple Home App scans Step 4 QR"]
```

### Proposed local processing requirements

- No credentials, setup codes, setup IDs, serials, SRP verifiers, or DRBG seeds are ever transmitted over HTTP/HTTPS or logged to telemetry.
- All generated pairing secrets exist **only** in volatile JS memory inside the active tab (never written to `localStorage`, `sessionStorage`, IndexedDB, or cookies) and are zeroized when the user clicks **"Flash Another Camera"** or closes the tab.
- The user is explicitly prompted on Step 4 to **Download PNG/SVG** or **Print Pairing Card** before leaving the page.

---

## 3. Binary & Cryptographic Compatibility with `nest-hap-cam`

The browser generator produces the **exact byte-for-byte state format** validated by `homekit/native/state.c`:

### 3.1 `state` File Layout (`19,632` bytes, mode `0600`)

| Offset | Size | Field | Notes |
| --- | ---: | --- | --- |
| `0` | `32` | `digest[32]` | `SHA-256(bytes[32..19631])` |
| `32` | `4` | `version` | `uint32_t` little-endian = `1` |
| `36` | `6` | `serial[6]` | 6 cryptographically random bytes (displayed as 12 uppercase hex chars) |
| `42` | `2` | `reserved[2]` | `0x00, 0x00` |
| `44` | `48 × 408` | `entries[48]` | Each `Entry`: `used(1)`, `domain(1)`, `key(1)`, `reserved(1)`, `length(u32 LE)`, `value[400]` |

Two provisioning entries are populated (matching `native_setup()` in `homekit/native/state.c`):

1. **`SetupInfo`** (`domain = 0x40`, `key = 0x10`, `length = 400`):
   - `salt[16]` — 16 random bytes from `crypto.getRandomValues()`.
   - `verifier[384]` — RFC 5054 3072-bit SRP-6a verifier (`g = 5`, `N = RFC5054_3072_N`, `x = SHA-512(salt || SHA-512("Pair-Setup:" || setupCode))`, `v = g^x mod N`, 384-byte big-endian).
   - Pure TypeScript `BigInt` modular exponentiation runs in ~10–20 ms in V8/SpiderMonkey/JavaScriptCore with zero external dependencies and zero WASM.
2. **`SetupID`** (`domain = 0x40`, `key = 0x11`, `length = 5`):
   - 4 random uppercase alphanumeric characters (`[0-9A-Z]`, rejection-sampled to avoid modulo bias) + NUL terminator.

### 3.2 Setup Code Generation (HAP R2 §4.2.1)

- Uniformly random `00000000`–`99999999` formatted as `XXX-XX-XXX`, rejecting all Apple HAP R2 disallowed codes (`00000000`, `11111111`, ..., `99999999`, `12345678`, `87654321`, `01234567`, `12345670`).

### 3.3 Entropy & DRBG Seed (`drbg.seed`, `64` bytes, mode `0600`)

- Generated in the browser from `crypto.getRandomValues(new Uint8Array(64))` (non-degenerate check identical to `state.c:is_degenerate_seed()`).
- Written to `/mnt/dropcam/homekit/state/drbg.seed` (`0600`).
- On the camera's very first boot, `nest-hap-cam` consumes `drbg.seed`, seeds mbedTLS CTR-DRBG mixed with `/dev/urandom` + opportunistic `/dev/random` + monotonic clock, and **atomically rotates `drbg.seed`** (`drbg.seed.new` -> `fsync` -> `rename` -> `fsync(dir)`) so the initial flash seed is never reused.

### 3.4 Apple HomeKit Setup Payload URI & QR Code (HAP R2 §4.2.2)

- Payload integer (45 bits):
  - `version = 0` (bits 42..44)
  - `reserved = 0` (bits 38..41)
  - `category = 17` (`IP Cameras`, bits 31..37)
  - `flags = 2` (`IP transport`, bits 27..30)
  - `setupCodeInt` (27 bits, numeric value without hyphens, bits 0..26)
- Base36-encoded (9 uppercase chars, zero-padded) + 4-char `SetupID`:
  - `X-HM://<9-CHAR-BASE36><4-CHAR-SETUPID>`
- Rendered client-side as a Version-2 ECC-M QR code (inline crisp SVG + canvas PNG export + `@media print` printable HomeKit card).

---

## 4. Investigation: Optional Reuse of Factory Nest QR Identifiers

We audited the factory files on `/mnt/dropcam` (verified read-only on Camera 1):
- `weave_pairing_code` (6 bytes, e.g., printed 6-character Entry Key)
- `softmac` (17 bytes, factory MAC address)
- `pcba_sn.txt` (16 bytes, factory PCB serial)

### Findings & Recommendation

1. **Direct scanning of the factory Nest QR code by Apple Home is impossible:** The physical Nest sticker encodes Nest/Dropcam Weave provisioning data, not the HAP R2 `X-HM://` binary payload (`category=17`, 8-digit numeric PIN, 4-char SetupID).
2. **Never derive HomeKit secrets from factory identifiers:** Deriving the HomeKit Setup Code, SetupID, SRP salt, or `drbg.seed` from a printed serial number, MAC address, or Weave entry key would allow anyone who sees the camera label or Wi-Fi MAC to compute the HomeKit pairing code. **All secrets MUST come exclusively from `crypto.getRandomValues()`.**
3. **Safe optional reuse (non-mandatory):**
   - Provide an **optional** collapsed input in Step 2 ("Camera label / optional serial hint") where a user may optionally type a room name (e.g., `Front Porch`) or the last 4 characters from the physical Nest sticker as the human-readable **Accessory Name** (e.g., `Nest Cam 8901`).
   - Do **not** require camera-scanning or entering the factory sticker. Default to a clean auto-generated friendly name (`Nest Cam <4-hex>`).

---

## 5. Persistent Pairing, Upgrades, Recovery & Factory Reset

### 5.1 On-Camera File Layout (`/mnt/dropcam/homekit/`)

| Path | Mode | Role | Upgrade Behavior |
| --- | --- | --- | --- |
| `/mnt/dropcam/homekit/nest-hap-cam` | `0755` | Static ARMv6 HomeKit binary | Replaced atomically |
| `/mnt/dropcam/homekit/nest-hap-supervisor.sh` | `0755` | Safe backoff & crash-loop supervisor | Replaced atomically |
| `/mnt/dropcam/homekit/homekit.conf` | `0600` | Non-secret flags + loopback RTSP/snapshot creds | Updated atomically |
| `/mnt/dropcam/homekit/enabled` | `0644` | Presence/content (`1`) enables autostart | Updated per checkbox |
| `/mnt/dropcam/homekit/state/` | `0700` | Private state directory | Preserved on upgrade |
| `/mnt/dropcam/homekit/state/state` | `0600` | ADK KV store (identity + pairings) | **Preserved unless Reset checked** |
| `/mnt/dropcam/homekit/state/drbg.seed` | `0600` | Rotated CTR-DRBG seed | **Never rolled back to older seed** |

### 5.2 Upgrade vs Reset Semantics in `autoreflash.sh`

- **Checkbox OFF (HomeKit disabled):**
  - `nest-hap-cam` is **not** added to the initrd (zero bandwidth/flash overhead).
  - Existing RTSP/ONVIF installation path is 100% bit-for-bit unchanged.
  - If an older HomeKit install existed on `/mnt/adc/homekit`, optional toggle "Remove HomeKit" disables `/mnt/adc/homekit/enabled` cleanly without disturbing RTSP/ONVIF.
- **Checkbox ON + Preserve Pairing (default):**
  - `autoreflash.sh` checks `[ -f "$MNT/homekit/state/state" ]`.
  - If absent (first-time HomeKit install): installs browser-generated `state` + `drbg.seed` atomically after flash readback SHA-256 verification.
  - If present (upgrade): **preserves existing `state`** and **never overwrites `drbg.seed` with an older seed**; updates only binaries and config.
  - *UX note:* Because WebUSB DFU is unidirectional, the UI explicitly asks in Step 2 whether this camera is a **New HomeKit setup** (generates new QR and writes fresh `state`) or an **Upgrade preserving existing pairing** (keeps on-camera `state`, skips displaying a misleading new QR). If a user picks "New setup" on a camera that already has a paired `state`, `autoreflash.sh` protects existing pairing unless the explicit **"Factory-reset HomeKit pairing"** checkbox is checked!
- **Factory Reset HomeKit Pairing:**
  - Checking **"Reset HomeKit pairing (new QR code)"** instructs `autoreflash.sh` to atomically replace `/mnt/adc/homekit/state/state` and `/mnt/adc/homekit/state/drbg.seed` with the freshly generated browser identity, invalidating all prior controller pairings.
  - User removes the old accessory from Apple Home and scans the new QR code displayed on Step 4.
- **Unpaired Enrollment Window & Post-Reboot Recovery:**
  - On boot, `nest-hap-supervisor.sh` checks `nest-hap-cam --show-setup-id` (`pairings=0` vs `pairings>=1`):
    - If `pairings=0`: launches with `--enroll` (opens the 5-minute Pair-Setup window; if the user hasn't scanned yet after 5 minutes, re-opens cleanly on power-cycle or supervised retry with bounded backoff, without burning flash!).
    - Once paired (`pairings>=1`): launches **without** `--enroll` (Pair-Setup permanently closed to LAN; existing controllers reconnect automatically after every power loss, reboot, or firmware upgrade!).

---

## 6. Flash & WebUSB Transfer Budget

| Component | Raw Size | Gzipped (WebUSB Initrd) | UBIFS on `/mnt/dropcam` (~LZO) |
| --- | ---: | ---: | ---: |
| Existing RTSP + ONVIF + Dropbear + scripts | ~`295 KiB` | ~`155 KiB` | ~`180 KiB` |
| `nest-hap-cam` (ARMv6 static musl + ADK + MbedTLS + libsrtp + Opus) | `721 KiB` | ~`385 KiB` | ~`430 KiB` |
| `nest-hap-supervisor.sh` + `homekit.conf` + `state` + `drbg.seed` | `28 KiB` | ~`5 KiB` | ~`24 KiB` |
| **Total HomeKit delta** | **`749 KiB`** | **~`390 KiB` (+1–2 s WebUSB)** | **~`454 KiB` (vs `4,180 KiB` free)** |

---

## 7. Upstream-Friendly Implementation Plan (Phased, Modular, Zero Breaking Changes)

All work stays isolated in modular TypeScript files under `web/src/homekit/` with full `vitest` unit coverage and **zero external runtime servers**:

1. **Phase W1 — Asset Staging (`scripts/prepare-web-assets.sh`, `web/src/flasher/assets.ts`):**
   - Make `nest-hap-cam` and `nest-hap-supervisor.sh` **optional** manifest entries in `manifest.json` (`optionalFiles` or nullable entries). If absent, the flasher still builds and runs cleanly with the HomeKit checkbox hidden/disabled ("HomeKit binary not bundled in this build").
2. **Phase W2 — Pure-TS HomeKit Provisioning Module (`web/src/homekit/`):**
   - `srp3072.ts`: RFC 5054 3072-bit SRP-6a verifier (`BigInt` modPow + WebCrypto SHA-512), verified against test vectors exported directly from Apple HomeKit ADK (`HAP_srp_verifier`).
   - `stateBlob.ts`: Exact binary serializer matching `homekit/native/state.c` (`19,632` B + SHA-256 checksum), cross-tested by feeding browser-generated `state` + `drbg.seed` directly into native `nest-hap-cam --show-setup-id` and `hap-controller` Pair-Setup!
   - `setupUri.ts`: HAP R2 `X-HM://` encoder + minimal zero-dependency Version-2 QR SVG/Canvas renderer (`qrSvg.ts`).
3. **Phase W3 — Payload & Installer Integration (`web/src/flasher/payload.ts`):**
   - Extend `CameraConfig` with optional `homekit?: HomeKitProvisionConfig`.
   - When `homekit.enabled` is false/omitted: `buildOverlayEntries()` and `buildAutoreflashScript()` emit **identical** output to today.
   - When enabled: append `payload/homekit/{nest-hap-cam,nest-hap-supervisor.sh,homekit.conf,state,drbg.seed}` and extend `SHA256SUMS` + atomic UBIFS install & upgrade-preservation logic.
   - Also keep `local_start.sh` aligned with `hwver=4` GPIO 42 + WM8974 mixer + `--homekit-abr` (`600/2000/1200 kbps`) + non-blocking HomeKit supervisor launch hook.
4. **Phase W4 — Wizard UI (`web/src/main.ts`, `web/src/styles.css`):**
   - Step 2: Add clean **"Apple HomeKit (Optional)"** card with checkbox, camera name, Half-Duplex default, and New vs Preserve/Reset pairing selector.
   - Step 4: Display the **Apple HomeKit Pairing Card** (inline SVG QR code, large `XXX-XX-XXX` code, **Download PNG**, **Download SVG**, **Print Card** button, and explicit local-only privacy notice), plus clear instructions for Apple Home → `+` → `Add Accessory`.
5. **Phase W5 — Cross-Verification Test Suite (`web/src/__tests__/homekit.test.ts`):**
   - Unit tests for forbidden PIN rejection, SRP-3072 ADK vector parity, `state` binary layout + SHA-256, `X-HM://` URI parity against `homekit/verify-qr.py`, QR scan decode verification, zero-network-call guarantee, dry-run & upgrade preservation in `autoreflash.sh`, and cross-test where a `state` blob generated by TypeScript is booted directly in ARM1176 QEMU `nest-hap-cam` and paired end-to-end with `hap-controller`!
