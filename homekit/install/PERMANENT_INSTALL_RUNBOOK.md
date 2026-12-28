# Permanent Native HomeKit Installation Runbook — Nest Cam A0005

Use an isolated test filesystem for development. Live operations require explicit authorization and a verified recovery path.

This installer is experimental. The reported streaming trials used RAM-only deployment. Validate the installation lifecycle in isolation before considering a persistent installation.

For a fresh installation, set `--qr-out` to a new private directory outside the checkout. The installer writes a pairing text file containing the setup code and URI. Keep this file private. Set `RTSP_BIN` to the path of your reviewed ARM RTSP build. The filenames and sizes below describe historical trial artifacts.

## 1. Experimental reference configuration (Run 2)

- **HomeKit binary:** `nest-hap-cam` (ARMv6 static musl, Run 2 `burst-1080p-v2` + Phase 2 native motion notifications + Phase 3 DVR coexistence resource guard)
- **RTSP binary:** `nest_rtsp.hk-mode-known-good` (`71,412 B`, SHA-256 `f08b50c7991296329267a021d2196d1115f2e359f07e0e3f24dd067a74aaf54d`)
- **Locked Flags:**
  - `nest-hap-cam`: `--burst-talk --half-duplex-talk --rtsp-1080p` (24 kHz Opus default; Full Duplex preserved as optional `HAP_TALK_MODE=burst-full` in `/mnt/dropcam/homekit/homekit.conf`)
  - Motion notifications: `--motion-file /tmp/nest_motion.state --nv-status-file /tmp/night_vision.status --motion-debounce-ms 250 --motion-hold-ms 10000 --motion-cooldown-ms 30000`
  - DVR resource guard: `--resource-guard` (+ optional `--dvr-ip <DVR_IPV4>`)
  - `nest_rtsp`: `--homekit-abr --hk-preview-kbps 600 --hk-live-kbps 2000 --hk-talk-kbps 1200` (sourced from `/mnt/dropcam/homekit/rtsp-args.conf` only while HomeKit is enabled; `/mnt/dropcam/camera.conf` is **never modified**)
- **Preserved Safety Limits:**
  - CPU `>= 85%` for 2 consecutive 5-second intervals
  - `MemFree >= 65536 KiB` (`64 MiB`)
  - `HAP RSS <= 16384 KiB` (`16 MiB`)
  - `RTSP RSS <= 12288 KiB` (`12 MiB`)
  - `DVR TXQ <= 150000 bytes` across 2 consecutive intervals
  - `/dev/watchdog` strictly owned by `/mnt/dropcam/ie_auto.sh` (untouched)

---

## 2. Exact Flash-Space Budget (`/mnt/dropcam`, `ubi1_0` UBIFS)

Reference measurements on one Indoor A0005

- **Total `/mnt/dropcam` capacity:** `4,816 KiB` (`4.70 MiB`)
- **Currently used (UBIFS compressed):** `636 KiB` (`13%`; uncompressed `du -sk` = `1,400 KiB`)
- **Currently available:** **`4,180 KiB` (`4.08 MiB`)**

| Component | Uncompressed Size | Estimated UBIFS On-Flash (LZO) | Lifecycle |
| --- | ---: | ---: | --- |
| Existing Camera 1 files (`nest_rtsp`, `nest_onvif`, `dropbear`, `bpcmap.bin`, `.before-*`, configs) | `1,400 KiB` | `636 KiB` | Preserved untouched |
| Pre-install backup `.homekit-backup/` (`nest_rtsp` `67 KiB` + `local_start.sh` `5 KiB` + `SHA256SUMS`) | `73 KiB` | `~44 KiB` | Permanent rollback copy |
| `homekit/nest-hap-cam` (ARMv6 static musl binary) | `705 KiB` (`721,180 B`) | `~430 KiB` | Permanent |
| `nest_rtsp` delta (`71,412 B` vs `67,312 B`) | `+4 KiB` | `+3 KiB` | Replaces active `nest_rtsp` |
| `homekit/nest-hap-supervisor.sh` + `homekit.conf` + `rtsp-args.conf` + `enabled` | `12 KiB` | `~12 KiB` (4 UBIFS data nodes) | Permanent |
| `homekit/state/state` (`19,632 B`) + `drbg.seed` (`64 B`) | `20 KiB` | `~12 KiB` | Persistent pairing + seed |
| Atomic state/seed commit transient peak (`state.new` + `drbg.seed.new`) | `20 KiB` | `~12 KiB` | Transient (milliseconds) |
| **Steady-state post-install flash usage** | **`2,234 KiB`** | **`~1,137 KiB` (`23.6%`)** | **~`3,679 KiB` free (`76%`)** |
| **Peak transient during install/upgrade staging (`.hk-stage.$$`)** | `+805 KiB` | `+495 KiB` | Deleted after atomic `mv` |
| **Worst-case peak flash usage (including UBIFS journal/GC reserve ~`384 KiB`)** | **`3,039 KiB`** | **`~2,016 KiB` (`41.9%`)** | **~`2,800 KiB` free headroom** |

- **Installer guard:** `install-homekit.sh` refuses to start if `/mnt/dropcam` reports `< 1,800 KiB` available (`MIN_FREE_KB=1800`), ensuring ample UBIFS wear-leveling and garbage-collection headroom even if future upgrades occur.
- **Zero continuous flash writes:** All runtime logs go to `/tmp/homekit.log` (RAM tmpfs, hard-rotated at `32 KiB` -> `/tmp/homekit.log.old`, max `64 KiB` total). Flash writes occur ONLY on initial install/upgrade, explicit pairing add/remove (`state`), and one 64-byte atomic `drbg.seed` rotation per `nest-hap-cam` boot.

---

## 3. Backup & Restore Procedure (No Seed Reuse)

### Automatic Verified Backup on First Install
1. `install-homekit.sh` creates `/mnt/dropcam/.homekit-backup/` (`0700`) containing exact copies of pre-HomeKit `nest_rtsp` and `local_start.sh` plus `SHA256SUMS` (`0600`).
2. Before live installation, also pull an off-camera encrypted/private backup (`0700` on operator workstation) of `/mnt/dropcam/{nest_rtsp,nest_onvif,local_start.sh,ie_auto.sh,camera.conf,audio.mode,onvif.conf,hwver}`.
3. Never overwrite any historical `.before-*` rollback files on Camera 1.

### Cryptographic Seed Non-Reuse Rule During Rollback
- **NEVER** restore an older `drbg.seed` from a backup archive over a newer rotated seed (doing so would replay CTR-DRBG entropy across boots).
- `uninstall-homekit.sh --keep-pairing` explicitly **deletes** `drbg.seed` and `drbg.seed.new` while preserving `state` (pairing records). Any subsequent reinstall or upgrade supplies a brand-new 64-byte CSPRNG seed via `os.urandom(64)`.

---

## 4. Upgrade procedure preserving pairing

The live examples require the operator’s private CAMERA_IP, DVR_IP and SSH_CONTROL_SOCKET variables. Use a separate test device and verify recovery access and available storage first.

To upgrade `nest-hap-cam`, `nest-hap-supervisor.sh`, or `nest_rtsp` **without re-scanning the QR code or losing Apple Home pairings**:

```bash
bash homekit/install/install-homekit.sh \
  --target "root@$CAMERA_IP" --confirm-live \
  --ssh-sock "$SSH_CONTROL_SOCKET" \
  --camera-id cam1 --name "Nest Cam 1" --dvr-ip "$DVR_IP" \
  --upgrade
```

1. Detects existing `/mnt/dropcam/homekit/state/state` and leaves it **completely untouched** (pairings and identity preserved).
2. Preserves the newer rotated `drbg.seed` (never overwrites with an older seed).
3. Stages new binaries/scripts into `/mnt/dropcam/.hk-stage.$$`, verifies `sha256sum -c SHA256SUMS` readback on flash, atomically swaps into place, and calls `sync`.
4. To activate cleanly: restart only HomeKit (`kill -TERM $(cat /tmp/nest-hap-cam.pid)`) or reboot cleanly during a maintenance window if `nest_rtsp` was updated.

---

## 5. Emergency Recovery Procedure

### Level 1 — Instant Disable Without Uninstall or Reboot
```sh
touch /mnt/dropcam/homekit/disabled
kill -TERM "$(cat /tmp/nest-hap-supervisor.pid 2>/dev/null)" 2>/dev/null || true
```
- Stops HomeKit cleanly within 2 seconds; `local_start.sh` skips HomeKit and `rtsp-args.conf` on future boots.
- `nest_rtsp`, `nest_onvif`, HiLook DVR recording, Dropbear SSH, and `ie_auto.sh` (`/dev/watchdog`) remain 100% running.

### Level 2 — Automatic Crash-Loop Circuit Breaker
- If `nest-hap-cam` crashes or trips safety guards `>= 5` times inside `300 s`, `nest-hap-supervisor.sh` writes `/tmp/nest-hap.crashloop` and halts HomeKit permanently until operator intervention. RTSP, ONVIF, DVR, SSH, and watchdog are never disturbed.

### Level 3 — Full Reversible Uninstall / Rollback
```bash
bash homekit/install/uninstall-homekit.sh \
  --target "root@$CAMERA_IP" --confirm-live \
  --ssh-sock "$SSH_CONTROL_SOCKET" \
  --purge-pairing   # or --keep-pairing
```
- Verifies `/mnt/dropcam/.homekit-backup/SHA256SUMS` before atomically restoring original `nest_rtsp` and `local_start.sh`.

### Level 4 — USB Ethernet Offline Rescue (If Wi-Fi Ever Fails)
- Check the USB recovery address configured by the installed startup script before using a local recovery connection.

---

## 6. Reusable Installation Procedure for Camera 2

Camera 2 MUST have a completely independent identity, QR code, cryptographic seed, and hardware pre-check:

1. Verify Camera 2 physical serial, MAC, `hwver`, free flash (`df -k /mnt/dropcam`), and baseline RTSP/ONVIF health via `health-check.sh`.
2. Run `install-homekit.sh` with a **distinct** `--camera-id cam2`, `--name "Nest Cam 2"`, and private `--qr-out ~/.nest-homekit-qr-cam2`:
   ```bash
   bash homekit/install/install-homekit.sh \
     --target "root@$SECOND_CAMERA_IP" --confirm-live \
     --camera-id cam2 --name "Nest Cam 2" \
     --qr-out ~/.nest-homekit-qr-cam2
   ```
3. Never copy `/mnt/dropcam/homekit/state/` or `drbg.seed` between Camera 1 and Camera 2. Compare the two private pairing files locally. The health check reports readability only.
