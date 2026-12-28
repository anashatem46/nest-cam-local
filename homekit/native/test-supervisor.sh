#!/usr/bin/env bash
# Functional test suite for homekit/native/trial-supervisor.sh inside an isolated
# --network none BusyBox Alpine container (same shell/awk family as Linux 2.6.38.8).
# Tests real /proc timeout, real setsid + SIGHUP simulated SSH disconnect, verified
# /proc/$PID/exe process identification, CPU/RAM/MemFree/DVR-disconnect/DVR-txq/
# existing-service threshold aborts, and full TRIAL_DIR cleanup.
set -euo pipefail

HOMEKIT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="nest-qemu-arm1176:alpine"
DUMMY="$HOMEKIT_DIR/build/native/test-dummy-hap"

# Compile tiny static Linux x86_64 dummy ELF so /proc/$PID/exe matches $BIN cleanly.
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

docker run --rm --network none \
    -v "$HOMEKIT_DIR/native:/n:ro" \
    -v "$DUMMY:/dummy:ro" \
    "$IMAGE" sh -c '
set -eu

sh -n /n/trial-supervisor.sh
echo "[PASS] 0. BusyBox sh -n syntax check"

# ---- Helper for real-/proc tests (Cases 1, 2, 9) ----
prep_real_trial() {
    TDIR="$1"
    rm -rf "$TDIR"
    mkdir -p "$TDIR/state"
    cp /dummy "$TDIR/nest-hap-cam"
    chmod 700 "$TDIR/nest-hap-cam"
    echo "host=127.0.0.1" > "$TDIR/local.conf"
    chmod 600 "$TDIR/local.conf"
}

# ---- Test 1: Real /proc hard timeout + verified-PID kill + full directory cleanup ----
prep_real_trial /tmp/t1
sleep 60 & P_RTSP=$!
sleep 60 & P_ONVIF=$!
LOG1="/tmp/t1.out"
TRIAL_DIR=/tmp/t1 TRIAL_MAX_SECONDS=3 TRIAL_SAMPLE_INTERVAL=1 \
    /n/trial-supervisor.sh 192.0.2.13 "$P_RTSP" "$P_ONVIF" "" >"$LOG1" 2>&1
grep -q "cleanup reason=timeout-3s" "$LOG1"
[ ! -e /tmp/t1 ]
HAP1="$(awk -F= "/launched HAP_PID=/{print \$2}" "$LOG1")"
! kill -0 "$HAP1" 2>/dev/null
kill -0 "$P_RTSP" && kill -0 "$P_ONVIF"
kill "$P_RTSP" "$P_ONVIF" 2>/dev/null || true
wait "$P_RTSP" "$P_ONVIF" 2>/dev/null || true
echo "[PASS] 1. Real /proc hard timeout, verified-PID SIGTERM, and full TRIAL_DIR removal"

# ---- Test 2: Simulated SSH disconnect (setsid + parent exit + SIGHUP) ----
prep_real_trial /tmp/t2
sleep 60 & P_RTSP=$!
sleep 60 & P_ONVIF=$!
LOG2="/tmp/t2.out"
(
    # Simulate an SSH session launching detached supervisor, then receiving HUP and exiting.
    setsid env TRIAL_DIR=/tmp/t2 TRIAL_MAX_SECONDS=3 TRIAL_SAMPLE_INTERVAL=1 \
        /n/trial-supervisor.sh 192.0.2.13 "$P_RTSP" "$P_ONVIF" "" \
        </dev/null >"$LOG2" 2>&1 &
    SUP_PID=$!
    sleep 1
    kill -HUP "$SUP_PID" 2>/dev/null || true
    exit 0
)
# Wait up to 8s for detached supervisor to enforce timeout and remove /tmp/t2
w=0
while [ "$w" -lt 8 ] && [ -e /tmp/t2 ]; do
    sleep 1
    w=$((w + 1))
done
[ ! -e /tmp/t2 ]
grep -q "cleanup reason=timeout-3s" "$LOG2"
HAP2="$(awk -F= "/launched HAP_PID=/{print \$2}" "$LOG2")"
! kill -0 "$HAP2" 2>/dev/null
kill "$P_RTSP" "$P_ONVIF" 2>/dev/null || true
wait "$P_RTSP" "$P_ONVIF" 2>/dev/null || true
echo "[PASS] 2. Simulated SSH disconnect (setsid + SIGHUP + parent exit) still timed out and cleaned up"

# ---- Helper for synthetic /proc threshold tests (Cases 3-8) ----
run_thresh_case() {
    NAME="$1"
    EXPECT="$2"
    MODE="$3"
    TDIR="/tmp/tc-$NAME"
    PROOT="/tmp/pr-$NAME"
    LOG="/tmp/log-$NAME"
    rm -rf "$TDIR" "$PROOT" "$LOG"
    mkdir -p "$TDIR/state" "$PROOT/net" "$PROOT/953" "$PROOT/1045"
    cp /dummy "$TDIR/nest-hap-cam"
    chmod 700 "$TDIR/nest-hap-cam"
    echo "host=127.0.0.1" > "$TDIR/local.conf"
    chmod 600 "$TDIR/local.conf"

    echo "1000.00 800.00" > "$PROOT/uptime"
    echo "cpu  1000 0 1000 8000 0 0 0 0 0 0" > "$PROOT/stat"
    printf "MemTotal: 135292 kB\nMemFree: 106800 kB\n" > "$PROOT/meminfo"
    printf "  sl  local_address rem_address st tx_queue:rx_queue\n   6: 0D0200C0:022A 0B0200C0:AD80 01 000000B0:00000000\n" > "$PROOT/net/tcp"

    # Launch supervisor in background, mirror real HAP_PID into $PROOT, then inject fault
    TRIAL_DIR="$TDIR" TRIAL_PROC="$PROOT" TRIAL_MAX_SECONDS=20 TRIAL_SAMPLE_INTERVAL=1 \
        /n/trial-supervisor.sh 192.0.2.13 953 1045 0B0200C0 >"$LOG" 2>&1 &
    SUP=$!

    # Wait briefly for HAP_PID line
    HAP=""
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        HAP="$(awk -F= "/launched HAP_PID=/{print \$2}" "$LOG" 2>/dev/null || true)"
        [ -n "$HAP" ] && break
        sleep 1
    done
    [ -n "$HAP" ]
    mkdir -p "$PROOT/$HAP"
    ln -s "$TDIR/nest-hap-cam" "$PROOT/$HAP/exe"
    printf "VmRSS:\t2048 kB\n" > "$PROOT/$HAP/status"
    printf "VmRSS:\t2200 kB\n" > "$PROOT/953/status"

    case "$MODE" in
        cpu)
            # Two consecutive 95% busy intervals
            sleep 1
            echo "1001.00 800.05" > "$PROOT/uptime"
            echo "cpu  1950 0 1000 8050 0 0 0 0 0 0" > "$PROOT/stat"
            sleep 1
            echo "1002.00 800.10" > "$PROOT/uptime"
            echo "cpu  2900 0 1000 8100 0 0 0 0 0 0" > "$PROOT/stat"
            ;;
        rss)
            printf "VmRSS:\t20000 kB\n" > "$PROOT/$HAP/status"
            ;;
        rtsp_rss)
            printf "VmRSS:\t14000 kB\n" > "$PROOT/953/status"
            ;;
        memfree)
            printf "MemTotal: 135292 kB\nMemFree: 50000 kB\n" > "$PROOT/meminfo"
            ;;
        dvr_drop)
            # Remove the simulated DVR connection and keep the unrelated loopback session.
            printf "  sl  local_address rem_address st tx_queue:rx_queue\n   6: 0100007F:022A 0100007F:9999 01 00000000:00000000\n" > "$PROOT/net/tcp"
            ;;
        dvr_txq)
            # 0x00027100 = 160000 bytes > 150000 limit across 2 consecutive ticks
            printf "  sl  local_address rem_address st tx_queue:rx_queue\n   6: 0D0200C0:022A 0B0200C0:C123 01 00027100:00000000\n" > "$PROOT/net/tcp"
            ;;
        rtsp_gone)
            rm -rf "$PROOT/953"
            ;;
    esac

    wait "$SUP" || true
    grep -q "cleanup reason=$EXPECT" "$LOG" || { cat "$LOG"; exit 1; }
    [ ! -e "$TDIR" ]
    ! kill -0 "$HAP" 2>/dev/null
    rm -rf "$PROOT" "$LOG"
    echo "[PASS] threshold $NAME -> $EXPECT"
}

run_thresh_case cpu "abort-cpu-" cpu
run_thresh_case rss "abort-hap-rss-20000kB" rss
run_thresh_case rtsp_rss "abort-rtsp-rss-14000kB" rtsp_rss
run_thresh_case memfree "abort-memfree-50000kB" memfree
run_thresh_case dvr_drop "abort-dvr-rtsp-disconnected" dvr_drop
run_thresh_case dvr_txq "abort-dvr-wifi-txq-160000" dvr_txq
run_thresh_case rtsp_gone "abort-rtsp-pid-gone" rtsp_gone

# ---- Test 9: Process identity safety (/proc/$PID/exe mismatch refuses to kill unrelated PID) ----
TDIR="/tmp/tc-id"
PROOT="/tmp/pr-id"
LOG="/tmp/log-id"
rm -rf "$TDIR" "$PROOT" "$LOG"
mkdir -p "$TDIR/state" "$PROOT/net" "$PROOT/953" "$PROOT/1045"
cp /dummy "$TDIR/nest-hap-cam"
chmod 700 "$TDIR/nest-hap-cam"
echo "host=127.0.0.1" > "$TDIR/local.conf"
chmod 600 "$TDIR/local.conf"
echo "1000.00 800.00" > "$PROOT/uptime"
echo "cpu  1000 0 1000 8000 0 0 0 0 0 0" > "$PROOT/stat"
printf "MemTotal: 135292 kB\nMemFree: 106800 kB\n" > "$PROOT/meminfo"
printf "  sl  local_address rem_address st tx_queue:rx_queue\n   6: 0D0200C0:022A 0B0200C0:AD80 01 000000B0:00000000\n" > "$PROOT/net/tcp"

# Verify stop_verified_hap does NOT kill a PID whose exe points to /mnt/dropcam/nest_rtsp
TRIAL_DIR="$TDIR" TRIAL_PROC="$PROOT" TRIAL_MAX_SECONDS=20 TRIAL_SAMPLE_INTERVAL=1 \
    /n/trial-supervisor.sh 192.0.2.13 953 1045 0B0200C0 >"$LOG" 2>&1 &
SUP=$!
HAP=""
for _ in 1 2 3 4 5; do
    HAP="$(awk -F= "/launched HAP_PID=/{print \$2}" "$LOG" 2>/dev/null || true)"
    [ -n "$HAP" ] && break
    sleep 1
done
mkdir -p "$PROOT/$HAP"
ln -s "/mnt/dropcam/nest_rtsp" "$PROOT/$HAP/exe"
printf "VmRSS:\t2048 kB\n" > "$PROOT/$HAP/status"
rmdir "$PROOT/953"
sleep 2
# Because exe != $BIN, supervisor must NOT have killed HAP (it is still alive -> kill it manually in test cleanup)
kill -0 "$HAP"
kill -TERM "$HAP"
wait "$SUP" || true
[ ! -e "$TDIR" ]
rm -rf "$PROOT" "$LOG"
echo "[PASS] 9. Process identity safety (/proc/PID/exe mismatch never kills unrelated process)"

# ---- Test 10: Per-process CPU attribution (usr/sys/irq/sirq, hap/rtsp/sup, irqs/s, dt) ----
TDIR="/tmp/tc-attr"
PROOT="/tmp/pr-attr"
LOG="/tmp/log-attr"
rm -rf "$TDIR" "$PROOT" "$LOG"
mkdir -p "$TDIR/state" "$PROOT/net" "$PROOT/953" "$PROOT/1045"
cp /dummy "$TDIR/nest-hap-cam"
chmod 700 "$TDIR/nest-hap-cam"
echo "host=127.0.0.1" > "$TDIR/local.conf"
chmod 600 "$TDIR/local.conf"
echo "1000.00 800.00" > "$PROOT/uptime"
printf "cpu  1000 0 1000 8000 0 100 200 0 0 0\nintr 10000 0 0\n" > "$PROOT/stat"
printf "VmRSS:\t2150 kB\n" > "$PROOT/953/status"
echo "953 (nest rtsp) S 1 1 1 0 -1 0 0 0 0 0 100 50 0 0 20 0 1" > "$PROOT/953/stat"
printf "MemTotal: 135292 kB\nMemFree: 106800 kB\n" > "$PROOT/meminfo"
printf "  sl  local_address rem_address st tx_queue:rx_queue\n   6: 0D0200C0:022A 0B0200C0:AD80 01 000000B0:00000000\n" > "$PROOT/net/tcp"

TRIAL_DIR="$TDIR" TRIAL_PROC="$PROOT" TRIAL_MAX_SECONDS=20 TRIAL_SAMPLE_INTERVAL=1 \
    /n/trial-supervisor.sh 192.0.2.13 953 1045 0B0200C0 >"$LOG" 2>&1 &
SUP=$!
HAP=""
for _ in 1 2 3 4 5; do
    HAP="$(awk -F= "/launched HAP_PID=/{print \$2}" "$LOG" 2>/dev/null || true)"
    [ -n "$HAP" ] && break
    sleep 1
done
[ -n "$HAP" ]
mkdir -p "$PROOT/$HAP" "$PROOT/$SUP"
ln -s "$TDIR/nest-hap-cam" "$PROOT/$HAP/exe"
printf "VmRSS:\t1704 kB\n" > "$PROOT/$HAP/status"
echo "$HAP (nest-hap-cam) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1" > "$PROOT/$HAP/stat"
echo "$SUP (trial-sup) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1" > "$PROOT/$SUP/stat"

# Wait 1 tick to let baseline settle, then inject exact +500 jiffies over dt=5s:
# usr=+150 (30%), sys=+125 (25%), idle=+125 (25%), irq=+25 (5%), sirq=+75 (15%) => cpu=75%
# hap=+100 (20%), rtsp=+150 (30%), sup=+10 (2%), intr=+2500 (500/s)
sleep 1
echo "1005.00 801.25" > "$PROOT/uptime"
printf "cpu  1150 0 1125 8125 0 125 275 0 0 0\nintr 12500 0 0\n" > "$PROOT/stat"
echo "$HAP (nest-hap-cam) S 1 1 1 0 -1 0 0 0 0 0 60 40 0 0 20 0 1" > "$PROOT/$HAP/stat"
echo "953 (nest rtsp) S 1 1 1 0 -1 0 0 0 0 0 200 100 0 0 20 0 1" > "$PROOT/953/stat"
echo "$SUP (trial-sup) S 1 1 1 0 -1 0 0 0 0 0 2 3 2 3 20 0 1" > "$PROOT/$SUP/stat"
sleep 2
kill -TERM "$SUP" 2>/dev/null || true
wait "$SUP" || true
grep -q "dt=5s cpu=75% (usr=30% sys=25% irq=5% sirq=15%) proc(hap=20% rtsp=30% sup=2%) irqs=500/s hap_rss=1704kB rtsp_rss=2150kB" "$LOG" || { cat "$LOG"; exit 1; }
[ ! -e "$TDIR" ]
rm -rf "$PROOT" "$LOG"
echo "[PASS] 10. Per-process CPU attribution (usr/sys/irq/sirq, hap/rtsp/sup, irqs/s, dt)"

# ---- Test 11: Optional RAM-only TRIAL_STATE_DIR reuse & flash-path rejection ----
prep_real_trial /tmp/t11
rm -rf /tmp/t11/state
mkdir -p /tmp/t11-shared-state
echo "paired-token" > /tmp/t11-shared-state/state
sleep 60 & P_RTSP=$!
sleep 60 & P_ONVIF=$!

# Must reject non-/tmp/ state dir (flash safety)
set +e
TRIAL_DIR=/tmp/t11 TRIAL_STATE_DIR=/mnt/dropcam/state TRIAL_MAX_SECONDS=2 TRIAL_SAMPLE_INTERVAL=1 \
    /n/trial-supervisor.sh 127.0.0.1 "$P_RTSP" "$P_ONVIF" "" > /tmp/t11-bad.log 2>&1
RC_BAD=$?
set -e
[ "$RC_BAD" -ne 0 ]
grep -q "unsafe-state-dir" /tmp/t11-bad.log

# Re-stage /tmp/t11 (previous fail-closed exit cleaned it) and run with valid /tmp shared state
prep_real_trial /tmp/t11
rm -rf /tmp/t11/state
TRIAL_DIR=/tmp/t11 TRIAL_STATE_DIR=/tmp/t11-shared-state TRIAL_ENROLL=0 TRIAL_MAX_SECONDS=2 TRIAL_SAMPLE_INTERVAL=1 \
    /n/trial-supervisor.sh 127.0.0.1 "$P_RTSP" "$P_ONVIF" "" > /tmp/t11-ok.log 2>&1
grep -q "enroll=0" /tmp/t11-ok.log
grep -q "cleanup reason=timeout-2s" /tmp/t11-ok.log
[ ! -e /tmp/t11 ]
[ -f /tmp/t11-shared-state/state ]
kill "$P_RTSP" "$P_ONVIF" 2>/dev/null || true
rm -rf /tmp/t11-shared-state /tmp/t11-bad.log /tmp/t11-ok.log
echo "[PASS] 11. Reusable RAM-only TRIAL_STATE_DIR (/tmp only, flash rejected, enroll=0)"
for mode in burst-full burst-half; do
    prep_real_trial /tmp/t12
    TRIAL_DIR=/tmp/t12 TRIAL_ENROLL=0 TRIAL_TALK_MODE="$mode" TRIAL_RTSP_1080P=1 TRIAL_MAX_SECONDS=3 TRIAL_SAMPLE_INTERVAL=1 \
        /n/trial-supervisor.sh 127.0.0.1 "$$" "$$" "" >/tmp/t12.out 2>&1 &
    sup=$!
    sleep 1
    hap=$(awk -F= "/launched HAP_PID=/{print \$2}" /tmp/t12.out)
    args=$(tr "\000" " " <"/proc/$hap/cmdline")
    flags="--burst-talk"
    if [ "$mode" = burst-half ]; then flags="$flags --half-duplex-talk"; fi
    [ "$args" = "/tmp/t12/nest-hap-cam /tmp/t12/state 127.0.0.1 $flags --rtsp-1080p --rtsp /tmp/t12/local.conf " ]
    wait "$sup"
    [ ! -e /tmp/t12 ]
done
prep_real_trial /tmp/t12
if TRIAL_DIR=/tmp/t12 TRIAL_TALK_MODE="bad --enroll" /n/trial-supervisor.sh 127.0.0.1 "$$" "$$" "" >/tmp/t12.out 2>&1; then exit 1; fi
grep -q "invalid-talk-mode" /tmp/t12.out
echo "[PASS] 12. Burst modes use fixed arguments, invalid mode rejected"
echo "ALL 13 SUPERVISOR FUNCTIONAL TESTS PASSED"
'
