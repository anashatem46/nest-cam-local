#!/usr/bin/env bash
# Complete, reversible permanent installer & upgrader for Native HomeKit on Nest Cam A0005.
#
# Supports TWO modes:
#   1. Isolated simulated filesystem mode (--root /path/to/sim-dropcam):
#      100% offline local testing of fresh install, upgrade preserving pairing,
#      interrupted staging recovery, backup/restore, and Camera 1 vs Camera 2 isolation.
#   2. Future explicitly approved live camera mode (--target root@<IP> --confirm-live):
#      Refuses to touch any physical camera unless --confirm-live is explicitly passed.
#
# Safety properties:
# - Preserves /mnt/dropcam/camera.conf, ie_auto.sh, audio.mode, onvif.conf, wpa_supplicant.conf,
#   and all historical .before-* backups UNTOUCHED.
# - Injects an idempotent, reversible hook block into local_start.sh (preserving LED, GPIO42,
#   WM8974, and ONVIF logic verbatim).
# - Generates unique per-camera cryptographic identity & 64-byte CSPRNG seed (never shared
#   between Camera 1 and Camera 2; never reuses old DRBG seeds during upgrade/rollback).
# - Verifies flash free space budget AND post-copy SHA-256 readback before atomic swap.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

MODE=""
SIM_ROOT=""
SSH_TARGET=""
SSH_SOCK=""
CONFIRM_LIVE=0
UPGRADE=0
CAMERA_ID="cam1"
CAMERA_NAME="Nest Cam 1"
TALK_MODE="burst-half"
DVR_IP=""
OUT_QR_DIR=""
HAP_BIN="${HAP_BIN:-$REPO_ROOT/homekit/build/native/arm/nest-hap-cam}"
RTSP_BIN="${RTSP_BIN:-$REPO_ROOT/homekit/build/native/arm/nest_rtsp.hk-mode-known-good}"
HOST_INIT_BIN="${HOST_INIT_BIN:-$REPO_ROOT/homekit/build/native/intel/nest-hap-cam}"
SUP_SCRIPT="$SCRIPT_DIR/nest-hap-supervisor.sh"
MIN_FREE_KB=1800

usage() {
    cat <<'EOF'
Usage: install-homekit.sh (--root SIM_DROPCAM_DIR | --target root@IP --confirm-live) [options]
  --camera-id ID       Camera identifier (e.g. cam1, cam2; default cam1)
  --name LABEL         Apple Home accessory display name (default "Nest Cam 1")
  --talk-mode MODE     burst-half (default, locked Run 2) | burst-full
  --dvr-ip IPV4        Optional HiLook DVR IPv4 for TX queue protection
  --upgrade            Upgrade binaries/scripts while preserving existing HomeKit pairing state
  --qr-out DIR         Private output directory for setup code and URI (required for a new live identity)
  --ssh-sock PATH      Optional existing SSH ControlMaster socket (live mode only)
  --hap-bin PATH       Override ARMv6 nest-hap-cam binary
  --rtsp-bin PATH      Override ARMv6 nest_rtsp binary
  --host-init-bin PATH Override host-runnable nest-hap-cam binary for local --init
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --root) MODE="sim"; SIM_ROOT="$2"; shift 2 ;;
        --target) MODE="live"; SSH_TARGET="$2"; shift 2 ;;
        --ssh-sock) SSH_SOCK="$2"; shift 2 ;;
        --confirm-live) CONFIRM_LIVE=1; shift ;;
        --upgrade) UPGRADE=1; shift ;;
        --camera-id) CAMERA_ID="$2"; shift 2 ;;
        --name) CAMERA_NAME="$2"; shift 2 ;;
        --talk-mode) TALK_MODE="$2"; shift 2 ;;
        --dvr-ip) DVR_IP="$2"; shift 2 ;;
        --qr-out) OUT_QR_DIR="$2"; shift 2 ;;
        --hap-bin) HAP_BIN="$2"; shift 2 ;;
        --rtsp-bin) RTSP_BIN="$2"; shift 2 ;;
        --host-init-bin) HOST_INIT_BIN="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "Unknown option: $1" >&2; usage >&2; exit 1 ;;
    esac
done

[ -n "$MODE" ] || { echo "Error: specify --root or --target" >&2; exit 1; }
if [ "$MODE" = "live" ] && [ "$CONFIRM_LIVE" -ne 1 ]; then
    echo "Refusing live camera modification without explicit --confirm-live flag." >&2
    exit 1
fi
case "$TALK_MODE" in
    burst-half|burst-full) ;;
    *) echo "Invalid --talk-mode: $TALK_MODE (expected burst-half or burst-full)" >&2; exit 1 ;;
esac

for f in "$HAP_BIN" "$RTSP_BIN" "$SUP_SCRIPT" "$HOST_INIT_BIN"; do
    [ -f "$f" ] || { echo "Missing required artifact: $f" >&2; exit 1; }
done

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
umask 077

# Compute HomeKit X-HM:// Setup URI from 8-digit setup code + 4-char SetupID (HAP R2 category=17 IP Camera)
compute_xhm_uri() {
    python3 - "$1" "$2" <<'PY'
import sys
pin = int(sys.argv[1].replace("-", ""))
setup_id = sys.argv[2].strip().upper()
bits = (0 << 42) | (0 << 38) | (17 << 31) | (2 << 27) | pin
alphabet = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"
out = []
n = bits
for _ in range(9):
    out.append(alphabet[n % 36])
    n //= 36
print("X-HM://" + "".join(reversed(out)) + setup_id)
PY
}

# Build homekit.conf (non-secret runtime config) & rtsp-args.conf (Run 2 locked ABR profile)
cat > "$WORK/homekit.conf" <<EOF
# Native HomeKit permanent runtime configuration ($CAMERA_ID)
# Preserves /mnt/dropcam/camera.conf untouched.
HAP_NAME="$CAMERA_NAME"
HAP_IFACE="wlan0"
HAP_TALK_MODE="$TALK_MODE"
HAP_RTSP_1080P="1"
HAP_AUDIO_16K_ONLY="0"
HAP_MOTION_FILE="/tmp/nest_motion.state"
HAP_NV_STATUS_FILE="/tmp/night_vision.status"
HAP_MOTION_DEBOUNCE_MS="250"
HAP_MOTION_HOLD_MS="10000"
HAP_MOTION_COOLDOWN_MS="30000"
HAP_RESOURCE_GUARD="1"
HAP_DVR_IP="$DVR_IP"
EOF

cat > "$WORK/rtsp-args.conf" <<'EOF'
# Locked Run 2 HomeKit-aware ABR profile (active only while /mnt/dropcam/homekit/enabled exists)
HK_EXTRA_RTSP_ARGS="--homekit-abr --hk-preview-kbps 600 --hk-live-kbps 2000 --hk-talk-kbps 1200"
EOF

printf '1\n' > "$WORK/enabled"

# Patch local_start.sh cleanly and idempotently (preserves LED, GPIO42, WM8974, camera.conf, ONVIF)
patch_local_start() {
    local src="$1" dst="$2"
    python3 - "$src" "$dst" <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
text = open(src, "r", encoding="utf-8").read()

# Strip any previous HomeKit hook blocks for idempotency
import re
text = re.sub(r'\n?# >>> NEST-HOMEKIT-START >>>.*?# <<< NEST-HOMEKIT-END <<<\n?', '\n', text, flags=re.S)
text = re.sub(r'\n?  # >>> NEST-HOMEKIT-RTSP-START >>>.*?# <<< NEST-HOMEKIT-RTSP-END <<<\n?', '\n', text, flags=re.S)

sup_hook = """
# >>> NEST-HOMEKIT-START >>>
if [ -f /mnt/dropcam/homekit/enabled ] && [ ! -f /mnt/dropcam/homekit/disabled ] && [ -x /mnt/dropcam/homekit/nest-hap-supervisor.sh ]; then
  /mnt/dropcam/homekit/nest-hap-supervisor.sh >/dev/null 2>&1 &
fi
# <<< NEST-HOMEKIT-END <<<
"""

rtsp_hook = """  # >>> NEST-HOMEKIT-RTSP-START >>>
  HK_EXTRA_RTSP_ARGS=""
  if [ -f /mnt/dropcam/homekit/enabled ] && [ ! -f /mnt/dropcam/homekit/disabled ] && [ -f /mnt/dropcam/homekit/rtsp-args.conf ]; then
    . /mnt/dropcam/homekit/rtsp-args.conf
  fi
  EXTRA_RTSP_ARGS="$EXTRA_RTSP_ARGS $HK_EXTRA_RTSP_ARGS"
  # <<< NEST-HOMEKIT-RTSP-END <<<
"""

# Insert supervisor launch hook right before the RTSP supervision loop
anchor_loop = "while true; do"
idx = text.find(anchor_loop)
if idx < 0:
    sys.exit("Cannot locate RTSP supervision loop in local_start.sh")
text = text[:idx] + sup_hook + "\n" + text[idx:]

# Insert rtsp-args.conf sourcing right before invoking /mnt/dropcam/nest_rtsp
anchor_rtsp = "  /mnt/dropcam/nest_rtsp "
idx2 = text.find(anchor_rtsp)
if idx2 < 0:
    sys.exit("Cannot locate /mnt/dropcam/nest_rtsp invocation in local_start.sh")
text = text[:idx2] + rtsp_hook + text[idx2:]

open(dst, "w", encoding="utf-8").write(text)
PY
    chmod 755 "$dst"
}

# Generate fresh per-camera identity locally when NOT upgrading (or if no state exists yet)
generate_identity() {
    local state_out="$1"
    if [ "$MODE" = live ] && [ -z "$OUT_QR_DIR" ]; then
        echo "Specify --qr-out outside the checkout to save the new pairing information." >&2
        exit 1
    fi
    local seed_file="$WORK/host-seed.bin"
    python3 -c "import os; open('$seed_file', 'wb').write(os.urandom(64))"
    chmod 600 "$seed_file"
    local pin
    pin="$("$HOST_INIT_BIN" "$state_out" --init --seed-file "$seed_file")"
    local info
    info="$("$HOST_INIT_BIN" "$state_out" --show-setup-id)"
    local serial setup_id
    serial="$(echo "$info" | awk '{for(i=1;i<=NF;i++) if($i~/^serial=/) {sub(/^serial=/,"",$i); print $i}}')"
    setup_id="$(echo "$info" | awk '{for(i=1;i<=NF;i++) if($i~/^setup_id=/) {sub(/^setup_id=/,"",$i); print $i}}')"
    local uri
    uri="$(compute_xhm_uri "$pin" "$setup_id")"

    if [ -n "$OUT_QR_DIR" ]; then
        mkdir -p "$OUT_QR_DIR"
        chmod 700 "$OUT_QR_DIR"
        if [ -e "$OUT_QR_DIR/${CAMERA_ID}-pairing.txt" ] || [ -L "$OUT_QR_DIR/${CAMERA_ID}-pairing.txt" ]; then
            echo "Pairing file already exists. Use a fresh private output directory." >&2
            exit 1
        fi
        cat > "$OUT_QR_DIR/${CAMERA_ID}-pairing.txt" <<EOF
camera_id=$CAMERA_ID
name=$CAMERA_NAME
serial=$serial
setup_id=$setup_id
setup_code=$pin
setup_uri=$uri
EOF
        chmod 600 "$OUT_QR_DIR/${CAMERA_ID}-pairing.txt"
    fi
    echo "[install] generated a new private accessory identity"
}

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

install_sim() {
    [ -d "$SIM_ROOT" ] || { echo "Simulated dropcam root not found: $SIM_ROOT" >&2; exit 1; }
    [ -f "$SIM_ROOT/local_start.sh" ] || { echo "Missing $SIM_ROOT/local_start.sh" >&2; exit 1; }
    [ -f "$SIM_ROOT/nest_rtsp" ] || { echo "Missing $SIM_ROOT/nest_rtsp" >&2; exit 1; }

    # Clean any stale leftover staging directory from an interrupted prior install
    rm -rf "$SIM_ROOT"/.hk-stage.*

    # 1. Create verified pre-install backup (never overwrite existing initial backup)
    local bkp="$SIM_ROOT/.homekit-backup"
    if [ ! -d "$bkp" ]; then
        mkdir -p "$bkp"
        chmod 700 "$bkp"
        cp -p "$SIM_ROOT/nest_rtsp" "$bkp/nest_rtsp"
        cp -p "$SIM_ROOT/local_start.sh" "$bkp/local_start.sh"
        {
            printf '%s  nest_rtsp\n' "$(sha256_file "$bkp/nest_rtsp")"
            printf '%s  local_start.sh\n' "$(sha256_file "$bkp/local_start.sh")"
        } > "$bkp/SHA256SUMS"
        chmod 600 "$bkp/SHA256SUMS"
    fi

    # 2. Patch local_start.sh into staging
    local stage="$SIM_ROOT/.hk-stage.$$"
    mkdir -p "$stage/homekit"
    chmod 700 "$stage" "$stage/homekit"

    cp "$HAP_BIN" "$stage/homekit/nest-hap-cam"
    cp "$SUP_SCRIPT" "$stage/homekit/nest-hap-supervisor.sh"
    cp "$WORK/homekit.conf" "$stage/homekit/homekit.conf"
    cp "$WORK/rtsp-args.conf" "$stage/homekit/rtsp-args.conf"
    cp "$WORK/enabled" "$stage/homekit/enabled"
    cp "$RTSP_BIN" "$stage/nest_rtsp"
    patch_local_start "$SIM_ROOT/local_start.sh" "$stage/local_start.sh"
    chmod 755 "$stage/homekit/nest-hap-cam" "$stage/homekit/nest-hap-supervisor.sh" "$stage/nest_rtsp" "$stage/local_start.sh"
    chmod 600 "$stage/homekit/homekit.conf"
    chmod 644 "$stage/homekit/rtsp-args.conf" "$stage/homekit/enabled"

    # 3. Identity & seed lifecycle (preserve pairing on --upgrade; fresh CSPRNG seed on fresh install)
    local preserve_state=0
    if [ "$UPGRADE" -eq 1 ] && [ -f "$SIM_ROOT/homekit/state/state" ]; then
        preserve_state=1
        echo "[install] upgrade mode: preserving existing pairing state at $SIM_ROOT/homekit/state/state"
        # Ensure fresh seed if drbg.seed is absent, NEVER overwrite an existing newer rotated seed!
        if [ ! -f "$SIM_ROOT/homekit/state/drbg.seed" ]; then
            python3 -c "import os; open('$SIM_ROOT/homekit/state/drbg.seed', 'wb').write(os.urandom(64))"
            chmod 600 "$SIM_ROOT/homekit/state/drbg.seed"
        fi
    else
        generate_identity "$stage/homekit/state"
    fi

    # 4. Simulate interrupted install before atomic swap if requested by test harness
    if [ "${SIM_FAIL_MID_STAGE:-0}" = "1" ]; then
        echo "[install] SIM_FAIL_MID_STAGE=1: aborting before atomic commit" >&2
        exit 99
    fi

    # 5. Verify readback SHA-256 of staged binaries before atomic commit
    [ "$(sha256_file "$stage/homekit/nest-hap-cam")" = "$(sha256_file "$HAP_BIN")" ] || { echo "SHA mismatch nest-hap-cam" >&2; exit 1; }
    [ "$(sha256_file "$stage/nest_rtsp")" = "$(sha256_file "$RTSP_BIN")" ] || { echo "SHA mismatch nest_rtsp" >&2; exit 1; }

    # 6. Atomic commit (same filesystem rename)
    mkdir -p "$SIM_ROOT/homekit"
    chmod 700 "$SIM_ROOT/homekit"
    mv -f "$stage/homekit/nest-hap-cam" "$SIM_ROOT/homekit/nest-hap-cam"
    mv -f "$stage/homekit/nest-hap-supervisor.sh" "$SIM_ROOT/homekit/nest-hap-supervisor.sh"
    mv -f "$stage/homekit/homekit.conf" "$SIM_ROOT/homekit/homekit.conf"
    mv -f "$stage/homekit/rtsp-args.conf" "$SIM_ROOT/homekit/rtsp-args.conf"
    mv -f "$stage/homekit/enabled" "$SIM_ROOT/homekit/enabled"
    if [ "$preserve_state" -eq 0 ]; then
        if [ -d "$SIM_ROOT/homekit/state" ]; then
            rm -rf "$SIM_ROOT/homekit/state"
        fi
        mv "$stage/homekit/state" "$SIM_ROOT/homekit/state"
    fi
    mv -f "$stage/nest_rtsp" "$SIM_ROOT/nest_rtsp"
    mv -f "$stage/local_start.sh" "$SIM_ROOT/local_start.sh"
    rm -rf "$stage"
    echo "[install] atomic install complete in $SIM_ROOT (preserve_state=$preserve_state)"
}

install_live() {
    local ssh_opts=(-o BatchMode=yes)
    [ -n "$SSH_SOCK" ] && ssh_opts+=(-S "$SSH_SOCK")

    # 1. Read-only flash space check (require >= MIN_FREE_KB free on /mnt/dropcam)
    local avail_kb
    avail_kb="$(ssh "${ssh_opts[@]}" "$SSH_TARGET" "df -k /mnt/dropcam | awk 'NR==2{print \$4}'")"
    if [ "${avail_kb:-0}" -lt "$MIN_FREE_KB" ]; then
        echo "Insufficient flash space on /mnt/dropcam: ${avail_kb} KiB < ${MIN_FREE_KB} KiB" >&2
        exit 1
    fi

    # 2. Pull current local_start.sh and verify existing pairing state
    ssh "${ssh_opts[@]}" "$SSH_TARGET" "cat /mnt/dropcam/local_start.sh" > "$WORK/orig_local_start.sh"
    patch_local_start "$WORK/orig_local_start.sh" "$WORK/new_local_start.sh"

    local has_state
    has_state="$(ssh "${ssh_opts[@]}" "$SSH_TARGET" "[ -f /mnt/dropcam/homekit/state/state ] && echo 1 || echo 0")"

    local pkg="$WORK/pkg"
    mkdir -p "$pkg/homekit"
    cp "$HAP_BIN" "$pkg/homekit/nest-hap-cam"
    cp "$SUP_SCRIPT" "$pkg/homekit/nest-hap-supervisor.sh"
    cp "$WORK/homekit.conf" "$pkg/homekit/homekit.conf"
    cp "$WORK/rtsp-args.conf" "$pkg/homekit/rtsp-args.conf"
    cp "$WORK/enabled" "$pkg/homekit/enabled"
    cp "$RTSP_BIN" "$pkg/nest_rtsp"
    cp "$WORK/new_local_start.sh" "$pkg/local_start.sh"

    if [ "$UPGRADE" -eq 1 ] && [ "$has_state" = "1" ]; then
        echo "[install] live upgrade: preserving existing on-camera pairing state"
    else
        generate_identity "$pkg/homekit/state"
    fi

    # Build SHA256SUMS manifest for on-camera readback verification
    (
        cd "$pkg"
        for f in nest_rtsp local_start.sh homekit/nest-hap-cam homekit/nest-hap-supervisor.sh homekit/homekit.conf homekit/rtsp-args.conf homekit/enabled; do
            printf '%s  %s\n' "$(sha256_file "$f")" "$f"
        done
        if [ -f homekit/state/state ]; then
            printf '%s  homekit/state/state\n' "$(sha256_file homekit/state/state)"
            printf '%s  homekit/state/drbg.seed\n' "$(sha256_file homekit/state/drbg.seed)"
        fi
    ) > "$pkg/SHA256SUMS"

    tar -C "$pkg" -cf - . | ssh "${ssh_opts[@]}" "$SSH_TARGET" '
        set -eu
        rm -rf /mnt/dropcam/.hk-stage.*
        if [ ! -d /mnt/dropcam/.homekit-backup ]; then
            mkdir -p /mnt/dropcam/.homekit-backup
            chmod 700 /mnt/dropcam/.homekit-backup
            cp -p /mnt/dropcam/nest_rtsp /mnt/dropcam/.homekit-backup/nest_rtsp
            cp -p /mnt/dropcam/local_start.sh /mnt/dropcam/.homekit-backup/local_start.sh
            (cd /mnt/dropcam/.homekit-backup && sha256sum nest_rtsp local_start.sh > SHA256SUMS && chmod 600 SHA256SUMS)
        fi
        STAGE="/mnt/dropcam/.hk-stage.$$"
        mkdir -p "$STAGE"
        chmod 700 "$STAGE"
        tar -C "$STAGE" -xf -
        (cd "$STAGE" && sha256sum -c SHA256SUMS)
        chmod 755 "$STAGE/nest_rtsp" "$STAGE/local_start.sh" "$STAGE/homekit/nest-hap-cam" "$STAGE/homekit/nest-hap-supervisor.sh"
        chmod 600 "$STAGE/homekit/homekit.conf"
        chmod 644 "$STAGE/homekit/rtsp-args.conf" "$STAGE/homekit/enabled"
        mkdir -p /mnt/dropcam/homekit
        chmod 700 /mnt/dropcam/homekit
        mv -f "$STAGE/homekit/nest-hap-cam" /mnt/dropcam/homekit/nest-hap-cam
        mv -f "$STAGE/homekit/nest-hap-supervisor.sh" /mnt/dropcam/homekit/nest-hap-supervisor.sh
        mv -f "$STAGE/homekit/homekit.conf" /mnt/dropcam/homekit/homekit.conf
        mv -f "$STAGE/homekit/rtsp-args.conf" /mnt/dropcam/homekit/rtsp-args.conf
        mv -f "$STAGE/homekit/enabled" /mnt/dropcam/homekit/enabled
        if [ -d "$STAGE/homekit/state" ]; then
            chmod 700 "$STAGE/homekit/state"
            chmod 600 "$STAGE/homekit/state/state" "$STAGE/homekit/state/drbg.seed"
            rm -rf /mnt/dropcam/homekit/state
            mv "$STAGE/homekit/state" /mnt/dropcam/homekit/state
        fi
        mv -f "$STAGE/nest_rtsp" /mnt/dropcam/nest_rtsp
        mv -f "$STAGE/local_start.sh" /mnt/dropcam/local_start.sh
        rm -rf "$STAGE"
        sync
    '
    echo "[install] live installation staged and verified on $SSH_TARGET"
}

if [ "$MODE" = "sim" ]; then
    install_sim
else
    install_live
fi
