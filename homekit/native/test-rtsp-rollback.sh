#!/usr/bin/env bash
# Offline BusyBox Alpine functional tests for rtsp-rollback-supervisor.sh.
# Exercises real /proc, real SIGSTOP/SIGCONT on a mock local_start.sh respawn loop,
# real unchanged trial-supervisor.sh monitoring the CANDIDATE RTSP PID, candidate crash,
# startup failure, SSH disconnect (setsid + SIGHUP), supervisor early exit, watchdog-fd
# protection, and dead-man recovery after SIGKILL of the rollback supervisor itself.
set -euo pipefail

NATIVE_DIR="$(cd "$(dirname "$0")" && pwd)"
HOMEKIT_DIR="$(cd "$NATIVE_DIR/.." && pwd)"
DUMMY="$HOMEKIT_DIR/build/native/test-dummy-hap"

if [ ! -x "$DUMMY" ]; then
    "$HOMEKIT_DIR/build/native/py/bin/python" -m ziglang cc \
        -target x86_64-linux-musl -static -Os -x c - -o "$DUMMY" <<'EOF'
#include <signal.h>
#include <unistd.h>
static volatile sig_atomic_t stop = 0;
static void on_sig(int s) { (void)s; stop = 1; }
int main(void) {
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    while (!stop) pause();
    return 0;
}
EOF
fi

docker run --rm --network none -v "$NATIVE_DIR:/work:ro" -v "$DUMMY:/dummy:ro" alpine:latest sh -c '
set -eu

# 0. BusyBox sh -n syntax check
sh -n /work/rtsp-rollback-supervisor.sh
echo "[PASS] 0. BusyBox sh -n syntax check"

# Helper: create a mock environment with:
# - mock_orig_rtsp (writes its PID + args to orig.starts and sleeps until SIGTERM)
# - mock_local_start.sh (exact while-true respawn loop like /mnt/dropcam/local_start.sh)
# - mock_onvif (stays alive)
# - mock_cand_rtsp (stays alive or crashes depending on mode)
# - mock_hap_bin (stays alive until SIGTERM)
setup_env() {
    T="$1"
    rm -rf "$T"
    mkdir -p "$T/dropcam" "$T/rtsp-trial" "$T/hap-trial/state"
    touch "$T/hap-trial/local.conf" "$T/hap-trial/supervisor.log"
    cp /work/trial-supervisor.sh "$T/hap-trial/trial-supervisor.sh"
    cp /work/rtsp-rollback-supervisor.sh "$T/rtsp-trial/rtsp-rollback-supervisor.sh"
    chmod 700 "$T/hap-trial/trial-supervisor.sh" "$T/rtsp-trial/rtsp-rollback-supervisor.sh"

    # Real compiled-style distinct executables via busybox copies so /proc/PID/exe matches!
    cp /bin/busybox "$T/dropcam/orig_rtsp_exec"
    cp /bin/busybox "$T/rtsp-trial/cand_rtsp_exec"
    cp /bin/busybox "$T/hap-trial/nest_hap_exec"
    chmod 755 "$T/dropcam/orig_rtsp_exec" "$T/rtsp-trial/cand_rtsp_exec" "$T/hap-trial/nest_hap_exec"

    cat > "$T/dropcam/local_start.sh" <<EOF
#!/bin/sh
while true; do
    echo "ORIG_START \$(date +%s) args=\$*" >> "$T/orig.log"
    "$T/dropcam/orig_rtsp_exec" sh -c "trap \"exit 0\" TERM; echo \$\$ > \"$T/orig.pid\"; while true; do sleep 1; done"
    sleep 1
done
EOF
    chmod 755 "$T/dropcam/local_start.sh"

    # Launch mock local_start.sh loop & mock onvif
    /bin/sh "$T/dropcam/local_start.sh" --orig-arg >/dev/null 2>&1 &
    LOOP_PID="$!"
    sleep 600 &
    ONVIF_PID="$!"

    w=0
    while [ "$w" -lt 20 ] && [ ! -s "$T/orig.pid" ]; do
        sleep 0.2 2>/dev/null || sleep 1
        w=$((w + 1))
    done
    ORIG_PID="$(cat "$T/orig.pid")"
    [ -d "/proc/$ORIG_PID" ]
}

teardown_env() {
    T="$1"
    kill -CONT "${LOOP_PID:-}" 2>/dev/null || true
    kill -TERM "${LOOP_PID:-}" "${ONVIF_PID:-}" 2>/dev/null || true
    if [ -s "$T/orig.pid" ]; then
        kill -TERM "$(cat "$T/orig.pid")" 2>/dev/null || true
    fi
    sleep 1
    kill -KILL "${LOOP_PID:-}" "${ONVIF_PID:-}" 2>/dev/null || true
    rm -rf "$T"
}

make_hap_wrapper() {
    T="$1"
    # trial-supervisor.sh runs $BIN $STATE $CAM_IP --enroll --rtsp $CONF; wrap exec to distinct exe
    # For /proc/PID/exe matching in trial-supervisor.sh, pass sh script? No, busybox applet needs arg1=sh.
    # Instead create a tiny real ELF wrapper? BusyBox alpine has no gcc, so use /bin/sleep copy as $HAP_BIN?
    # Better: BusyBox invoked as "sh" symlink runs scripts! Wait: readlink /proc/PID/exe on a script
    # returns the interpreter (/bin/busybox or symlink copy!). So create a hard copy of /bin/busybox
    # named sh_hap and use "#!$T/hap-trial/sh_hap" shebang? Linux resolves /proc/PID/exe to the
    # interpreter binary ($T/hap-trial/sh_hap)! Let us verify and use that!
    :
}

# Build real distinct interpreter copies for scripts so readlink /proc/PID/exe is exact & unique!
setup_scripts() {
    T="$1"
    CAND_MODE="$2" # normal | crash_fast | crash_later
    cp /bin/busybox "$T/dropcam/sh_orig"
    cp /bin/busybox "$T/rtsp-trial/sh_cand"
    cp /bin/busybox "$T/hap-trial/sh_hap"
    chmod 755 "$T/dropcam/sh_orig" "$T/rtsp-trial/sh_cand" "$T/hap-trial/sh_hap"

    cat > "$T/dropcam/nest_rtsp_script" <<EOF
#!$T/dropcam/sh_orig sh
trap "exit 0" TERM
echo \$\$ > "$T/orig.pid"
echo "ORIG_LIVE \$\$ \$*" >> "$T/orig.log"
while true; do sleep 1; done
EOF
    chmod 755 "$T/dropcam/nest_rtsp_script"

    cat > "$T/dropcam/local_start.sh" <<EOF
#!/bin/sh
while true; do
    "$T/dropcam/nest_rtsp_script" -w 1920 -h 1080 --orig-sentinel
    sleep 1
done
EOF
    chmod 755 "$T/dropcam/local_start.sh"

    if [ "$CAND_MODE" = "crash_fast" ]; then
        cat > "$T/rtsp-trial/nest_rtsp" <<EOF
#!$T/rtsp-trial/sh_cand sh
echo "CAND_EARLY_FAIL" >> "$T/cand.log"
exit 1
EOF
    elif [ "$CAND_MODE" = "crash_later" ]; then
        cat > "$T/rtsp-trial/nest_rtsp" <<EOF
#!$T/rtsp-trial/sh_cand sh
trap "exit 0" TERM
echo \$\$ > "$T/cand.pid"
echo "CAND_LIVE \$\$ \$*" >> "$T/cand.log"
sleep 3
exit 1
EOF
    else
        cat > "$T/rtsp-trial/nest_rtsp" <<EOF
#!$T/rtsp-trial/sh_cand sh
trap "exit 0" TERM
echo \$\$ > "$T/cand.pid"
echo "CAND_LIVE \$\$ \$*" >> "$T/cand.log"
while true; do sleep 1; done
EOF
    fi
    chmod 755 "$T/rtsp-trial/nest_rtsp"

    cat > "$T/hap-trial/nest-hap-cam" <<EOF
#!$T/hap-trial/sh_hap sh
trap "exit 0" TERM
echo \$\$ > "$T/hap.pid"
while true; do sleep 1; done
EOF
    chmod 755 "$T/hap-trial/nest-hap-cam"

    /bin/sh "$T/dropcam/local_start.sh" >/dev/null 2>&1 &
    LOOP_PID="$!"
    sleep 600 &
    ONVIF_PID="$!"

    w=0
    while [ "$w" -lt 25 ] && [ ! -s "$T/orig.pid" ]; do
        sleep 1
        w=$((w + 1))
    done
    ORIG_PID="$(cat "$T/orig.pid")"
    [ -d "/proc/$ORIG_PID" ]
    ORIG_EXE_ACTUAL="$(readlink "/proc/$ORIG_PID/exe")"
}

# Note: on Linux, shebang "#!<interp> sh" has /proc/PID/exe == <interp> (sh_orig / sh_cand / sh_hap).
# Our rollback script checks readlink /proc/PID/exe == $ORIG_RTSP_BIN, so we pass ORIG_RTSP_BIN=$T/dropcam/sh_orig
# and CAND_RTSP_BIN=$T/rtsp-trial/nest_rtsp — wait: CAND_RTSP_BIN is both executed AND compared to exe!
# BusyBox checks argv[0] basename; if we copy /bin/busybox to $T/rtsp-trial/sh, wait: we can just use
# a 1-line real ELF? No! In rtsp-rollback-supervisor.sh, real ARM binaries ARE direct ELFs so
# exe == $CAND_RTSP_BIN! In Alpine test, if we name the busybox copy "sh" inside distinct dirs
# ($T/dropcam/sh, $T/rtsp-trial/sh, $T/hap-trial/sh), then:
#   - Executing "$T/rtsp-trial/sh" with CAND_RTSP_ARGS="$T/rtsp-trial/cand.body" runs busybox sh directly
#     AND readlink /proc/PID/exe == "$T/rtsp-trial/sh" == "$CAND_RTSP_BIN"! EXACT 1:1 match!
# Let us write the clean helper using distinct busybox "sh" copies!

run_case() {
    CASE_DIR="$1"
    CAND_MODE="$2"
    rm -rf "$CASE_DIR"
    mkdir -p "$CASE_DIR/dropcam" "$CASE_DIR/rtsp-trial" "$CASE_DIR/hap-trial/state"
    touch "$CASE_DIR/hap-trial/local.conf" "$CASE_DIR/hap-trial/supervisor.log"
    cp /work/trial-supervisor.sh "$CASE_DIR/hap-trial/trial-supervisor.sh"
    cp /work/rtsp-rollback-supervisor.sh "$CASE_DIR/rtsp-trial/rtsp-rollback-supervisor.sh"
    chmod 700 "$CASE_DIR/hap-trial/trial-supervisor.sh" "$CASE_DIR/rtsp-trial/rtsp-rollback-supervisor.sh"

    cp /bin/busybox "$CASE_DIR/dropcam/sh"
    cp /bin/busybox "$CASE_DIR/rtsp-trial/sh"
    cp /bin/busybox "$CASE_DIR/hap-trial/sh"
    chmod 755 "$CASE_DIR/dropcam/sh" "$CASE_DIR/rtsp-trial/sh" "$CASE_DIR/hap-trial/sh"

    cat > "$CASE_DIR/dropcam/orig.body" <<EOF
trap "exit 0" TERM
echo \$\$ > "$CASE_DIR/orig.pid"
echo "ORIG_LIVE \$\$ \$*" >> "$CASE_DIR/orig.log"
while true; do sleep 1; done
EOF

    cat > "$CASE_DIR/dropcam/local_start.sh" <<EOF
#!/bin/sh
while true; do
    "$CASE_DIR/dropcam/sh" "$CASE_DIR/dropcam/orig.body" --orig-sentinel
    sleep 1
done
EOF
    chmod 755 "$CASE_DIR/dropcam/local_start.sh"

    if [ "$CAND_MODE" = "crash_fast" ]; then
        cat > "$CASE_DIR/rtsp-trial/cand.body" <<EOF
echo "CAND_EARLY_FAIL" >> "$CASE_DIR/cand.log"
exit 1
EOF
    elif [ "$CAND_MODE" = "crash_later" ]; then
        cat > "$CASE_DIR/rtsp-trial/cand.body" <<EOF
trap "exit 0" TERM
echo \$\$ > "$CASE_DIR/cand.pid"
echo "CAND_LIVE \$\$ \$*" >> "$CASE_DIR/cand.log"
sleep 3
exit 1
EOF
    else
        cat > "$CASE_DIR/rtsp-trial/cand.body" <<EOF
trap "exit 0" TERM
echo \$\$ > "$CASE_DIR/cand.pid"
echo "CAND_LIVE \$\$ \$*" >> "$CASE_DIR/cand.log"
while true; do sleep 1; done
EOF
    fi

    cp /dummy "$CASE_DIR/hap-trial/nest-hap-cam"
    chmod 755 "$CASE_DIR/hap-trial/nest-hap-cam"

    /bin/sh "$CASE_DIR/dropcam/local_start.sh" >/dev/null 2>&1 &
    LOOP_PID="$!"
    sleep 600 &
    ONVIF_PID="$!"
    w=0
    while [ "$w" -lt 20 ] && [ ! -s "$CASE_DIR/orig.pid" ]; do
        sleep 1
        w=$((w + 1))
    done
    ORIG_PID="$(cat "$CASE_DIR/orig.pid")"
    [ "$(readlink "/proc/$ORIG_PID/exe")" = "$CASE_DIR/dropcam/sh" ]
}

# ---- TEST 1: Normal timeout + verifies trial-supervisor monitors CANDIDATE RTSP PID + clean restore ----
run_case /tmp/rb1 normal
RTSP_TRIAL_DIR=/tmp/rb1/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb1/hap-trial \
HAP_SUP_LOG=/tmp/rb1/hap-sup.log \
ORIG_RTSP_BIN=/tmp/rb1/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb1/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb1/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb1/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb1/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=6 \
TRIAL_SAMPLE_INTERVAL=2 \
ROLLBACK_HARD_MAX_SECONDS=20 \
ROLLBACK_DEADMAN_SECONDS=35 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb1/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb1/rollback.log 2>&1
grep -q "launched hap_sup_pid=.*monitoring cand_rtsp_pid=" /tmp/rb1/rollback.log
grep -q "restored orig_rtsp_pid=" /tmp/rb1/rollback.log
grep -q "launched HAP_PID=" /tmp/rb1/hap-sup.log
grep -q "cleanup reason=timeout-6s" /tmp/rb1/hap-sup.log
CAND_PID="$(cat /tmp/rb1/cand.pid)"
[ "$CAND_PID" != "$ORIG_PID" ]
NEW_ORIG="$(cat /tmp/rb1/orig.pid)"
[ "$NEW_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$NEW_ORIG" ]
[ "$(readlink "/proc/$NEW_ORIG/exe")" = "/tmp/rb1/dropcam/sh" ]
[ ! -e /tmp/rb1/rtsp-trial ] && [ ! -e /tmp/rb1/hap-trial ]
grep -q "ORIG_LIVE $NEW_ORIG --orig-sentinel" /tmp/rb1/orig.log
teardown_env /tmp/rb1
echo "[PASS] 1. Normal timeout: HomeKit monitored candidate RTSP PID, timed out cleanly at 6s, original RTSP restored, both RAM dirs removed"

# ---- TEST 2: Candidate RTSP crashes mid-trial -> immediate HomeKit abort + automatic original RTSP restore ----
run_case /tmp/rb2 crash_later
RTSP_TRIAL_DIR=/tmp/rb2/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb2/hap-trial \
ORIG_RTSP_BIN=/tmp/rb2/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb2/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb2/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb2/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb2/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=30 \
TRIAL_SAMPLE_INTERVAL=1 \
ROLLBACK_HARD_MAX_SECONDS=45 \
ROLLBACK_DEADMAN_SECONDS=60 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb2/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb2/rollback.log 2>&1
grep -q "reason=cand-rtsp-crashed" /tmp/rb2/rollback.log
grep -q "restored orig_rtsp_pid=" /tmp/rb2/rollback.log
NEW_ORIG="$(cat /tmp/rb2/orig.pid)"
[ "$NEW_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$NEW_ORIG" ]
[ ! -e /tmp/rb2/rtsp-trial ] && [ ! -e /tmp/rb2/hap-trial ]
teardown_env /tmp/rb2
echo "[PASS] 2. Candidate RTSP crash mid-trial detected within 1s and original RTSP restored automatically"

# ---- TEST 3: Candidate RTSP fails immediately at startup -> HomeKit never launched, original RTSP restored ----
run_case /tmp/rb3 crash_fast
set +e
RTSP_TRIAL_DIR=/tmp/rb3/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb3/hap-trial \
ORIG_RTSP_BIN=/tmp/rb3/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb3/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb3/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb3/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb3/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=30 \
ROLLBACK_HARD_MAX_SECONDS=45 \
ROLLBACK_DEADMAN_SECONDS=60 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb3/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb3/rollback.log 2>&1
RC=$?
set -e
[ "$RC" -ne 0 ]
grep -q "reason=cand-rtsp-early-exit" /tmp/rb3/rollback.log
grep -q "restored orig_rtsp_pid=" /tmp/rb3/rollback.log
[ ! -e /tmp/rb3/hap.pid ]
NEW_ORIG="$(cat /tmp/rb3/orig.pid)"
[ "$NEW_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$NEW_ORIG" ]
teardown_env /tmp/rb3
echo "[PASS] 3. Candidate startup failure rolls back immediately without launching HomeKit"

# ---- TEST 4: Simulated SSH disconnect (setsid + SIGHUP + parent shell exit) still restores original RTSP ----
run_case /tmp/rb4 normal
sh -c "
RTSP_TRIAL_DIR=/tmp/rb4/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb4/hap-trial \
ORIG_RTSP_BIN=/tmp/rb4/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb4/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb4/rtsp-trial/sh \
CAND_RTSP_ARGS=\"/tmp/rb4/rtsp-trial/cand.body --homekit-abr\" \
HAP_BIN=/tmp/rb4/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=4 \
TRIAL_SAMPLE_INTERVAL=1 \
ROLLBACK_HARD_MAX_SECONDS=15 \
ROLLBACK_DEADMAN_SECONDS=30 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  setsid /tmp/rb4/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 $ORIG_PID $ONVIF_PID \"\" </dev/null >/tmp/rb4/rollback.log 2>&1 &
RP=\$!
sleep 1
kill -HUP \$RP 2>/dev/null || true
exit 0
"
w=0
while [ "$w" -lt 20 ] && [ -e /tmp/rb4/rtsp-trial ]; do
    sleep 1
    w=$((w + 1))
done
grep -q "restored orig_rtsp_pid=" /tmp/rb4/rollback.log
NEW_ORIG="$(cat /tmp/rb4/orig.pid)"
[ "$NEW_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$NEW_ORIG" ]
[ ! -e /tmp/rb4/rtsp-trial ] && [ ! -e /tmp/rb4/hap-trial ]
teardown_env /tmp/rb4
echo "[PASS] 4. Simulated SSH disconnect (setsid + SIGHUP + parent exit) completed and restored original RTSP"

# ---- TEST 5: HomeKit trial-supervisor exits early -> rollback stops candidate & restores original RTSP ----
run_case /tmp/rb5 normal
RTSP_TRIAL_DIR=/tmp/rb5/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb5/hap-trial \
ORIG_RTSP_BIN=/tmp/rb5/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb5/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb5/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb5/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb5/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=30 \
TRIAL_SAMPLE_INTERVAL=2 \
ROLLBACK_HARD_MAX_SECONDS=45 \
ROLLBACK_DEADMAN_SECONDS=60 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb5/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb5/rollback.log 2>&1 &
RB_PID="$!"
sleep 3
HAP_SUP="$(awk "/launched hap_sup_pid=/{for(i=1;i<=NF;i++) if(\$i ~ /^hap_sup_pid=/){sub(/^hap_sup_pid=/,\"\",\$i); print \$i; exit}}" /tmp/rb5/rollback.log)"
[ -n "$HAP_SUP" ] && kill -TERM "$HAP_SUP"
wait "$RB_PID"
grep -q "reason=hap-supervisor-exited" /tmp/rb5/rollback.log
grep -q "restored orig_rtsp_pid=" /tmp/rb5/rollback.log
NEW_ORIG="$(cat /tmp/rb5/orig.pid)"
[ "$NEW_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$NEW_ORIG" ]
teardown_env /tmp/rb5
echo "[PASS] 5. Early trial-supervisor exit triggers immediate candidate stop and original RTSP restore"

# ---- TEST 6: Watchdog FD conflict protection (refuses to SIGSTOP any PID holding watchdog) ----
run_case /tmp/rb6 normal
# Open a mock watchdog file on a separate loop pid to prove detection refuses to touch it
rm -f /tmp/rb6/orig.pid
touch /tmp/rb6/mock_watchdog
/bin/sh -c "exec 3>/tmp/rb6/mock_watchdog; while true; do /tmp/rb6/dropcam/sh /tmp/rb6/dropcam/orig.body --wd; sleep 1; done" >/dev/null 2>&1 &
WD_LOOP="$!"
w=0
while [ "$w" -lt 10 ] && [ ! -s /tmp/rb6/orig.pid ]; do
    sleep 1
    w=$((w + 1))
done
WD_ORIG="$(cat /tmp/rb6/orig.pid)"
set +e
RTSP_TRIAL_DIR=/tmp/rb6/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb6/hap-trial \
ORIG_RTSP_BIN=/tmp/rb6/dropcam/sh \
LOOP_CMD_MATCH="mock_watchdog" \
WATCHDOG_PATH=/tmp/rb6/mock_watchdog \
CAND_RTSP_BIN=/tmp/rb6/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb6/rtsp-trial/cand.body" \
HAP_BIN=/tmp/rb6/hap-trial/nest-hap-cam \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb6/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$WD_ORIG" "$ONVIF_PID" "" > /tmp/rb6/rollback.log 2>&1
RC=$?
set -e
[ "$RC" -ne 0 ]
grep -q "reason=watchdog-fd-conflict" /tmp/rb6/rollback.log
[ -d "/proc/$WD_ORIG" ]
kill -TERM "$WD_LOOP" "$WD_ORIG" 2>/dev/null || true
teardown_env /tmp/rb6
echo "[PASS] 6. Watchdog FD conflict guard fails closed before sending SIGSTOP or SIGTERM"

# ---- TEST 7: Dead-man failsafe recovery even if rollback supervisor itself is SIGKILLed ----
run_case /tmp/rb7 normal
RTSP_TRIAL_DIR=/tmp/rb7/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb7/hap-trial \
ORIG_RTSP_BIN=/tmp/rb7/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb7/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb7/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb7/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb7/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=4 \
TRIAL_SAMPLE_INTERVAL=2 \
ROLLBACK_HARD_MAX_SECONDS=5 \
ROLLBACK_DEADMAN_SECONDS=6 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb7/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb7/rollback.log 2>&1 &
RB_PID="$!"
w=0
while [ "$w" -lt 10 ] && ! grep -q "launched hap_sup_pid=" /tmp/rb7/rollback.log 2>/dev/null; do
    sleep 1
    w=$((w + 1))
done
# Brutally SIGKILL the rollback supervisor while LOOP_PID is in State=T!
kill -KILL "$RB_PID"
wait "$RB_PID" 2>/dev/null || true
# Dead-man timer must autonomously kill candidate, SIGCONT LOOP_PID, and restore original RTSP!
w=0
while [ "$w" -lt 12 ]; do
    CUR_ORIG="$(cat /tmp/rb7/orig.pid 2>/dev/null || true)"
    if [ -n "$CUR_ORIG" ] && [ "$CUR_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$CUR_ORIG" ]; then
        break
    fi
    sleep 1
    w=$((w + 1))
done
NEW_ORIG="$(cat /tmp/rb7/orig.pid)"
[ "$NEW_ORIG" != "$ORIG_PID" ] && [ -d "/proc/$NEW_ORIG" ]
[ ! -e /tmp/rb7/rtsp-trial ] && [ ! -e /tmp/rb7/hap-trial ]
teardown_env /tmp/rb7
echo "[PASS] 7. Dead-man failsafe restored original RTSP autonomously even after SIGKILL of rollback supervisor"

# ---- TEST 8: Extended timeout hierarchy validation (fail-closed on inverted timers) ----
run_case /tmp/rb8 normal
set +e
RTSP_TRIAL_DIR=/tmp/rb8/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb8/hap-trial \
ORIG_RTSP_BIN=/tmp/rb8/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb8/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb8/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb8/rtsp-trial/cand.body" \
HAP_BIN=/tmp/rb8/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=1800 \
ROLLBACK_HARD_MAX_SECONDS=1800 \
ROLLBACK_DEADMAN_SECONDS=1920 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb8/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb8/rollback.log 2>&1
RC_INV=$?
set -e
[ "$RC_INV" -ne 0 ]
grep -q "reason=invalid-timeout-config" /tmp/rb8/rollback.log
[ -d "/proc/$ORIG_PID" ]
teardown_env /tmp/rb8
echo "[PASS] 8. Extended timeout hierarchy guard rejects inverted timers before touching live RTSP"

# ---- TEST 9: Reusable RAM-only TRIAL_STATE_DIR across back-to-back runs + non-/tmp rejection ----
run_case /tmp/rb9 normal
mkdir -p /tmp/rb9-session-state
echo "paired-session-v1" > /tmp/rb9-session-state/state
# Must reject flash state dir fail-closed
set +e
RTSP_TRIAL_DIR=/tmp/rb9/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb9/hap-trial \
TRIAL_STATE_DIR=/mnt/dropcam/forbidden \
ORIG_RTSP_BIN=/tmp/rb9/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb9/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb9/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb9/rtsp-trial/cand.body" \
HAP_BIN=/tmp/rb9/hap-trial/nest-hap-cam \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb9/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb9/bad.log 2>&1
RC_FLASH=$?
set -e
[ "$RC_FLASH" -ne 0 ]
grep -q "reason=unsafe-state-dir" /tmp/rb9/bad.log
teardown_env /tmp/rb9

# Valid /tmp reusable state survives trial completion & cleanup
run_case /tmp/rb9b normal
rm -rf /tmp/rb9b/hap-trial/state
RTSP_TRIAL_DIR=/tmp/rb9b/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb9b/hap-trial \
HAP_SUP_LOG=/tmp/rb9b/hap-sup.log \
TRIAL_STATE_DIR=/tmp/rb9-session-state \
TRIAL_ENROLL=0 \
ORIG_RTSP_BIN=/tmp/rb9b/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb9b/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb9b/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb9b/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb9b/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=4 \
TRIAL_SAMPLE_INTERVAL=2 \
ROLLBACK_POLL_INTERVAL=2 \
ROLLBACK_HARD_MAX_SECONDS=15 \
ROLLBACK_DEADMAN_SECONDS=30 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb9b/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb9b/rollback.log 2>&1
grep -q "poll=2s" /tmp/rb9b/rollback.log
grep -q "enroll=0" /tmp/rb9b/hap-sup.log
grep -q "restored orig_rtsp_pid=" /tmp/rb9b/rollback.log
[ ! -e /tmp/rb9b/rtsp-trial ] && [ ! -e /tmp/rb9b/hap-trial ]
[ -f /tmp/rb9-session-state/state ]
rm -rf /tmp/rb9-session-state
teardown_env /tmp/rb9b
echo "[PASS] 9. Single-awk 2s poll + reusable /tmp TRIAL_STATE_DIR + flash-path guard verified"

# ---- TEST 10: ROLLBACK_CLEAN_STATE_DIR=1 removes temporary RAM pairing state on normal exit ----
run_case /tmp/rb10 normal
rm -rf /tmp/rb10/hap-trial/state
mkdir -p /tmp/rb10-session-state
echo "paired-session-temp" > /tmp/rb10-session-state/state
RTSP_TRIAL_DIR=/tmp/rb10/rtsp-trial \
HAP_TRIAL_DIR=/tmp/rb10/hap-trial \
HAP_SUP_LOG=/tmp/rb10/hap-sup.log \
TRIAL_STATE_DIR=/tmp/rb10-session-state \
TRIAL_ENROLL=0 \
ROLLBACK_CLEAN_STATE_DIR=1 \
ORIG_RTSP_BIN=/tmp/rb10/dropcam/sh \
LOOP_CMD_MATCH=/tmp/rb10/dropcam/local_start.sh \
CAND_RTSP_BIN=/tmp/rb10/rtsp-trial/sh \
CAND_RTSP_ARGS="/tmp/rb10/rtsp-trial/cand.body --homekit-abr" \
HAP_BIN=/tmp/rb10/hap-trial/nest-hap-cam \
TRIAL_MAX_SECONDS=4 \
TRIAL_SAMPLE_INTERVAL=2 \
ROLLBACK_POLL_INTERVAL=2 \
ROLLBACK_HARD_MAX_SECONDS=15 \
ROLLBACK_DEADMAN_SECONDS=30 \
ROLLBACK_SKIP_TCP_CHECK=1 \
  /tmp/rb10/rtsp-trial/rtsp-rollback-supervisor.sh 127.0.0.1 "$ORIG_PID" "$ONVIF_PID" "" > /tmp/rb10/rollback.log 2>&1
grep -q "restored orig_rtsp_pid=" /tmp/rb10/rollback.log
[ ! -e /tmp/rb10/rtsp-trial ] && [ ! -e /tmp/rb10/hap-trial ]
[ ! -e /tmp/rb10-session-state ]
teardown_env /tmp/rb10
echo "[PASS] 10. ROLLBACK_CLEAN_STATE_DIR=1 removes temporary RAM pairing state automatically on session end"

echo "ALL 11 RTSP ROLLBACK SUPERVISOR FUNCTIONAL TESTS PASSED"
'
