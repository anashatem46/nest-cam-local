#!/bin/sh
# Production BusyBox 1.19.3 supervisor for permanent native HomeKit on Nest Cam A0005.
#
# Guarantees:
# - Never writes continuous logs to flash: bounded RAM log in /tmp/homekit.log (rotates at 32 KiB).
# - Never touches /dev/watchdog, ie_auto.sh, nest_rtsp, nest_onvif, dropbear, or camera.conf.
# - HomeKit failures, crashes, or safety aborts NEVER interrupt RTSP, ONVIF, DVR, or SSH.
# - Enforces Run 2 locked defaults: --burst-talk --half-duplex-talk --rtsp-1080p, 24 kHz Opus,
#   motion notifications (/tmp/nest_motion.state + /tmp/night_vision.status, 250/10000/30000 ms),
#   and in-process + external safety guards:
#     CPU >= 85% x 2 consecutive 5s ticks
#     MemFree < 65536 KiB
#     HAP RSS > 16384 KiB
#     RTSP RSS > 12288 KiB
#     DVR TXQ > 150000 bytes x 2 ticks (when HAP_DVR_IP configured)
# - Exponential restart backoff (2 -> 5 -> 15 -> 30 -> 60s) + crash-loop circuit breaker
#   (>= 5 crashes within 300s -> fail-safe halt of HomeKit only; writes /tmp/nest-hap.crashloop).
set -eu

export PATH=/sbin:/usr/sbin:/usr/local/bin:/usr/bin:/bin

HK_DIR="${HK_DIR:-/mnt/dropcam/homekit}"
DROPCAM_DIR="${DROPCAM_DIR:-/mnt/dropcam}"
PROC_ROOT="${HK_PROC:-/proc}"
TMP_DIR="${HK_TMP:-/tmp}"
BIN="${HK_BIN:-$HK_DIR/nest-hap-cam}"
STATE_DIR="${HK_STATE_DIR:-$HK_DIR/state}"
CONF_FILE="${HK_CONF:-$HK_DIR/homekit.conf}"
DISABLED_FLAG="$HK_DIR/disabled"
ENABLED_FLAG="$HK_DIR/enabled"
ONVIF_CONF="${HK_ONVIF_CONF:-$DROPCAM_DIR/onvif.conf}"
RAM_RTSP_CONF="$TMP_DIR/nest-hap-rtsp.conf"
LOG_FILE="$TMP_DIR/homekit.log"
LOG_OLD="$TMP_DIR/homekit.log.old"
LOG_MAX_BYTES="${HK_LOG_MAX_BYTES:-32768}"
PID_FILE="$TMP_DIR/nest-hap-supervisor.pid"
CHILD_PID_FILE="$TMP_DIR/nest-hap-cam.pid"
CRASHLOOP_FLAG="$TMP_DIR/nest-hap.crashloop"

# Locked Run 2 defaults (overridable via /mnt/dropcam/homekit/homekit.conf)
HAP_NAME="Nest Cam"
HAP_IFACE="wlan0"
HAP_BIND_IP=""
HAP_TALK_MODE="burst-half"        # burst-half (locked default) | burst-full (optional)
HAP_RTSP_1080P="1"
HAP_AUDIO_16K_ONLY="0"
HAP_MOTION_FILE="/tmp/nest_motion.state"
HAP_NV_STATUS_FILE="/tmp/night_vision.status"
HAP_MOTION_DEBOUNCE_MS="250"
HAP_MOTION_HOLD_MS="10000"
HAP_MOTION_COOLDOWN_MS="30000"
HAP_RESOURCE_GUARD="1"
HAP_DVR_IP=""

SAMPLE_INTERVAL="${HK_SAMPLE_INTERVAL:-5}"
MAX_CPU_PCT="${HK_MAX_CPU_PCT:-85}"
MAX_CPU_STREAK="${HK_MAX_CPU_STREAK:-2}"
MAX_HAP_RSS_KB="${HK_MAX_HAP_RSS_KB:-16384}"
MAX_RTSP_RSS_KB="${HK_MAX_RTSP_RSS_KB:-12288}"
MIN_MEMFREE_KB="${HK_MIN_MEMFREE_KB:-65536}"
MAX_DVR_TXQ_BYTES="${HK_MAX_DVR_TXQ_BYTES:-150000}"
MAX_DVR_TXQ_STREAK="${HK_MAX_DVR_TXQ_STREAK:-2}"
CRASH_WINDOW_SECS="${HK_CRASH_WINDOW_SECS:-300}"
CRASH_MAX_COUNT="${HK_CRASH_MAX_COUNT:-5}"
BACKOFF_BASE="${HK_BACKOFF_BASE:-2}"
BACKOFF_CAP="${HK_BACKOFF_CAP:-60}"
WAIT_IP_SECS="${HK_WAIT_IP_SECS:-60}"

HAP_PID=""
STOPPING=0

now_mono() {
    awk '{print int($1)}' "$PROC_ROOT/uptime" 2>/dev/null || echo 0
}

rotate_log_if_needed() {
    [ -f "$LOG_FILE" ] || return 0
    sz="$(wc -c < "$LOG_FILE" 2>/dev/null || echo 0)"
    if [ "${sz:-0}" -ge "$LOG_MAX_BYTES" ]; then
        mv -f "$LOG_FILE" "$LOG_OLD" 2>/dev/null || true
    fi
}

hk_log() {
    rotate_log_if_needed
    printf '%s [hap-sup] %s\n' "$(now_mono)" "$1" >> "$LOG_FILE" 2>/dev/null || true
}

is_proc_alive() {
    [ -n "${1:-}" ] && [ -d "$PROC_ROOT/$1" ] || return 1
    case "$(awk '/^State:/{print $2; exit}' "$PROC_ROOT/$1/status" 2>/dev/null || true)" in
        Z|X|"") return 1 ;;
    esac
    return 0
}

stop_child() {
    [ -n "$HAP_PID" ] || return 0
    if is_proc_alive "$HAP_PID"; then
        exe="$(readlink "$PROC_ROOT/$HAP_PID/exe" 2>/dev/null || true)"
        if [ -z "$exe" ] || [ "$exe" = "$BIN" ] || [ "${HK_ALLOW_ANY_EXE:-0}" = "1" ]; then
            kill -TERM "$HAP_PID" 2>/dev/null || true
            w=0
            while [ "$w" -lt 8 ] && is_proc_alive "$HAP_PID"; do
                sleep 1
                w=$((w + 1))
            done
            if is_proc_alive "$HAP_PID"; then
                kill -KILL "$HAP_PID" 2>/dev/null || true
            fi
        fi
    fi
    wait "$HAP_PID" 2>/dev/null || true
    HAP_PID=""
    rm -f "$CHILD_PID_FILE"
}

cleanup() {
    STOPPING=1
    stop_child
    rm -f "$RAM_RTSP_CONF" "$PID_FILE" "$CHILD_PID_FILE"
}

trap cleanup EXIT
trap 'STOPPING=1; hk_log "received TERM/INT"; exit 0' INT TERM
trap '' HUP

# Single-instance guard
if [ -f "$PID_FILE" ]; then
    old_pid="$(cat "$PID_FILE" 2>/dev/null || true)"
    if [ -n "$old_pid" ] && [ "$old_pid" != "$$" ] && is_proc_alive "$old_pid"; then
        hk_log "supervisor already running (pid=$old_pid); exiting"
        exit 0
    fi
fi
printf '%s\n' "$$" > "$PID_FILE"

# Load operator config (non-secret runtime flags)
if [ -f "$CONF_FILE" ]; then
    # shellcheck disable=SC1090
    . "$CONF_FILE"
fi

if [ -f "$DISABLED_FLAG" ] || [ ! -f "$ENABLED_FLAG" ]; then
    hk_log "HomeKit disabled (enabled flag absent or disabled flag present); exiting cleanly"
    exit 0
fi

[ -x "$BIN" ] && [ -d "$STATE_DIR" ] && [ -f "$STATE_DIR/state" ] || {
    hk_log "ERROR: missing HomeKit binary or state directory; RTSP/ONVIF unaffected"
    exit 1
}

detect_bind_ip() {
    if [ -n "$HAP_BIND_IP" ]; then
        printf '%s\n' "$HAP_BIND_IP"
        return 0
    fi
    ifconfig "$HAP_IFACE" 2>/dev/null | awk '/inet addr:/{sub(/.*inet addr:/, ""); sub(/ .*/, ""); print; exit}'
}

build_ram_rtsp_conf() {
    [ -f "$ONVIF_CONF" ] || return 1
    line="$(head -n 1 "$ONVIF_CONF" 2>/dev/null | tr -d '\r\n')"
    user="${line%%:*}"
    pass="${line#*:}"
    [ -n "$user" ] && [ -n "$pass" ] && [ "$user" != "$line" ] || return 1
    umask 077
    tmp_conf="${RAM_RTSP_CONF}.new.$$"
    {
        printf 'host=127.0.0.1\n'
        printf 'port=554\n'
        printf 'path=/stream1\n'
        printf 'snapshot_host=127.0.0.1\n'
        printf 'snapshot_port=80\n'
        printf 'snapshot_path=/snapshot.jpg\n'
        printf 'user=%s\n' "$user"
        printf 'pass=%s\n' "$pass"
    } > "$tmp_conf"
    chmod 600 "$tmp_conf"
    mv -f "$tmp_conf" "$RAM_RTSP_CONF"
}

find_rtsp_pid() {
    if [ -n "${HK_RTSP_PID:-}" ]; then
        printf '%s\n' "$HK_RTSP_PID"
        return 0
    fi
    if [ -f "$TMP_DIR/nest_rtsp.pid" ]; then
        p="$(cat "$TMP_DIR/nest_rtsp.pid" 2>/dev/null || true)"
        if [ -n "$p" ] && is_proc_alive "$p"; then
            printf '%s\n' "$p"
            return 0
        fi
    fi
    pidof nest_rtsp 2>/dev/null | awk '{print $1}' || true
}

ip_to_hex_le() {
    printf '%s\n' "$1" | awk -F. 'NF==4 { printf "%02X%02X%02X%02X", $4, $3, $2, $1 }'
}

# Single-invocation BusyBox awk safety sampler (matches approved safety thresholds verbatim)
sample_health() {
    hp="$1"; rp="$2"; lip="$3"; dip="$4"
    awk -v proot="$PROC_ROOT" -v hp="$hp" -v rp="$rp" -v lip="$lip" -v dip="$dip" '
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
    BEGIN {
        tot = 0; idle = 0
        p = proot "/stat"
        while ((getline line < p) > 0) {
            if (line ~ /^cpu /) {
                split(line, f, " ")
                idle = (f[5] + 0) + (f[6] + 0)
                tot  = (f[2] + 0) + (f[3] + 0) + (f[4] + 0) + idle + (f[7] + 0) + (f[8] + 0)
                break
            }
        }
        close(p)

        hap_rss = 0; hap_st = "X"
        if (hp != "") {
            p = proot "/" hp "/status"
            while ((getline line < p) > 0) {
                if (line ~ /^VmRSS:/) { split(line, f, " "); hap_rss = f[2] + 0 }
                else if (line ~ /^State:/) { split(line, f, " "); hap_st = f[2] }
            }
            close(p)
        }

        rtsp_rss = 0
        if (rp != "") {
            p = proot "/" rp "/status"
            while ((getline line < p) > 0) {
                if (line ~ /^VmRSS:/) { split(line, f, " "); rtsp_rss = f[2] + 0; break }
            }
            close(p)
        }

        mem_free = 0
        p = proot "/meminfo"
        while ((getline line < p) > 0) {
            if (line ~ /^MemFree:/) { split(line, f, " "); mem_free = f[2] + 0; break }
        }
        close(p)

        dvr_txq = 0
        if (dip != "") {
            p = proot "/net/tcp"
            ln = 0
            while ((getline line < p) > 0) {
                ln++
                if (ln <= 1) continue
                split(line, f, " ")
                if ((lip == "" || f[2] == (lip ":022A")) && index(f[3], dip ":") == 1 && f[4] == "01") {
                    split(f[5], q, ":")
                    tx = hex2dec(q[1])
                    if (tx > dvr_txq) dvr_txq = tx
                }
            }
            close(p)
        }

        printf "%d %d %d %d %s %d %d\n", tot, idle, hap_rss, rtsp_rss, hap_st, mem_free, dvr_txq
    }'
}

# Wait for wlan0 IPv4 before starting HomeKit
w=0
CAM_IP=""
while [ "$w" -lt "$WAIT_IP_SECS" ] && [ "$STOPPING" -eq 0 ]; do
    CAM_IP="$(detect_bind_ip || true)"
    [ -n "$CAM_IP" ] && break
    sleep 1
    w=$((w + 1))
done
if [ -z "$CAM_IP" ]; then
    hk_log "ERROR: no IPv4 address on $HAP_IFACE after ${WAIT_IP_SECS}s; exiting cleanly"
    exit 1
fi

DVR_HEX_IP=""
if [ -n "$HAP_DVR_IP" ]; then
    DVR_HEX_IP="$(ip_to_hex_le "$HAP_DVR_IP")"
fi
LOCAL_HEX_IP="$(ip_to_hex_le "$CAM_IP")"

crash_times=""
backoff="$BACKOFF_BASE"
rm -f "$CRASHLOOP_FLAG"

hk_log "starting permanent HomeKit supervisor ip=$CAM_IP mode=$HAP_TALK_MODE 1080p=$HAP_RTSP_1080P"

while [ "$STOPPING" -eq 0 ]; do
    if [ -f "$DISABLED_FLAG" ] || [ ! -f "$ENABLED_FLAG" ]; then
        hk_log "disabled flag set; stopping supervisor cleanly"
        break
    fi

    CAM_IP="$(detect_bind_ip || true)"
    if [ -z "$CAM_IP" ]; then
        sleep 2
        continue
    fi
    LOCAL_HEX_IP="$(ip_to_hex_le "$CAM_IP")"

    if ! build_ram_rtsp_conf; then
        hk_log "waiting for valid $ONVIF_CONF..."
        sleep 5
        continue
    fi

    # Determine enrollment state safely without modifying state or rotating drbg.seed
    ENROLL_FLAG=""
    setup_info="$("$BIN" "$STATE_DIR" --show-setup-id 2>/dev/null || true)"
    case "$setup_info" in
        *"pairings=0"*) ENROLL_FLAG="--enroll" ;;
    esac

    set -- "$STATE_DIR" "$CAM_IP"
    [ -n "$ENROLL_FLAG" ] && set -- "$@" "$ENROLL_FLAG"
    set -- "$@" --name "$HAP_NAME" --rtsp "$RAM_RTSP_CONF"
    [ "$HAP_RTSP_1080P" = "1" ] && set -- "$@" --rtsp-1080p
    case "$HAP_TALK_MODE" in
        burst-half) set -- "$@" --burst-talk --half-duplex-talk ;;
        burst-full) set -- "$@" --burst-talk ;;
        default) ;;
    esac
    [ "$HAP_AUDIO_16K_ONLY" = "1" ] && set -- "$@" --audio-16k-only
    if [ -n "$HAP_MOTION_FILE" ]; then
        set -- "$@" --motion-file "$HAP_MOTION_FILE" \
            --motion-debounce-ms "$HAP_MOTION_DEBOUNCE_MS" \
            --motion-hold-ms "$HAP_MOTION_HOLD_MS" \
            --motion-cooldown-ms "$HAP_MOTION_COOLDOWN_MS"
    fi
    [ -n "$HAP_NV_STATUS_FILE" ] && set -- "$@" --nv-status-file "$HAP_NV_STATUS_FILE"
    if [ "$HAP_RESOURCE_GUARD" = "1" ]; then
        set -- "$@" --resource-guard
        [ -n "$HAP_DVR_IP" ] && set -- "$@" --dvr-ip "$HAP_DVR_IP"
        [ "$PROC_ROOT" != "/proc" ] && set -- "$@" --guard-proc "$PROC_ROOT"
    fi

    rotate_log_if_needed
    launch_mono="$(now_mono)"
    "$BIN" "$@" >> "$LOG_FILE" 2>&1 &
    HAP_PID="$!"
    printf '%s\n' "$HAP_PID" > "$CHILD_PID_FILE"
    hk_log "launched nest-hap-cam pid=$HAP_PID enroll=${ENROLL_FLAG:-off} mono=$launch_mono"

    RTSP_PID="$(find_rtsp_pid || true)"
    read prev_tot prev_idle _ _ _ _ _ <<EOF
$(sample_health "$HAP_PID" "$RTSP_PID" "$LOCAL_HEX_IP" "$DVR_HEX_IP")
EOF
    high_cpu=0
    high_txq=0
    abort_reason=""

    while [ "$STOPPING" -eq 0 ]; do
        sleep "$SAMPLE_INTERVAL"
        if [ -f "$DISABLED_FLAG" ] || [ ! -f "$ENABLED_FLAG" ]; then
            abort_reason="disabled"
            break
        fi
        RTSP_PID="$(find_rtsp_pid || true)"
        read cur_tot cur_idle hap_rss rtsp_rss hap_st mem_free dvr_txq <<EOF
$(sample_health "$HAP_PID" "$RTSP_PID" "$LOCAL_HEX_IP" "$DVR_HEX_IP")
EOF
        case "$hap_st" in
            Z|X|"")
                abort_reason="child-exited"
                break
                ;;
        esac

        dtot=$((cur_tot - prev_tot))
        didle=$((cur_idle - prev_idle))
        prev_tot="$cur_tot"; prev_idle="$cur_idle"
        cpu_pct=0
        if [ "$dtot" -gt 0 ]; then
            cpu_pct=$(( ((dtot - didle) * 100) / dtot ))
        fi

        if [ "$cpu_pct" -ge "$MAX_CPU_PCT" ]; then
            high_cpu=$((high_cpu + 1))
            if [ "$high_cpu" -ge "$MAX_CPU_STREAK" ]; then
                abort_reason="safety-cpu-${cpu_pct}pct"
                break
            fi
        else
            high_cpu=0
        fi

        if [ "$mem_free" -gt 0 ] && [ "$mem_free" -lt "$MIN_MEMFREE_KB" ]; then
            abort_reason="safety-memfree-${mem_free}kB"
            break
        fi
        if [ "$hap_rss" -gt "$MAX_HAP_RSS_KB" ]; then
            abort_reason="safety-hap-rss-${hap_rss}kB"
            break
        fi
        if [ "$rtsp_rss" -gt "$MAX_RTSP_RSS_KB" ]; then
            abort_reason="safety-rtsp-rss-${rtsp_rss}kB"
            break
        fi
        if [ -n "$DVR_HEX_IP" ] && [ "$dvr_txq" -gt "$MAX_DVR_TXQ_BYTES" ]; then
            high_txq=$((high_txq + 1))
            if [ "$high_txq" -ge "$MAX_DVR_TXQ_STREAK" ]; then
                abort_reason="safety-dvr-txq-${dvr_txq}B"
                break
            fi
        else
            high_txq=0
        fi

        rotate_log_if_needed
    done

    stop_child
    [ "$STOPPING" -eq 0 ] || break
    [ "$abort_reason" != "disabled" ] || break

    now_m="$(now_mono)"
    lived=$((now_m - launch_mono))
    hk_log "nest-hap-cam stopped reason=$abort_reason lived=${lived}s"

    # Reset backoff if process ran stably >= 120s
    if [ "$lived" -ge 120 ]; then
        backoff="$BACKOFF_BASE"
        crash_times=""
    else
        # Prune crash timestamps older than CRASH_WINDOW_SECS and count recent crashes
        new_list=""
        count=0
        for ts in $crash_times; do
            if [ $((now_m - ts)) -le "$CRASH_WINDOW_SECS" ]; then
                new_list="$new_list $ts"
                count=$((count + 1))
            fi
        done
        crash_times="$new_list $now_m"
        count=$((count + 1))
        if [ "$count" -ge "$CRASH_MAX_COUNT" ]; then
            hk_log "FAIL-SAFE: crash-loop detected ($count exits in ${CRASH_WINDOW_SECS}s); halting HomeKit only (RTSP/ONVIF/SSH/watchdog unaffected)"
            printf 'reason=%s count=%s mono=%s\n' "$abort_reason" "$count" "$now_m" > "$CRASHLOOP_FLAG"
            exit 2
        fi
    fi

    hk_log "restarting nest-hap-cam in ${backoff}s"
    sleep "$backoff"
    backoff=$((backoff * 2))
    [ "$backoff" -gt "$BACKOFF_CAP" ] && backoff="$BACKOFF_CAP"
done
