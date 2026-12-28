#!/usr/bin/env bash
# Reversible uninstaller & rollback script for Native HomeKit on Nest Cam A0005.
#
# Guarantees:
# - Never touches ie_auto.sh (/dev/watchdog), camera.conf, audio.mode, onvif.conf,
#   wpa_supplicant.conf, dropbear, or nest_onvif.
# - Verifies backup SHA256SUMS before restoring original nest_rtsp and local_start.sh.
# - NEVER restores an old cryptographic drbg.seed during rollback (if --keep-pairing is
#   selected, keeps the existing rotated drbg.seed or requires fresh seed on reinstall).
set -euo pipefail

MODE=""
SIM_ROOT=""
SSH_TARGET=""
SSH_SOCK=""
CONFIRM_LIVE=0
KEEP_PAIRING=0

usage() {
    cat <<'EOF'
Usage: uninstall-homekit.sh (--root SIM_DROPCAM_DIR | --target root@IP --confirm-live) [options]
  --keep-pairing   Preserve /mnt/dropcam/homekit/state/state for future reinstall (removes enabled flag & binaries)
  --purge-pairing  Remove /mnt/dropcam/homekit completely (default)
  --ssh-sock PATH  Optional existing SSH ControlMaster socket (live mode only)
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --root) MODE="sim"; SIM_ROOT="$2"; shift 2 ;;
        --target) MODE="live"; SSH_TARGET="$2"; shift 2 ;;
        --ssh-sock) SSH_SOCK="$2"; shift 2 ;;
        --confirm-live) CONFIRM_LIVE=1; shift ;;
        --keep-pairing) KEEP_PAIRING=1; shift ;;
        --purge-pairing) KEEP_PAIRING=0; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

[ -n "$MODE" ] || { echo "Error: specify --root or --target" >&2; exit 1; }
if [ "$MODE" = "live" ] && [ "$CONFIRM_LIVE" -ne 1 ]; then
    echo "Refusing live camera uninstall without explicit --confirm-live flag." >&2
    exit 1
fi

verify_sha_manifest() {
    local dir="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        (cd "$dir" && sha256sum -c SHA256SUMS >/dev/null)
    else
        (cd "$dir" && shasum -a 256 -c SHA256SUMS >/dev/null)
    fi
}

uninstall_sim() {
    local bkp="$SIM_ROOT/.homekit-backup"
    [ -f "$bkp/SHA256SUMS" ] || { echo "Missing verified backup manifest in $bkp" >&2; exit 1; }
    verify_sha_manifest "$bkp"

    cp -p "$bkp/local_start.sh" "$SIM_ROOT/.restore-local_start.sh.$$"
    cp -p "$bkp/nest_rtsp" "$SIM_ROOT/.restore-nest_rtsp.$$"
    mv -f "$SIM_ROOT/.restore-local_start.sh.$$" "$SIM_ROOT/local_start.sh"
    mv -f "$SIM_ROOT/.restore-nest_rtsp.$$" "$SIM_ROOT/nest_rtsp"

    if [ "$KEEP_PAIRING" -eq 1 ]; then
        rm -f "$SIM_ROOT/homekit/enabled" "$SIM_ROOT/homekit/nest-hap-cam" \
              "$SIM_ROOT/homekit/nest-hap-supervisor.sh" "$SIM_ROOT/homekit/homekit.conf" \
              "$SIM_ROOT/homekit/rtsp-args.conf"
        # NEVER preserve stale pre-rollback seed; delete drbg.seed so reinstall generates a fresh CSPRNG seed!
        rm -f "$SIM_ROOT/homekit/state/drbg.seed" "$SIM_ROOT/homekit/state/drbg.seed.new"
    else
        rm -rf "$SIM_ROOT/homekit"
    fi
    rm -rf "$SIM_ROOT"/.hk-stage.*
    echo "[uninstall] restored original nest_rtsp & local_start.sh in $SIM_ROOT (keep_pairing=$KEEP_PAIRING)"
}

uninstall_live() {
    local ssh_opts=(-o BatchMode=yes)
    [ -n "$SSH_SOCK" ] && ssh_opts+=(-S "$SSH_SOCK")
    ssh "${ssh_opts[@]}" "$SSH_TARGET" "KEEP_PAIRING=$KEEP_PAIRING sh -s" <<'EOF'
set -eu
# 1. Disable & stop ONLY verified HomeKit supervisor and daemon
if [ -d /mnt/dropcam/homekit ]; then
    touch /mnt/dropcam/homekit/disabled
fi
if [ -f /tmp/nest-hap-supervisor.pid ]; then
    spid="$(cat /tmp/nest-hap-supervisor.pid 2>/dev/null || true)"
    [ -n "$spid" ] && kill -TERM "$spid" 2>/dev/null || true
    sleep 2
fi
if [ -f /tmp/nest-hap-cam.pid ]; then
    hpid="$(cat /tmp/nest-hap-cam.pid 2>/dev/null || true)"
    if [ -n "$hpid" ] && [ "$(readlink "/proc/$hpid/exe" 2>/dev/null || true)" = "/mnt/dropcam/homekit/nest-hap-cam" ]; then
        kill -TERM "$hpid" 2>/dev/null || true
        sleep 2
        kill -KILL "$hpid" 2>/dev/null || true
    fi
fi

# 2. Verify pre-install backup checksums before atomic restore
BKP="/mnt/dropcam/.homekit-backup"
[ -f "$BKP/SHA256SUMS" ] || { echo "ERROR: missing $BKP/SHA256SUMS" >&2; exit 1; }
(cd "$BKP" && sha256sum -c SHA256SUMS)
cp -p "$BKP/local_start.sh" "/mnt/dropcam/.restore-local_start.sh.$$"
cp -p "$BKP/nest_rtsp" "/mnt/dropcam/.restore-nest_rtsp.$$"
mv -f "/mnt/dropcam/.restore-local_start.sh.$$" /mnt/dropcam/local_start.sh
mv -f "/mnt/dropcam/.restore-nest_rtsp.$$" /mnt/dropcam/nest_rtsp

# 3. Clean HomeKit files (never reuse old DRBG seed on reinstall)
if [ "$KEEP_PAIRING" = "1" ]; then
    rm -f /mnt/dropcam/homekit/enabled /mnt/dropcam/homekit/disabled \
          /mnt/dropcam/homekit/nest-hap-cam /mnt/dropcam/homekit/nest-hap-supervisor.sh \
          /mnt/dropcam/homekit/homekit.conf /mnt/dropcam/homekit/rtsp-args.conf \
          /mnt/dropcam/homekit/state/drbg.seed /mnt/dropcam/homekit/state/drbg.seed.new
else
    rm -rf /mnt/dropcam/homekit
fi
rm -rf /mnt/dropcam/.hk-stage.* /tmp/nest-hap-rtsp.conf /tmp/nest-hap.crashloop \
       /tmp/homekit.log /tmp/homekit.log.old /tmp/nest-hap-supervisor.pid /tmp/nest-hap-cam.pid
sync
echo "[uninstall] camera restored cleanly; RTSP/ONVIF/SSH/watchdog untouched."
EOF
}

if [ "$MODE" = "sim" ]; then
    uninstall_sim
else
    uninstall_live
fi
