#!/bin/sh
# Strictly read-only diagnostics & health-check script for Nest Cam A0005 + Native HomeKit.
# Safe to run on-camera (BusyBox 1.19.3) or against a simulated root (--root DIR --proc DIR --tmp DIR).
# Never modifies flash, never restarts services, and never exposes passwords or secrets.
set -eu

DROPCAM="${DROPCAM:-/mnt/dropcam}"
PROC="${PROC:-/proc}"
TMP="${TMP:-/tmp}"

while [ $# -gt 0 ]; do
    case "$1" in
        --root) DROPCAM="$2"; shift 2 ;;
        --proc) PROC="$2"; shift 2 ;;
        --tmp) TMP="$2"; shift 2 ;;
        *) echo "Usage: health-check.sh [--root DIR] [--proc DIR] [--tmp DIR]" >&2; exit 1 ;;
    esac
done

HK_DIR="$DROPCAM/homekit"
STATUS=0

echo "=== NEST CAM LOCAL + HOMEKIT HEALTH CHECK ==="
[ -f "$PROC/sys/kernel/random/boot_id" ] && echo "boot_id=$(cat "$PROC/sys/kernel/random/boot_id" 2>/dev/null || echo unknown)"
[ -f "$PROC/uptime" ] && echo "uptime=$(cat "$PROC/uptime" 2>/dev/null || echo unknown)"
[ -f "$DROPCAM/hwver" ] && echo "hwver=$(cat "$DROPCAM/hwver" 2>/dev/null || echo unknown)"
[ -f "$DROPCAM/audio.mode" ] && echo "audio_mode=$(cat "$DROPCAM/audio.mode" 2>/dev/null || echo unknown)"

# 1. Watchdog check
wd_owner="$(ls -l "$PROC"/[0-9]*/fd/* 2>/dev/null | grep '/dev/watchdog' | head -n 5 || true)"
if [ -n "$wd_owner" ]; then
    echo "watchdog=OK"
else
    echo "watchdog=NOT_OBSERVED"
fi

# 2. Memory & Flash
mem_free="$(awk '/^MemFree:/{print $2; exit}' "$PROC/meminfo" 2>/dev/null || echo 0)"
echo "memfree_kb=$mem_free"
if [ "$mem_free" -gt 0 ] && [ "$mem_free" -lt 65536 ]; then
    echo "WARN: MemFree below 65536 KiB threshold!"
    STATUS=1
fi
df -k "$DROPCAM" "$TMP" 2>/dev/null || true

# 3. Motion & Night Vision RAM state
if [ -f "$TMP/nest_motion.state" ]; then
    echo "motion_state=$(cat "$TMP/nest_motion.state" 2>/dev/null || echo unreadable)"
else
    echo "motion_state=ABSENT"
fi
if [ -f "$TMP/night_vision.status" ]; then
    echo "night_vision=$(cat "$TMP/night_vision.status" 2>/dev/null || echo unreadable)"
fi

# 4. HomeKit installation & pairing health (read-only)
if [ -d "$HK_DIR" ]; then
    enabled="0"; [ -f "$HK_DIR/enabled" ] && [ ! -f "$HK_DIR/disabled" ] && enabled="1"
    echo "homekit_installed=1 homekit_enabled=$enabled"
    if [ -f "$TMP/nest-hap.crashloop" ]; then
        echo "WARN: homekit_crashloop=$(cat "$TMP/nest-hap.crashloop")"
        STATUS=1
    else
        echo "homekit_crashloop=0"
    fi
    if [ -x "$HK_DIR/nest-hap-cam" ] && [ -f "$HK_DIR/state/state" ]; then
        if "$HK_DIR/nest-hap-cam" "$HK_DIR/state" --show-setup-id >/dev/null 2>&1; then
            echo "homekit_identity=readable"
        else
            echo "homekit_identity=UNREADABLE_OR_FOREIGN_ARCH"
        fi
    fi
    if [ -f "$TMP/homekit.log" ]; then
        log_sz="$(wc -c < "$TMP/homekit.log" 2>/dev/null || echo 0)"
        echo "homekit_ram_log_bytes=$log_sz"
        if [ "$log_sz" -gt 65536 ]; then
            echo "WARN: RAM log exceeds 64 KiB bound"
            STATUS=1
        fi
    fi
else
    echo "homekit_installed=0"
fi

# 5. TCP listeners (RTSP 554 = 022A, ONVIF 80 = 0050, HAP 51930 = CADA)
if [ -f "$PROC/net/tcp" ]; then
    awk 'NR==1 || $2 ~ /:(022A|0050|CADA)$/' "$PROC/net/tcp" 2>/dev/null || true
fi

# 6. Wi-Fi quality
if [ -f "$PROC/net/wireless" ]; then
    cat "$PROC/net/wireless" 2>/dev/null || true
fi

exit "$STATUS"
