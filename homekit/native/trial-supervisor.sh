#!/bin/sh
# Detached, SSH-disconnect-proof 5-minute temporary trial supervisor for ARMv6 nest-hap-cam.
# Staged and run ONLY in /tmp/nest-hap-trial (RAM tmpfs, zero flash writes) after explicit
# owner approval. Never modifies /mnt/dropcam, startup scripts, nest_rtsp, nest_onvif, or
# /dev/watchdog, and never restarts the encoder or reboots.
#
# Launch detached from SSH (after --init has succeeded):
#   setsid /tmp/nest-hap-trial/trial-supervisor.sh <CAM_WIFI_IPV4> <RTSP_PID> <ONVIF_PID> <DVR_HEX_IP> \
#       </dev/null >/tmp/nest-hap-trial/supervisor.log 2>&1 &
set -eu

TRIAL_DIR="${TRIAL_DIR:-/tmp/nest-hap-trial}"
PROC_ROOT="${TRIAL_PROC:-/proc}"
BIN="$TRIAL_DIR/nest-hap-cam"
STATE="$TRIAL_DIR/state"
CONF="$TRIAL_DIR/local.conf"
CAM_IP="${1:?usage: trial-supervisor.sh CAM_WIFI_IPV4 BASE_RTSP_PID BASE_ONVIF_PID [DVR_HEX_IP]}"
BASE_RTSP_PID="${2:?missing BASE_RTSP_PID}"
BASE_ONVIF_PID="${3:?missing BASE_ONVIF_PID}"
# Optional little-endian /proc/net/tcp hex IP of DVR (e.g. 0501A8C0 for 192.168.1.x)
DVR_HEX_IP="${4:-}"
# Compute little-endian hex IP of CAM_IP for exact local endpoint matching (e.g. 0F01A8C0:022A)
LOCAL_HEX_IP="$(echo "$CAM_IP" | awk -F. 'NF==4 { printf "%02X%02X%02X%02X", $4, $3, $2, $1 }')"

MAX_SECONDS="${TRIAL_MAX_SECONDS:-300}"
SAMPLE_INTERVAL="${TRIAL_SAMPLE_INTERVAL:-5}"
MAX_CPU_PCT="${TRIAL_MAX_CPU_PCT:-85}"
MAX_CPU_STREAK=2
MAX_HAP_RSS_KB="${TRIAL_MAX_HAP_RSS_KB:-16384}"
MIN_MEMFREE_KB="${TRIAL_MIN_MEMFREE_KB:-65536}"
MAX_DVR_TXQ_BYTES="${TRIAL_MAX_DVR_TXQ_BYTES:-150000}"
MAX_DVR_TXQ_STREAK=2

HAP_PID=""
STOP_REASON="completed"

now_mono() {
    awk '{print int($1)}' "$PROC_ROOT/uptime"
}

read_cpu_pair() {
    awk 'NR==1 {
        tot = $2+$3+$4+$5+$6+$7+$8
        idle = $5 + $6
        print tot, idle
    }' "$PROC_ROOT/stat"
}

is_hap_alive() {
    [ -d "/proc/$1" ] || return 1
    case "$(awk '/^State:/{print $2}' "/proc/$1/status" 2>/dev/null || true)" in
        Z|X|"") return 1 ;;
    esac
    return 0
}

stop_verified_hap() {
    [ -n "$HAP_PID" ] || return 0
    if is_hap_alive "$HAP_PID"; then
        exe="$(readlink "$PROC_ROOT/$HAP_PID/exe" 2>/dev/null || true)"
        if [ "$exe" = "$BIN" ]; then
            kill -TERM "$HAP_PID" 2>/dev/null || true
            w=0
            while [ "$w" -lt 10 ] && is_hap_alive "$HAP_PID"; do
                sleep 1
                w=$((w + 1))
            done
            if is_hap_alive "$HAP_PID"; then
                exe="$(readlink "$PROC_ROOT/$HAP_PID/exe" 2>/dev/null || true)"
                [ "$exe" = "$BIN" ] && kill -KILL "$HAP_PID" 2>/dev/null || true
            fi
        fi
    fi
    wait "$HAP_PID" 2>/dev/null || true
    HAP_PID=""
}

cleanup() {
    echo "[supervisor] cleanup reason=$STOP_REASON mono=$(now_mono)"
    stop_verified_hap
    # Leave zero temporary trial artifacts in /tmp even if SSH disconnected mid-trial.
    cd /
    rm -rf "$TRIAL_DIR"
}

trap cleanup EXIT
trap 'STOP_REASON="signal-int"; exit 0' INT
trap 'STOP_REASON="signal-term"; exit 0' TERM
trap '' HUP

# Pre-flight verification of existing services before starting trial process
[ -x "$BIN" ] && [ -d "$STATE" ] && [ -f "$CONF" ] || { STOP_REASON="missing-trial-files"; exit 1; }
[ -d "$PROC_ROOT/$BASE_RTSP_PID" ] || { STOP_REASON="rtsp-pid-missing"; exit 1; }
[ -d "$PROC_ROOT/$BASE_ONVIF_PID" ] || { STOP_REASON="onvif-pid-missing"; exit 1; }

START_MONO="$(now_mono)"
echo "[supervisor] starting nest-hap-cam ip=$CAM_IP max=${MAX_SECONDS}s mono=$START_MONO"

"$BIN" "$STATE" "$CAM_IP" --enroll --rtsp "$CONF" &
HAP_PID="$!"
echo "[supervisor] launched HAP_PID=$HAP_PID"

prev_pair="$(read_cpu_pair)"
prev_tot="$(echo "$prev_pair" | awk '{print $1}')"
prev_idle="$(echo "$prev_pair" | awk '{print $2}')"
high_cpu_streak=0
high_txq_streak=0

while true; do
    sleep "$SAMPLE_INTERVAL"
    cur_mono="$(now_mono)"
    elapsed=$((cur_mono - START_MONO))

    # 1. Check if nest-hap-cam exited on its own (e.g. pairing removal -> exit 0)
    if ! is_hap_alive "$HAP_PID"; then
        STOP_REASON="hap-exited"
        break
    fi

    # 2. Hard monotonic timeout (default 300s)
    if [ "$elapsed" -ge "$MAX_SECONDS" ]; then
        STOP_REASON="timeout-${MAX_SECONDS}s"
        break
    fi

    # 3. Existing service protection (must never interrupt nest_rtsp or nest_onvif)
    if [ ! -d "$PROC_ROOT/$BASE_RTSP_PID" ]; then
        STOP_REASON="abort-rtsp-pid-gone"
        break
    fi
    if [ ! -d "$PROC_ROOT/$BASE_ONVIF_PID" ]; then
        STOP_REASON="abort-onvif-pid-gone"
        break
    fi

    # 4. DVR RTSP connection & Wi-Fi (-83 dBm) tx_queue protection
    if [ -n "$DVR_HEX_IP" ]; then
        dvr_info="$(awk -v lip="$LOCAL_HEX_IP" -v dip="$DVR_HEX_IP" '
            function hex2dec(h,    i, c, v, n) {
                n = 0; h = toupper(h)
                for (i = 1; i <= length(h); i++) {
                    c = substr(h, i, 1)
                    v = index("0123456789ABCDEF", c) - 1
                    if (v < 0) return 0
                    n = n * 16 + v
                }
                return n
            }
            NR>1 && $2 == (lip ":022A") && $3 ~ ("^" dip ":") && $4 == "01" {
                c++
                split($5, q, ":")
                tx = hex2dec(q[1])
                if (tx > maxq) maxq = tx
            }
            END { printf "%d %d\n", c+0, maxq+0 }
        ' "$PROC_ROOT/net/tcp" 2>/dev/null || echo "0 0")"
        dvr_conns="$(echo "$dvr_info" | awk '{print $1}')"
        dvr_txq="$(echo "$dvr_info" | awk '{print $2}')"
        if [ "$dvr_conns" -lt 1 ]; then
            STOP_REASON="abort-dvr-rtsp-disconnected"
            break
        fi
        if [ "$dvr_txq" -gt "$MAX_DVR_TXQ_BYTES" ]; then
            high_txq_streak=$((high_txq_streak + 1))
            if [ "$high_txq_streak" -ge "$MAX_DVR_TXQ_STREAK" ]; then
                STOP_REASON="abort-dvr-wifi-txq-${dvr_txq}"
                break
            fi
        else
            high_txq_streak=0
        fi
    else
        dvr_conns="na"
        dvr_txq="0"
    fi

    # 5. CPU utilization threshold (>= 85% for 2 consecutive 5s intervals)
    cur_pair="$(read_cpu_pair)"
    cur_tot="$(echo "$cur_pair" | awk '{print $1}')"
    cur_idle="$(echo "$cur_pair" | awk '{print $2}')"
    dtot=$((cur_tot - prev_tot))
    didle=$((cur_idle - prev_idle))
    prev_tot="$cur_tot"
    prev_idle="$cur_idle"
    cpu_pct=0
    if [ "$dtot" -gt 0 ]; then
        cpu_pct=$(( ( (dtot - didle) * 100 ) / dtot ))
    fi
    if [ "$cpu_pct" -ge "$MAX_CPU_PCT" ]; then
        high_cpu_streak=$((high_cpu_streak + 1))
        if [ "$high_cpu_streak" -ge "$MAX_CPU_STREAK" ]; then
            STOP_REASON="abort-cpu-${cpu_pct}pct"
            break
        fi
    else
        high_cpu_streak=0
    fi

    # 6. Memory thresholds (HAP VmRSS > 16 MiB or system MemFree < 64 MiB)
    hap_rss="$(awk '/^VmRSS:/{print $2}' "$PROC_ROOT/$HAP_PID/status" 2>/dev/null || echo 0)"
    mem_free="$(awk '/^MemFree:/{print $2}' "$PROC_ROOT/meminfo" 2>/dev/null || echo 0)"
    if [ "$hap_rss" -gt "$MAX_HAP_RSS_KB" ]; then
        STOP_REASON="abort-hap-rss-${hap_rss}kB"
        break
    fi
    if [ "$mem_free" -lt "$MIN_MEMFREE_KB" ]; then
        STOP_REASON="abort-memfree-${mem_free}kB"
        break
    fi

    echo "[supervisor] t=${elapsed}s cpu=${cpu_pct}% hap_rss=${hap_rss}kB memfree=${mem_free}kB dvr_c=${dvr_conns} dvr_txq=${dvr_txq}B"
done
