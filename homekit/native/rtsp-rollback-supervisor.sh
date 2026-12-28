#!/bin/sh
# Detached, SSH-disconnect-proof camera-side rollback supervisor for temporary RAM-only
# candidate nest_rtsp + nest-hap-cam qualification on Nest Cam Indoor A0005.
#
# Guarantees:
# - Never writes to /mnt/dropcam or flash, never edits local_start.sh or ie_auto.sh.
# - Never touches /dev/watchdog or its feeder PID (explicitly verified before signaling).
# - Prevents local_start.sh respawn races by SIGSTOPping ONLY the verified parent loop PID
#   of live nest_rtsp before gracefully stopping original nest_rtsp.
# - Passes the NEW candidate RTSP PID to unchanged trial-supervisor.sh so HomeKit monitors
#   the active candidate RTSP process (not the previous baseline PID).
# - Unconditionally restores the exact original /mnt/dropcam/nest_rtsp (by resuming the
#   unmodified local_start.sh loop via SIGCONT) on timeout, candidate crash, HomeKit
#   supervisor exit/abort, SSH disconnect, or signal — backed by an independent dead-man
#   recovery timer in case this supervisor itself is SIGKILLed.
set -eu

RTSP_TRIAL_DIR="${RTSP_TRIAL_DIR:-/tmp/nest-rtsp-trial}"
HAP_TRIAL_DIR="${HAP_TRIAL_DIR:-/tmp/nest-hap-trial}"
PROC_ROOT="${TRIAL_PROC:-/proc}"

ORIG_RTSP_BIN="${ORIG_RTSP_BIN:-/mnt/dropcam/nest_rtsp}"
LOOP_CMD_MATCH="${LOOP_CMD_MATCH:-/mnt/dropcam/local_start.sh}"
WATCHDOG_PATH="${WATCHDOG_PATH:-/dev/watchdog}"
RTSP_PORT_HEX="${RTSP_PORT_HEX:-022A}"

CAND_RTSP_BIN="${CAND_RTSP_BIN:-$RTSP_TRIAL_DIR/nest_rtsp}"
CAND_RTSP_ARGS="${CAND_RTSP_ARGS:-}"
HAP_SUP_BIN="${HAP_SUP_BIN:-$HAP_TRIAL_DIR/trial-supervisor.sh}"
HAP_BIN="${HAP_BIN:-$HAP_TRIAL_DIR/nest-hap-cam}"
HAP_SUP_LOG="${HAP_SUP_LOG:-$HAP_TRIAL_DIR/supervisor.log}"

CAM_IP="${1:?usage: rtsp-rollback-supervisor.sh CAM_IP ORIG_RTSP_PID ONVIF_PID [DVR_HEX_IP]}"
ORIG_RTSP_PID="${2:?missing ORIG_RTSP_PID}"
ONVIF_PID="${3:?missing ONVIF_PID}"
DVR_HEX_IP="${4:-}"

TRIAL_MAX_SECONDS="${TRIAL_MAX_SECONDS:-300}"
HARD_MAX_SECONDS="${ROLLBACK_HARD_MAX_SECONDS:-$((TRIAL_MAX_SECONDS + 60))}"
DEADMAN_SECONDS="${ROLLBACK_DEADMAN_SECONDS:-$((HARD_MAX_SECONDS + 60))}"
POLL_INTERVAL="${ROLLBACK_POLL_INTERVAL:-2}"
STARTUP_WAIT_SECS="${ROLLBACK_STARTUP_WAIT_SECS:-10}"
RESTORE_WAIT_SECS="${ROLLBACK_RESTORE_WAIT_SECS:-15}"
SKIP_TCP_CHECK="${ROLLBACK_SKIP_TCP_CHECK:-0}"
KEEP_RTSP_DIR="${ROLLBACK_KEEP_DIR:-0}"
CLEAN_STATE_DIR="${ROLLBACK_CLEAN_STATE_DIR:-0}"
TRIAL_STATE_DIR="${TRIAL_STATE_DIR:-}"
TRIAL_ENROLL="${TRIAL_ENROLL:-1}"

LOOP_PID=""
LOOP_STOPPED=0
CAND_RTSP_PID=""
HAP_SUP_PID=""
DEADMAN_PID=""
STOP_REASON="completed"
CLEANED_UP=0

now_mono() {
    awk '{print int($1)}' "$PROC_ROOT/uptime"
}

proc_state() {
    awk '/^State:/{print $2; exit}' "$PROC_ROOT/$1/status" 2>/dev/null || true
}

is_proc_alive() {
    [ -n "${1:-}" ] && [ -d "$PROC_ROOT/$1" ] || return 1
    case "$(proc_state "$1")" in
        Z|X|"") return 1 ;;
    esac
    return 0
}

proc_has_fd_target() {
    pid="$1"
    needle="$2"
    for fd in "$PROC_ROOT/$pid/fd"/*; do
        [ -e "$fd" ] || continue
        tgt="$(readlink "$fd" 2>/dev/null || true)"
        case "$tgt" in
            *"$needle"*) return 0 ;;
        esac
    done
    return 1
}

rtsp_port_listening() {
    [ "$SKIP_TCP_CHECK" = "1" ] && return 0
    awk -v p=":$RTSP_PORT_HEX" 'NR>1 && index($2, p) > 0 && $4 == "0A" { found=1; exit } END { exit !found }' \
        "$PROC_ROOT/net/tcp" 2>/dev/null
}

find_live_orig_rtsp() {
    for d in "$PROC_ROOT"/[0-9]*; do
        p="${d##*/}"
        [ "$p" != "$ORIG_RTSP_PID" ] || continue
        is_proc_alive "$p" || continue
        exe="$(readlink "$d/exe" 2>/dev/null || true)"
        [ "$exe" = "$ORIG_RTSP_BIN" ] || continue
        pp="$(awk '/^PPid:/{print $2; exit}' "$d/status" 2>/dev/null || true)"
        if [ -z "$LOOP_PID" ] || [ "$pp" = "$LOOP_PID" ]; then
            echo "$p"
            return 0
        fi
    done
    return 1
}

stop_verified_pid() {
    pid="$1"
    expected_exe="$2"
    wait_secs="${3:-8}"
    [ -n "$pid" ] || return 0
    if is_proc_alive "$pid"; then
        exe="$(readlink "$PROC_ROOT/$pid/exe" 2>/dev/null || true)"
        if [ -z "$expected_exe" ] || [ "$exe" = "$expected_exe" ]; then
            kill -TERM "$pid" 2>/dev/null || true
            w=0
            while [ "$w" -lt "$wait_secs" ] && is_proc_alive "$pid"; do
                sleep 1
                w=$((w + 1))
            done
            if is_proc_alive "$pid"; then
                kill -KILL "$pid" 2>/dev/null || true
                sleep 1
            fi
        fi
    fi
    wait "$pid" 2>/dev/null || true
}

stop_deadman() {
    [ -n "$DEADMAN_PID" ] || return 0
    if is_proc_alive "$DEADMAN_PID"; then
        # Kill dead-man process group (launched with setsid) so its sleep child also exits cleanly
        kill -TERM "-$DEADMAN_PID" 2>/dev/null || kill -TERM "$DEADMAN_PID" 2>/dev/null || true
        sleep 1
        kill -KILL "-$DEADMAN_PID" 2>/dev/null || kill -KILL "$DEADMAN_PID" 2>/dev/null || true
    fi
    DEADMAN_PID=""
}

cleanup() {
    [ "$CLEANED_UP" -eq 0 ] || return 0
    CLEANED_UP=1
    trap - EXIT INT TERM

    echo "[rollback] cleanup start reason=$STOP_REASON mono=$(now_mono)"

    # 1. Stop HomeKit trial-supervisor.sh cleanly and wait for it to clean /tmp/nest-hap-trial
    if [ -n "$HAP_SUP_PID" ]; then
        if is_proc_alive "$HAP_SUP_PID"; then
            kill -TERM "$HAP_SUP_PID" 2>/dev/null || true
            w=0
            while [ "$w" -lt 15 ] && is_proc_alive "$HAP_SUP_PID"; do
                sleep 1
                w=$((w + 1))
            done
            if is_proc_alive "$HAP_SUP_PID"; then
                kill -KILL "$HAP_SUP_PID" 2>/dev/null || true
            fi
        fi
        wait "$HAP_SUP_PID" 2>/dev/null || true
        HAP_SUP_PID=""
    fi

    # Belt-and-suspenders: ensure no verified nest-hap-cam binary remains if supervisor died early
    for d in "$PROC_ROOT"/[0-9]*; do
        p="${d##*/}"
        is_proc_alive "$p" || continue
        exe="$(readlink "$d/exe" 2>/dev/null || true)"
        if [ "$exe" = "$HAP_BIN" ]; then
            stop_verified_pid "$p" "$HAP_BIN" 5
        fi
    done
    rm -rf "$HAP_TRIAL_DIR" 2>/dev/null || true

    # 2. Gracefully stop candidate nest_rtsp so IAV enters idle & ALSA closes cleanly
    if [ -n "$CAND_RTSP_PID" ]; then
        stop_verified_pid "$CAND_RTSP_PID" "$CAND_RTSP_BIN" 8
        CAND_RTSP_PID=""
    fi

    # 3. Resume original local_start.sh supervision loop (SIGCONT)
    RESTORED_PID=""
    if [ "$LOOP_STOPPED" -eq 1 ] && [ -n "$LOOP_PID" ] && [ -d "$PROC_ROOT/$LOOP_PID" ]; then
        kill -CONT "$LOOP_PID" 2>/dev/null || true
        LOOP_STOPPED=0
        echo "[rollback] resumed loop_pid=$LOOP_PID via SIGCONT"

        w=0
        while [ "$w" -lt "$RESTORE_WAIT_SECS" ]; do
            RESTORED_PID="$(find_live_orig_rtsp || true)"
            if [ -n "$RESTORED_PID" ] && rtsp_port_listening; then
                break
            fi
            sleep 1
            w=$((w + 1))
        done
    fi

    if [ -n "$RESTORED_PID" ]; then
        echo "[rollback] restored orig_rtsp_pid=$RESTORED_PID exe=$ORIG_RTSP_BIN listen=ok mono=$(now_mono)"
    else
        echo "[rollback] WARNING: orig_rtsp_restore_unverified loop_pid=${LOOP_PID:-none} mono=$(now_mono)"
    fi

    # 4. Stop independent dead-man timer now that original RTSP is restored
    stop_deadman

    # 5. Clean candidate RTSP staging directory (and optional temporary RAM pairing state on session end)
    if [ "$KEEP_RTSP_DIR" != "1" ]; then
        rm -rf "$RTSP_TRIAL_DIR" 2>/dev/null || true
    fi
    if [ "$CLEAN_STATE_DIR" = "1" ] && [ -n "$TRIAL_STATE_DIR" ]; then
        case "$TRIAL_STATE_DIR" in
            /tmp/*)
                case "$TRIAL_STATE_DIR" in
                    *..*) ;;
                    *) rm -rf "$TRIAL_STATE_DIR" 2>/dev/null || true ;;
                esac
                ;;
        esac
    fi
}

trap cleanup EXIT
trap 'STOP_REASON="signal-int"; exit 0' INT
trap 'STOP_REASON="signal-term"; exit 0' TERM
trap '' HUP

# Single-awk monitor sample: reads /proc/uptime + candidate RTSP + HomeKit supervisor
# states in ONE BusyBox awk invocation (~7x fewer forks/sec than separate per-file checks).
poll_rollback_state() {
    awk -v proot="$PROC_ROOT" -v cpid="$CAND_RTSP_PID" -v hpid="$HAP_SUP_PID" '
    BEGIN {
        mono = 0
        p = proot "/uptime"
        if ((getline line < p) > 0) { split(line, f, " "); mono = int(f[1] + 0) }
        close(p)

        cst = "GONE"
        if (cpid != "") {
            p = proot "/" cpid "/status"
            while ((getline line < p) > 0) {
                if (line ~ /^State:/) { split(line, f, " "); cst = f[2]; break }
            }
            close(p)
        }

        hst = "GONE"
        if (hpid != "") {
            p = proot "/" hpid "/status"
            while ((getline line < p) > 0) {
                if (line ~ /^State:/) { split(line, f, " "); hst = f[2]; break }
            }
            close(p)
        }

        printf "%d %s %s\n", mono, cst, hst
    }'
}

# ---- Pre-flight verification (100% read-only; abort cleanly before touching anything) ----
[ "$TRIAL_MAX_SECONDS" -gt 0 ] && [ "$HARD_MAX_SECONDS" -gt "$TRIAL_MAX_SECONDS" ] && \
    [ "$DEADMAN_SECONDS" -gt "$HARD_MAX_SECONDS" ] && [ "$POLL_INTERVAL" -ge 1 ] || {
    echo "[rollback] abort: invalid timeout hierarchy trial=$TRIAL_MAX_SECONDS hard=$HARD_MAX_SECONDS deadman=$DEADMAN_SECONDS poll=$POLL_INTERVAL"
    STOP_REASON="invalid-timeout-config"
    exit 1
}
if [ -n "$TRIAL_STATE_DIR" ]; then
    case "$TRIAL_STATE_DIR" in
        /tmp/*)
            case "$TRIAL_STATE_DIR" in
                *..*) STOP_REASON="unsafe-state-dir"; exit 1 ;;
            esac
            ;;
        *)
            echo "[rollback] abort: TRIAL_STATE_DIR must reside under /tmp/ (got $TRIAL_STATE_DIR)"
            STOP_REASON="unsafe-state-dir"
            exit 1
            ;;
    esac
fi
EXPECTED_STATE_DIR="${TRIAL_STATE_DIR:-$HAP_TRIAL_DIR/state}"
[ -x "$CAND_RTSP_BIN" ] || { STOP_REASON="missing-cand-rtsp"; exit 1; }
[ -x "$HAP_SUP_BIN" ] && [ -x "$HAP_BIN" ] && [ -d "$EXPECTED_STATE_DIR" ] && [ -f "$HAP_TRIAL_DIR/local.conf" ] || {
    STOP_REASON="missing-hap-trial-files"; exit 1;
}
is_proc_alive "$ORIG_RTSP_PID" || { STOP_REASON="orig-rtsp-not-alive"; exit 1; }
is_proc_alive "$ONVIF_PID" || { STOP_REASON="onvif-not-alive"; exit 1; }

ORIG_EXE="$(readlink "$PROC_ROOT/$ORIG_RTSP_PID/exe" 2>/dev/null || true)"
[ "$ORIG_EXE" = "$ORIG_RTSP_BIN" ] || {
    echo "[rollback] abort: orig pid $ORIG_RTSP_PID exe=$ORIG_EXE != $ORIG_RTSP_BIN"
    STOP_REASON="orig-rtsp-exe-mismatch"
    exit 1
}

LOOP_PID="$(awk '/^PPid:/{print $2; exit}' "$PROC_ROOT/$ORIG_RTSP_PID/status" 2>/dev/null || true)"
[ -n "$LOOP_PID" ] && [ "$LOOP_PID" -gt 1 ] && is_proc_alive "$LOOP_PID" || {
    STOP_REASON="invalid-loop-ppid"
    exit 1
}

LOOP_CMD="$(tr '\0' ' ' < "$PROC_ROOT/$LOOP_PID/cmdline" 2>/dev/null || true)"
case "$LOOP_CMD" in
    *"$LOOP_CMD_MATCH"*) ;;
    *)
        echo "[rollback] abort: loop pid $LOOP_PID cmd=[$LOOP_CMD] does not match [$LOOP_CMD_MATCH]"
        STOP_REASON="loop-cmd-mismatch"
        exit 1
        ;;
esac

# Watchdog protection: NEVER signal any process holding /dev/watchdog open
if proc_has_fd_target "$LOOP_PID" "$WATCHDOG_PATH" || proc_has_fd_target "$ORIG_RTSP_PID" "$WATCHDOG_PATH"; then
    echo "[rollback] abort: watchdog fd ($WATCHDOG_PATH) detected on loop/rtsp pid"
    STOP_REASON="watchdog-fd-conflict"
    exit 1
fi

START_MONO="$(now_mono)"
echo "[rollback] preflight ok orig_rtsp=$ORIG_RTSP_PID loop_pid=$LOOP_PID onvif=$ONVIF_PID max=${TRIAL_MAX_SECONDS}s hard=${HARD_MAX_SECONDS}s deadman=${DEADMAN_SECONDS}s mono=$START_MONO"

# ---- Arm independent dead-man recovery failsafe (survives SIGKILL of this supervisor) ----
setsid /bin/sh -c '
trap "" HUP
sleep "$1"
for d in "$2"/[0-9]*; do
    p="${d##*/}"
    exe="$(readlink "$d/exe" 2>/dev/null || true)"
    if [ "$exe" = "$3" ] || [ "$exe" = "$4" ]; then
        kill -TERM "$p" 2>/dev/null || true
    fi
done
sleep 3
for d in "$2"/[0-9]*; do
    p="${d##*/}"
    exe="$(readlink "$d/exe" 2>/dev/null || true)"
    if [ "$exe" = "$3" ] || [ "$exe" = "$4" ]; then
        kill -KILL "$p" 2>/dev/null || true
    fi
done
kill -CONT "$5" 2>/dev/null || true
rm -rf "$6" "$7" 2>/dev/null || true
if [ -n "${8:-}" ]; then
    case "$8" in
        /tmp/*) rm -rf "$8" 2>/dev/null || true ;;
    esac
fi
' _ "$DEADMAN_SECONDS" "$PROC_ROOT" "$HAP_BIN" "$CAND_RTSP_BIN" "$LOOP_PID" "$HAP_TRIAL_DIR" "$RTSP_TRIAL_DIR" "$TRIAL_STATE_DIR" </dev/null >/dev/null 2>&1 &
DEADMAN_PID="$!"
sleep 1
is_proc_alive "$DEADMAN_PID" || {
    echo "[rollback] abort: deadman timer failed to start"
    STOP_REASON="deadman-start-failed"
    exit 1
}
echo "[rollback] armed deadman_pid=$DEADMAN_PID state=$(proc_state "$DEADMAN_PID") delay=${DEADMAN_SECONDS}s"

# ---- Step 1: Pause local_start.sh loop (SIGSTOP) to eliminate respawn race ----
kill -STOP "$LOOP_PID"
LOOP_STOPPED=1
w=0
while [ "$w" -lt 4 ]; do
    st="$(proc_state "$LOOP_PID")"
    [ "$st" = "T" ] && break
    sleep 1
    w=$((w + 1))
done
[ "$(proc_state "$LOOP_PID")" = "T" ] || {
    STOP_REASON="loop-sigstop-failed"
    exit 1
}
echo "[rollback] paused loop_pid=$LOOP_PID state=T"

# ---- Step 2: Gracefully stop original nest_rtsp (IAV idle + ALSA close) ----
kill -TERM "$ORIG_RTSP_PID" 2>/dev/null || true
w=0
while [ "$w" -lt 10 ] && is_proc_alive "$ORIG_RTSP_PID"; do
    sleep 1
    w=$((w + 1))
done
if is_proc_alive "$ORIG_RTSP_PID"; then
    echo "[rollback] abort: orig_rtsp=$ORIG_RTSP_PID did not exit cleanly within 10s"
    STOP_REASON="orig-rtsp-stop-timeout"
    exit 1
fi
# Explicitly verify resource release (empty fd table + TCP 554 no longer LISTEN) even if unreaped zombie
w=0
while [ "$w" -lt 5 ]; do
    fd_left=0
    for f in "$PROC_ROOT/$ORIG_RTSP_PID/fd"/*; do
        [ -e "$f" ] && fd_left=$((fd_left + 1))
    done
    if [ "$fd_left" -eq 0 ] && ( [ "$SKIP_TCP_CHECK" = "1" ] || ! rtsp_port_listening ); then
        break
    fi
    sleep 1
    w=$((w + 1))
done
if [ "$SKIP_TCP_CHECK" != "1" ] && rtsp_port_listening; then
    echo "[rollback] abort: TCP :$RTSP_PORT_HEX still LISTEN after orig_rtsp exit"
    STOP_REASON="rtsp-port-still-busy"
    exit 1
fi
echo "[rollback] orig_rtsp=$ORIG_RTSP_PID exited cleanly state=$(proc_state "$ORIG_RTSP_PID") fds=0 port_free=ok mono=$(now_mono)"

# ---- Step 3: Launch candidate nest_rtsp entirely from /tmp ----
# shellcheck disable=SC2086
"$CAND_RTSP_BIN" $CAND_RTSP_ARGS >/dev/null 2>&1 &
CAND_RTSP_PID="$!"
echo "[rollback] launched cand_rtsp_pid=$CAND_RTSP_PID bin=$CAND_RTSP_BIN"

w=0
cand_ready=0
while [ "$w" -lt "$STARTUP_WAIT_SECS" ]; do
    if ! is_proc_alive "$CAND_RTSP_PID"; then
        STOP_REASON="cand-rtsp-early-exit"
        exit 1
    fi
    if rtsp_port_listening; then
        cand_ready=1
        break
    fi
    sleep 1
    w=$((w + 1))
done
if [ "$cand_ready" -ne 1 ]; then
    STOP_REASON="cand-rtsp-listen-timeout"
    exit 1
fi
echo "[rollback] cand_rtsp_pid=$CAND_RTSP_PID ready listen=ok mono=$(now_mono)"

# ---- Step 4: Launch unchanged trial-supervisor.sh monitoring CANDIDATE RTSP PID ----
TRIAL_DIR="$HAP_TRIAL_DIR" \
TRIAL_STATE_DIR="$TRIAL_STATE_DIR" \
TRIAL_ENROLL="$TRIAL_ENROLL" \
TRIAL_MAX_SECONDS="$TRIAL_MAX_SECONDS" \
    "$HAP_SUP_BIN" "$CAM_IP" "$CAND_RTSP_PID" "$ONVIF_PID" "$DVR_HEX_IP" \
    </dev/null >>"$HAP_SUP_LOG" 2>&1 &
HAP_SUP_PID="$!"
echo "[rollback] launched hap_sup_pid=$HAP_SUP_PID monitoring cand_rtsp_pid=$CAND_RTSP_PID poll=${POLL_INTERVAL}s"

# ---- Step 5: Low-overhead single-awk supervision loop (default 2s ticks) ----
while true; do
    sleep "$POLL_INTERVAL"
    read cur_mono cand_st hap_sup_st <<EOF
$(poll_rollback_state)
EOF
    elapsed=$((cur_mono - START_MONO))

    case "$cand_st" in
        Z|X|GONE|"")
            wait "$CAND_RTSP_PID" 2>/dev/null || true
            CAND_RTSP_PID=""
            STOP_REASON="cand-rtsp-crashed"
            break
            ;;
    esac

    case "$hap_sup_st" in
        Z|X|GONE|"")
            wait "$HAP_SUP_PID" 2>/dev/null || true
            HAP_SUP_PID=""
            STOP_REASON="hap-supervisor-exited"
            break
            ;;
    esac

    if [ "$elapsed" -ge "$HARD_MAX_SECONDS" ]; then
        STOP_REASON="hard-timeout-${HARD_MAX_SECONDS}s"
        break
    fi
done
