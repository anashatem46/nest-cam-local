#!/bin/sh
# Detached, SSH-disconnect-proof 5-minute temporary trial supervisor for ARMv6 nest-hap-cam.
# Staged and run ONLY in /tmp/nest-hap-trial (RAM tmpfs, zero flash writes) after explicit
# owner approval. Never modifies /mnt/dropcam, startup scripts, nest_rtsp, nest_onvif, or
# /dev/watchdog, and never restarts the encoder or reboots.
#
# Launch detached from SSH (after --init has succeeded):
#   setsid /tmp/nest-hap-trial/trial-supervisor.sh <CAM_WIFI_IPV4> <RTSP_PID> <ONVIF_PID> <DVR_HEX_IP> \
#       </dev/null >>/tmp/nest-hap-trial/supervisor.log 2>&1 &
set -eu

TRIAL_DIR="${TRIAL_DIR:-/tmp/nest-hap-trial}"
PROC_ROOT="${TRIAL_PROC:-/proc}"
BIN="$TRIAL_DIR/nest-hap-cam"
STATE="${TRIAL_STATE_DIR:-$TRIAL_DIR/state}"
TRIAL_ENROLL="${TRIAL_ENROLL:-1}"
CONF="$TRIAL_DIR/local.conf"
CAM_IP="${1:?usage: trial-supervisor.sh CAM_WIFI_IPV4 BASE_RTSP_PID BASE_ONVIF_PID [DVR_HEX_IP]}"
BASE_RTSP_PID="${2:?missing BASE_RTSP_PID}"
BASE_ONVIF_PID="${3:?missing BASE_ONVIF_PID}"
# Optional DVR IPv4 address in little-endian /proc/net/tcp hexadecimal format.
DVR_HEX_IP="${4:-}"
# Convert the camera address for exact local endpoint matching.
LOCAL_HEX_IP="$(echo "$CAM_IP" | awk -F. 'NF==4 { printf "%02X%02X%02X%02X", $4, $3, $2, $1 }')"

MAX_SECONDS="${TRIAL_MAX_SECONDS:-300}"
SAMPLE_INTERVAL="${TRIAL_SAMPLE_INTERVAL:-5}"
MAX_CPU_PCT="${TRIAL_MAX_CPU_PCT:-85}"
MAX_CPU_STREAK=2
MAX_HAP_RSS_KB="${TRIAL_MAX_HAP_RSS_KB:-16384}"
MAX_RTSP_RSS_KB="${TRIAL_MAX_RTSP_RSS_KB:-12288}"
MIN_MEMFREE_KB="${TRIAL_MIN_MEMFREE_KB:-65536}"
MAX_DVR_TXQ_BYTES="${TRIAL_MAX_DVR_TXQ_BYTES:-150000}"
MAX_DVR_TXQ_STREAK=2
CLEAN_STATE_DIR="${TRIAL_CLEAN_STATE_DIR:-0}"

SUP_PID="$$"
HAP_PID=""
STOP_REASON="completed"

now_mono() {
    awk '{print int($1)}' "$PROC_ROOT/uptime"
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
    if [ "$CLEAN_STATE_DIR" = "1" ] && [ -n "${TRIAL_STATE_DIR:-}" ]; then
        case "$TRIAL_STATE_DIR" in
            /tmp/*)
                case "$TRIAL_STATE_DIR" in
                    *..*) ;;
                    *) rm -rf "$TRIAL_STATE_DIR" ;;
                esac
                ;;
        esac
    fi
}

# Single-invocation BusyBox awk sampler: minimizes supervisor fork overhead (1 awk per tick
# instead of ~20 forks) and collects exact per-process (hap, rtsp, supervisor), kernel
# (usr, sys, irq, sirq), interrupt rate, memory, and DVR TCP TX queue telemetry.
sample_proc() {
    awk -v proot="$PROC_ROOT" -v hp="$HAP_PID" -v rp="$BASE_RTSP_PID" -v sp="$SUP_PID" \
        -v lip="$LOCAL_HEX_IP" -v dip="$DVR_HEX_IP" '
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
    function read_proc_jiffies(pid, inc_children,    p, line, f, j) {
        if (pid == "") return 0
        p = proot "/" pid "/stat"
        j = 0
        if ((getline line < p) > 0) {
            sub(/^.*\) /, "", line)
            split(line, f, " ")
            j = (f[12] + 0) + (f[13] + 0)
            if (inc_children) j += (f[14] + 0) + (f[15] + 0)
        }
        close(p)
        return j
    }
    BEGIN {
        mono = 0
        p = proot "/uptime"
        if ((getline line < p) > 0) { split(line, f, " "); mono = int(f[1] + 0) }
        close(p)

        tot = 0; usr = 0; sys = 0; idle = 0; irq = 0; sirq = 0; intr = 0
        p = proot "/stat"
        while ((getline line < p) > 0) {
            if (line ~ /^cpu /) {
                split(line, f, " ")
                usr  = (f[2] + 0) + (f[3] + 0)
                sys  = (f[4] + 0)
                idle = (f[5] + 0) + (f[6] + 0)
                irq  = (f[7] + 0)
                sirq = (f[8] + 0)
                tot  = usr + sys + idle + irq + sirq
            } else if (line ~ /^intr /) {
                split(line, f, " ")
                intr = f[2] + 0
            }
        }
        close(p)

        hap_j  = read_proc_jiffies(hp, 0)
        rtsp_j = read_proc_jiffies(rp, 0)
        sup_j  = read_proc_jiffies(sp, 1)

        hap_rss = 0; hap_st = "X"
        if (hp != "") {
            p = proot "/" hp "/status"
            while ((getline line < p) > 0) {
                if (line ~ /^VmRSS:/) { split(line, f, " "); hap_rss = f[2] + 0 }
                else if (line ~ /^State:/) { split(line, f, " "); hap_st = f[2] }
            }
            close(p)
            # When using real /proc, also check /proc/hp/status for alive state
            if (proot != "/proc") {
                hap_st = "X"
                p2 = "/proc/" hp "/status"
                while ((getline line < p2) > 0) {
                    if (line ~ /^State:/) { split(line, f, " "); hap_st = f[2] }
                }
                close(p2)
            }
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

        dvr_c = -1; dvr_txq = 0
        if (dip != "") {
            dvr_c = 0
            p = proot "/net/tcp"
            ln = 0
            while ((getline line < p) > 0) {
                ln++
                if (ln <= 1) continue
                split(line, f, " ")
                if (f[2] == (lip ":022A") && index(f[3], dip ":") == 1 && f[4] == "01") {
                    dvr_c++
                    split(f[5], q, ":")
                    tx = hex2dec(q[1])
                    if (tx > dvr_txq) dvr_txq = tx
                }
            }
            close(p)
        }

        printf "%d %d %d %d %d %d %d %d %d %d %d %d %d %s %d %d %d\n", \
            mono, tot, usr, sys, idle, irq, sirq, intr, \
            hap_j, rtsp_j, sup_j, hap_rss, rtsp_rss, hap_st, mem_free, dvr_c, dvr_txq
    }'
}

trap cleanup EXIT
trap 'STOP_REASON="signal-int"; exit 0' INT
trap 'STOP_REASON="signal-term"; exit 0' TERM
trap '' HUP

# Enforce RAM-only /tmp path for optional reusable TRIAL_STATE_DIR (never allow flash writes)
if [ -n "${TRIAL_STATE_DIR:-}" ]; then
    case "$TRIAL_STATE_DIR" in
        /tmp/*)
            case "$TRIAL_STATE_DIR" in
                *..*) STOP_REASON="unsafe-state-dir"; exit 1 ;;
            esac
            ;;
        *) STOP_REASON="unsafe-state-dir"; exit 1 ;;
    esac
fi

# Pre-flight verification of existing services before starting trial process
[ -x "$BIN" ] && [ -d "$STATE" ] && [ -f "$CONF" ] || { STOP_REASON="missing-trial-files"; exit 1; }
[ -d "$PROC_ROOT/$BASE_RTSP_PID" ] || { STOP_REASON="rtsp-pid-missing"; exit 1; }
[ -d "$PROC_ROOT/$BASE_ONVIF_PID" ] || { STOP_REASON="onvif-pid-missing"; exit 1; }

START_MONO="$(now_mono)"
echo "[supervisor] starting nest-hap-cam ip=$CAM_IP max=${MAX_SECONDS}s enroll=$TRIAL_ENROLL mono=$START_MONO"

set -- "$STATE" "$CAM_IP"
if [ "$TRIAL_ENROLL" = "1" ]; then set -- "$@" --enroll; fi
case "${TRIAL_TALK_MODE:-default}" in
    default) ;;
    burst-full) set -- "$@" --burst-talk ;;
    burst-half) set -- "$@" --burst-talk --half-duplex-talk ;;
    *) STOP_REASON="invalid-talk-mode"; exit 1 ;;
esac
case "${TRIAL_RTSP_1080P:-0}" in
    0) ;;
    1) set -- "$@" --rtsp-1080p ;;
    *) STOP_REASON="invalid-1080p-mode"; exit 1 ;;
esac
"$BIN" "$@" --rtsp "$CONF" &
HAP_PID="$!"
echo "[supervisor] launched HAP_PID=$HAP_PID"

read prev_mono prev_tot prev_usr prev_sys prev_idle prev_irq prev_sirq prev_intr \
     prev_hap_j prev_rtsp_j prev_sup_j _ _ _ _ _ _ <<EOF
$(sample_proc)
EOF

high_cpu_streak=0
high_txq_streak=0

while true; do
    sleep "$SAMPLE_INTERVAL"
    read cur_mono cur_tot cur_usr cur_sys cur_idle cur_irq cur_sirq cur_intr \
         cur_hap_j cur_rtsp_j cur_sup_j hap_rss rtsp_rss hap_st mem_free dvr_conns dvr_txq <<EOF
$(sample_proc)
EOF
    elapsed=$((cur_mono - START_MONO))
    dt_s=$((cur_mono - prev_mono))
    [ "$dt_s" -gt 0 ] || dt_s=1

    # 1. Check if nest-hap-cam exited on its own (e.g. pairing removal -> exit 0)
    case "$hap_st" in
        Z|X|"")
            STOP_REASON="hap-exited"
            break
            ;;
    esac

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

    # 5. CPU utilization breakdown & threshold (>= 85% for 2 consecutive 5s intervals)
    dtot=$((cur_tot - prev_tot))
    dusr=$((cur_usr - prev_usr))
    dsys=$((cur_sys - prev_sys))
    didle=$((cur_idle - prev_idle))
    dirq=$((cur_irq - prev_irq))
    dsirq=$((cur_sirq - prev_sirq))
    dintr=$((cur_intr - prev_intr))
    dhap=$((cur_hap_j - prev_hap_j))
    drtsp=$((cur_rtsp_j - prev_rtsp_j))
    dsup=$((cur_sup_j - prev_sup_j))

    prev_mono="$cur_mono"; prev_tot="$cur_tot"; prev_usr="$cur_usr"; prev_sys="$cur_sys"
    prev_idle="$cur_idle"; prev_irq="$cur_irq"; prev_sirq="$cur_sirq"; prev_intr="$cur_intr"
    prev_hap_j="$cur_hap_j"; prev_rtsp_j="$cur_rtsp_j"; prev_sup_j="$cur_sup_j"

    cpu_pct=0; usr_pct=0; sys_pct=0; irq_pct=0; sirq_pct=0
    hap_pct=0; rtsp_pct=0; sup_pct=0; irq_rate=0
    if [ "$dtot" -gt 0 ]; then
        cpu_pct=$(( ((dtot - didle) * 100) / dtot ))
        usr_pct=$(( (dusr * 100) / dtot ))
        sys_pct=$(( (dsys * 100) / dtot ))
        irq_pct=$(( (dirq * 100) / dtot ))
        sirq_pct=$(( (dsirq * 100) / dtot ))
        [ "$dhap"  -ge 0 ] && hap_pct=$(( (dhap * 100) / dtot ))
        [ "$drtsp" -ge 0 ] && rtsp_pct=$(( (drtsp * 100) / dtot ))
        [ "$dsup"  -ge 0 ] && sup_pct=$(( (dsup * 100) / dtot ))
    fi
    [ "$dintr" -ge 0 ] && irq_rate=$(( dintr / dt_s ))

    if [ "$cpu_pct" -ge "$MAX_CPU_PCT" ]; then
        high_cpu_streak=$((high_cpu_streak + 1))
        if [ "$high_cpu_streak" -ge "$MAX_CPU_STREAK" ]; then
            echo "[supervisor] t=${elapsed}s dt=${dt_s}s cpu=${cpu_pct}% (usr=${usr_pct}% sys=${sys_pct}% irq=${irq_pct}% sirq=${sirq_pct}%) proc(hap=${hap_pct}% rtsp=${rtsp_pct}% sup=${sup_pct}%) irqs=${irq_rate}/s hap_rss=${hap_rss}kB rtsp_rss=${rtsp_rss}kB memfree=${mem_free}kB dvr_c=${dvr_conns} dvr_txq=${dvr_txq}B"
            STOP_REASON="abort-cpu-${cpu_pct}pct"
            break
        fi
    else
        high_cpu_streak=0
    fi

    # 6. Memory thresholds (HAP VmRSS > 16 MiB, RTSP VmRSS > 12 MiB, or system MemFree < 64 MiB)
    if [ "$hap_rss" -gt "$MAX_HAP_RSS_KB" ]; then
        STOP_REASON="abort-hap-rss-${hap_rss}kB"
        break
    fi
    if [ "$rtsp_rss" -gt "$MAX_RTSP_RSS_KB" ]; then
        STOP_REASON="abort-rtsp-rss-${rtsp_rss}kB"
        break
    fi
    if [ "$mem_free" -lt "$MIN_MEMFREE_KB" ]; then
        STOP_REASON="abort-memfree-${mem_free}kB"
        break
    fi

    echo "[supervisor] t=${elapsed}s dt=${dt_s}s cpu=${cpu_pct}% (usr=${usr_pct}% sys=${sys_pct}% irq=${irq_pct}% sirq=${sirq_pct}%) proc(hap=${hap_pct}% rtsp=${rtsp_pct}% sup=${sup_pct}%) irqs=${irq_rate}/s hap_rss=${hap_rss}kB rtsp_rss=${rtsp_rss}kB memfree=${mem_free}kB dvr_c=${dvr_conns} dvr_txq=${dvr_txq}B"
done
