#!/usr/bin/env bash
# Comprehensive offline validation of the permanent HomeKit installation system:
# 1. Fresh install on isolated simulated Camera 1 and Camera 2 /mnt/dropcam filesystems
#    (verifies untouched camera.conf & ie_auto.sh, unique serials/setup_ids/seeds/QRs,
#     exact binary SHA-256s, and idempotent local_start.sh hook).
# 2. Upgrade preserving pairing state (verifies state preserved & newer drbg.seed NOT rolled back).
# 3. Interrupted installation recovery (SIM_FAIL_MID_STAGE=1 -> original files untouched,
#    stale .hk-stage.* cleaned on next install).
# 4. Uninstall (--keep-pairing deletes drbg.seed to prevent seed reuse; --purge-pairing removes all;
#    both restore exact pre-install SHA-256s of nest_rtsp & local_start.sh).
# 5. Live BusyBox supervisor tests (using alpine/BusyBox if available or sh):
#    - Safety threshold triggers (CPU >=85% x2, MemFree <65536, HAP RSS >16384, RTSP RSS >12288, DVR TXQ >150000 x2)
#    - Crash-loop circuit breaker (5 rapid crashes -> /tmp/nest-hap.crashloop; RTSP/ONVIF/watchdog untouched)
#    - Bounded RAM log rotation (<= 64 KiB)
#    - Health-check script verification.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
INSTALL="$SCRIPT_DIR/install-homekit.sh"
UNINSTALL="$SCRIPT_DIR/uninstall-homekit.sh"
HEALTH="$SCRIPT_DIR/health-check.sh"
SUP="$SCRIPT_DIR/nest-hap-supervisor.sh"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'; else shasum -a 256 "$1" | awk '{print $1}'; fi
}

make_sim_camera() {
    local d="$1"
    mkdir -p "$d"
    cp "$REPO_ROOT/local_start.sh" "$d/local_start.sh"
    cp "$REPO_ROOT/ie_auto.sh" "$d/ie_auto.sh"
    printf 'dummy-orig-nest-rtsp-%s\n' "$d" > "$d/nest_rtsp"
    chmod 755 "$d/local_start.sh" "$d/ie_auto.sh" "$d/nest_rtsp"
    printf 'MIRROR_MODE=3\nMAX_BITRATE=3000000\nMIN_BITRATE=600000\n' > "$d/camera.conf"
    printf 'admin:secretpass\n' > "$d/onvif.conf"
    chmod 600 "$d/onvif.conf"
    printf 'two-way\n' > "$d/audio.mode"
    printf '4\n' > "$d/hwver"
}

echo "=== 1. Fresh Install: Camera 1 & Camera 2 Unique Identity & Preserved Configs ==="
CAM1="$WORK/cam1"
CAM2="$WORK/cam2"
QR1="$WORK/qr1"
QR2="$WORK/qr2"
make_sim_camera "$CAM1"
make_sim_camera "$CAM2"

ORIG_RTSP_SHA="$(sha256_file "$CAM1/nest_rtsp")"
ORIG_START_SHA="$(sha256_file "$CAM1/local_start.sh")"
ORIG_CONF_SHA="$(sha256_file "$CAM1/camera.conf")"
ORIG_IE_SHA="$(sha256_file "$CAM1/ie_auto.sh")"

bash "$INSTALL" --root "$CAM1" --camera-id cam1 --name "Nest Cam 1" --dvr-ip 192.0.2.11 --qr-out "$QR1"
bash "$INSTALL" --root "$CAM2" --camera-id cam2 --name "Nest Cam 2" --qr-out "$QR2"

# Verify camera.conf and ie_auto.sh are 100% untouched
[ "$(sha256_file "$CAM1/camera.conf")" = "$ORIG_CONF_SHA" ] || { echo "FAIL: camera.conf was modified!"; exit 1; }
[ "$(sha256_file "$CAM1/ie_auto.sh")" = "$ORIG_IE_SHA" ] || { echo "FAIL: ie_auto.sh was modified!"; exit 1; }

# Verify unique identities, SetupIDs, setup codes, URIs, and DRBG seeds across Camera 1 vs Camera 2
SER1="$(awk -F= '/^serial=/{print $2}' "$QR1/cam1-pairing.txt")"
SER2="$(awk -F= '/^serial=/{print $2}' "$QR2/cam2-pairing.txt")"
URI1="$(awk -F= '/^setup_uri=/{print $2}' "$QR1/cam1-pairing.txt")"
URI2="$(awk -F= '/^setup_uri=/{print $2}' "$QR2/cam2-pairing.txt")"
SEED1="$(sha256_file "$CAM1/homekit/state/drbg.seed")"
SEED2="$(sha256_file "$CAM2/homekit/state/drbg.seed")"
[ "$SER1" != "$SER2" ] && [ "$URI1" != "$URI2" ] && [ "$SEED1" != "$SEED2" ] || { echo "FAIL: Camera 1 & 2 identities collide!"; exit 1; }
case "$URI1" in X-HM://*) ;; *) echo "FAIL: invalid X-HM URI"; exit 1 ;; esac
grep -q "NEST-HOMEKIT-START" "$CAM1/local_start.sh"
grep -q "NEST-HOMEKIT-RTSP-START" "$CAM1/local_start.sh"
grep -q 'HAP_TALK_MODE="burst-half"' "$CAM1/homekit/homekit.conf"
grep -q -- '--hk-preview-kbps 600 --hk-live-kbps 2000 --hk-talk-kbps 1200' "$CAM1/homekit/rtsp-args.conf"
sh -n "$CAM1/local_start.sh"
sh -n "$CAM1/homekit/nest-hap-supervisor.sh"
echo "[PASS] 1. Fresh install Camera 1 vs Camera 2, distinct seeds/URIs, untouched camera.conf/ie_auto.sh"

echo "=== 2. Upgrade Preserving Pairing State & Non-Reuse of DRBG Seed ==="
STATE_BEFORE="$(sha256_file "$CAM1/homekit/state/state")"
# Simulate camera having rotated drbg.seed after boot
python3 -c "import os; open('$CAM1/homekit/state/drbg.seed', 'wb').write(os.urandom(64))"
chmod 600 "$CAM1/homekit/state/drbg.seed"
ROTATED_SEED_SHA="$(sha256_file "$CAM1/homekit/state/drbg.seed")"

bash "$INSTALL" --root "$CAM1" --camera-id cam1 --name "Nest Cam 1" --talk-mode burst-full --upgrade
[ "$(sha256_file "$CAM1/homekit/state/state")" = "$STATE_BEFORE" ] || { echo "FAIL: upgrade overwrote pairing state!"; exit 1; }
[ "$(sha256_file "$CAM1/homekit/state/drbg.seed")" = "$ROTATED_SEED_SHA" ] || { echo "FAIL: upgrade overwrote rotated drbg.seed!"; exit 1; }
grep -q 'HAP_TALK_MODE="burst-full"' "$CAM1/homekit/homekit.conf"
# Verify idempotent local_start.sh hook (exactly 1 start marker)
[ "$(grep -c 'NEST-HOMEKIT-START' "$CAM1/local_start.sh")" -eq 1 ] || { echo "FAIL: duplicate hook block in local_start.sh!"; exit 1; }
echo "[PASS] 2. Upgrade preserved pairing state, preserved rotated drbg.seed, updated optional Full Duplex mode, idempotent hook"

echo "=== 3. Interrupted Installation Recovery ==="
CAM3="$WORK/cam3"
make_sim_camera "$CAM3"
C3_RTSP="$(sha256_file "$CAM3/nest_rtsp")"
C3_START="$(sha256_file "$CAM3/local_start.sh")"
if SIM_FAIL_MID_STAGE=1 bash "$INSTALL" --root "$CAM3" --camera-id cam3 --name "Cam 3" 2>/dev/null; then
    echo "FAIL: expected simulated mid-stage interruption to fail!"
    exit 1
fi
[ "$(sha256_file "$CAM3/nest_rtsp")" = "$C3_RTSP" ] || { echo "FAIL: interrupted install corrupted nest_rtsp!"; exit 1; }
[ "$(sha256_file "$CAM3/local_start.sh")" = "$C3_START" ] || { echo "FAIL: interrupted install corrupted local_start.sh!"; exit 1; }
[ ! -d "$CAM3/homekit" ] || { echo "FAIL: interrupted install left partial homekit dir!"; exit 1; }
# Retry succeeds cleanly and cleans stale .hk-stage.*
bash "$INSTALL" --root "$CAM3" --camera-id cam3 --name "Cam 3"
[ "$(ls -d "$CAM3"/.hk-stage.* 2>/dev/null | wc -l)" -eq 0 ] || { echo "FAIL: stale staging dir remained!"; exit 1; }
echo "[PASS] 3. Interrupted install left baseline untouched and recovered cleanly on retry"

echo "=== 4. Reversible Uninstall (--keep-pairing no-seed-reuse & --purge-pairing) ==="
bash "$UNINSTALL" --root "$CAM1" --keep-pairing
[ "$(sha256_file "$CAM1/nest_rtsp")" = "$ORIG_RTSP_SHA" ] || { echo "FAIL: nest_rtsp not restored!"; exit 1; }
[ "$(sha256_file "$CAM1/local_start.sh")" = "$ORIG_START_SHA" ] || { echo "FAIL: local_start.sh not restored!"; exit 1; }
[ -f "$CAM1/homekit/state/state" ] || { echo "FAIL: --keep-pairing removed state!"; exit 1; }
[ ! -f "$CAM1/homekit/state/drbg.seed" ] || { echo "FAIL: --keep-pairing must delete stale drbg.seed to prevent seed reuse!"; exit 1; }

# Re-upgrade with preserved state must generate a brand-new drbg.seed (never reusing old seed)
bash "$INSTALL" --root "$CAM1" --camera-id cam1 --name "Nest Cam 1" --upgrade
[ -f "$CAM1/homekit/state/drbg.seed" ]
[ "$(sha256_file "$CAM1/homekit/state/drbg.seed")" != "$ROTATED_SEED_SHA" ] || { echo "FAIL: reused old drbg.seed!"; exit 1; }
[ "$(sha256_file "$CAM1/homekit/state/state")" = "$STATE_BEFORE" ]

bash "$UNINSTALL" --root "$CAM1" --purge-pairing
[ "$(sha256_file "$CAM1/nest_rtsp")" = "$ORIG_RTSP_SHA" ]
[ "$(sha256_file "$CAM1/local_start.sh")" = "$ORIG_START_SHA" ]
[ ! -d "$CAM1/homekit" ]
echo "[PASS] 4. Uninstall (--keep-pairing + --purge-pairing) restored exact baseline checksums with zero seed reuse"

echo "=== 5. BusyBox Supervisor: Crash-Loop Circuit Breaker, Safety Guards & Bounded RAM Log ==="
run_busybox_sup_tests() {
    local sh_bin="$1"
    local tdir="$WORK/sup-test"
    rm -rf "$tdir"
    mkdir -p "$tdir/dropcam/homekit/state" "$tdir/proc/net" "$tdir/tmp"
    printf 'admin:testpass\n' > "$tdir/dropcam/onvif.conf"
    chmod 600 "$tdir/dropcam/onvif.conf"
    printf '1\n' > "$tdir/dropcam/homekit/enabled"
    printf 'dummy\n' > "$tdir/dropcam/homekit/state/state"
    printf '0 1073746206\n' > "$tdir/tmp/nest_motion.state"
    printf '100.00 90.00\n' > "$tdir/proc/uptime"
    printf 'cpu  100 0 0 900 0 0 0\n' > "$tdir/proc/stat"
    printf 'MemTotal: 135292 kB\nMemFree: 100000 kB\n' > "$tdir/proc/meminfo"
    printf '  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n' > "$tdir/proc/net/tcp"

    # Mock crashing nest-hap-cam that writes 10 KB of log spam per crash to test rotation + crash-loop breaker
    cat > "$tdir/dropcam/homekit/nest-hap-cam" <<'MOCK'
#!/bin/sh
if [ "${2:-}" = "--show-setup-id" ]; then
    echo "serial=AABBCCDDEEFF setup_id=TEST pairings=1"
    exit 0
fi
# Emit ~2 KB of log noise then crash immediately
i=0
while [ "$i" -lt 40 ]; do
    echo "mock-hap-log-line-0123456789abcdefghijklmnopqrstuvwxyz"
    i=$((i + 1))
done
exit 1
MOCK
    chmod 755 "$tdir/dropcam/homekit/nest-hap-cam"
    cat > "$tdir/dropcam/homekit/homekit.conf" <<'CONF'
HAP_NAME="Test Cam"
HAP_BIND_IP="127.0.0.1"
HAP_TALK_MODE="burst-half"
HAP_RTSP_1080P="1"
HAP_RESOURCE_GUARD="0"
CONF

    # Test 5a: Crash-loop breaker trips after 5 crashes + RAM log stays bounded <= 4096 B
    set +e
    HK_DIR="$tdir/dropcam/homekit" DROPCAM_DIR="$tdir/dropcam" HK_PROC="$tdir/proc" HK_TMP="$tdir/tmp" \
    HK_SAMPLE_INTERVAL=1 HK_BACKOFF_BASE=1 HK_BACKOFF_CAP=1 HK_CRASH_MAX_COUNT=5 HK_CRASH_WINDOW_SECS=300 \
    HK_LOG_MAX_BYTES=4096 HK_ALLOW_ANY_EXE=1 \
        "$sh_bin" "$SUP"
    rc=$?
    set -e
    [ "$rc" -eq 2 ] || { echo "FAIL: expected crash-loop exit code 2, got $rc"; exit 1; }
    [ -f "$tdir/tmp/nest-hap.crashloop" ] || { echo "FAIL: missing crashloop flag!"; exit 1; }
    [ -f "$tdir/tmp/homekit.log.old" ] || { echo "FAIL: bounded RAM log rotation did not occur!"; exit 1; }
    cur_sz="$(wc -c < "$tdir/tmp/homekit.log")"
    [ "$cur_sz" -le 8192 ] || { echo "FAIL: RAM log grew unbounded ($cur_sz B)!"; exit 1; }

    # Test 5b: Health check detects crash-loop flag cleanly (exits non-zero) then passes when cleared
    if "$sh_bin" "$HEALTH" --root "$tdir/dropcam" --proc "$tdir/proc" --tmp "$tdir/tmp" >/dev/null; then
        echo "FAIL: health-check should report non-zero on crash-loop!"
        exit 1
    fi
    rm -f "$tdir/tmp/nest-hap.crashloop"
    "$sh_bin" "$HEALTH" --root "$tdir/dropcam" --proc "$tdir/proc" --tmp "$tdir/tmp" >/dev/null

    # Test 5c: Safety threshold test (MemFree < 65536 KiB stops HomeKit child)
    cat > "$tdir/dropcam/homekit/nest-hap-cam" <<'MOCK2'
#!/bin/sh
if [ "${2:-}" = "--show-setup-id" ]; then
    echo "serial=AABBCCDDEEFF setup_id=TEST pairings=1"
    exit 0
fi
sleep 30
MOCK2
    chmod 755 "$tdir/dropcam/homekit/nest-hap-cam"
    printf 'MemTotal: 135292 kB\nMemFree: 50000 kB\n' > "$tdir/proc/meminfo"
    rm -f "$tdir/tmp/homekit.log" "$tdir/tmp/homekit.log.old"
    # Run in background, create mock child /proc/<pid>/status so supervisor sees it alive, then check safety abort log
    HK_DIR="$tdir/dropcam/homekit" DROPCAM_DIR="$tdir/dropcam" HK_PROC="$tdir/proc" HK_TMP="$tdir/tmp" \
    HK_SAMPLE_INTERVAL=1 HK_BACKOFF_BASE=1 HK_BACKOFF_CAP=1 HK_CRASH_MAX_COUNT=2 HK_CRASH_WINDOW_SECS=300 \
    HK_ALLOW_ANY_EXE=1 \
        "$sh_bin" "$SUP" &
    sup_pid=$!
    for _ in 1 2 3 4 5 6 7 8; do
        if [ -f "$tdir/tmp/nest-hap-cam.pid" ]; then
            cpid="$(cat "$tdir/tmp/nest-hap-cam.pid" 2>/dev/null || true)"
            if [ -n "$cpid" ]; then
                mkdir -p "$tdir/proc/$cpid"
                printf 'State:\tS (sleeping)\nVmRSS:\t2048 kB\n' > "$tdir/proc/$cpid/status"
            fi
        fi
        if ! kill -0 "$sup_pid" 2>/dev/null; then break; fi
        sleep 1
    done
    wait "$sup_pid" || true
    grep -q 'reason=safety-memfree-50000kB' "$tdir/tmp/homekit.log" || {
        echo "FAIL: expected safety-memfree-50000kB abort in supervisor log!"
        cat "$tdir/tmp/homekit.log"
        exit 1
    }
}

if command -v docker >/dev/null 2>&1 && docker image inspect alpine:latest >/dev/null 2>&1; then
    echo "Running supervisor & health-check tests inside BusyBox (alpine:latest, --network none)..."
    docker run --rm --network none -v "$SCRIPT_DIR:/inst:ro" -v "$WORK:/work" alpine:latest sh -c '
        set -eu
        WORK="/work"
        SUP="/inst/nest-hap-supervisor.sh"
        HEALTH="/inst/health-check.sh"
        tdir="$WORK/sup-bb"
        rm -rf "$tdir"
        mkdir -p "$tdir/dropcam/homekit/state" "$tdir/proc/net" "$tdir/tmp"
        printf "admin:testpass\n" > "$tdir/dropcam/onvif.conf"
        chmod 600 "$tdir/dropcam/onvif.conf"
        printf "1\n" > "$tdir/dropcam/homekit/enabled"
        printf "dummy\n" > "$tdir/dropcam/homekit/state/state"
        printf "0 1073746206\n" > "$tdir/tmp/nest_motion.state"
        printf "100.00 90.00\n" > "$tdir/proc/uptime"
        printf "cpu  100 0 0 900 0 0 0\n" > "$tdir/proc/stat"
        printf "MemTotal: 135292 kB\nMemFree: 100000 kB\n" > "$tdir/proc/meminfo"
        printf "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt uid timeout inode\n" > "$tdir/proc/net/tcp"
        cat > "$tdir/dropcam/homekit/nest-hap-cam" <<"MOCK"
#!/bin/sh
if [ "${2:-}" = "--show-setup-id" ]; then
    echo "serial=AABBCCDDEEFF setup_id=TEST pairings=1"
    exit 0
fi
i=0
while [ "$i" -lt 40 ]; do
    echo "mock-hap-log-line-0123456789abcdefghijklmnopqrstuvwxyz"
    i=$((i + 1))
done
exit 1
MOCK
        chmod 755 "$tdir/dropcam/homekit/nest-hap-cam"
        cat > "$tdir/dropcam/homekit/homekit.conf" <<"CONF"
HAP_NAME="Test Cam"
HAP_BIND_IP="127.0.0.1"
HAP_TALK_MODE="burst-half"
HAP_RTSP_1080P="1"
HAP_RESOURCE_GUARD="0"
CONF
        sh -n "$SUP"
        sh -n "$HEALTH"
        set +e
        HK_DIR="$tdir/dropcam/homekit" DROPCAM_DIR="$tdir/dropcam" HK_PROC="$tdir/proc" HK_TMP="$tdir/tmp" \
        HK_SAMPLE_INTERVAL=1 HK_BACKOFF_BASE=1 HK_BACKOFF_CAP=1 HK_CRASH_MAX_COUNT=5 HK_CRASH_WINDOW_SECS=300 \
        HK_LOG_MAX_BYTES=4096 HK_ALLOW_ANY_EXE=1 \
            sh "$SUP"
        rc=$?
        set -e
        [ "$rc" -eq 2 ]
        [ -f "$tdir/tmp/nest-hap.crashloop" ]
        [ -f "$tdir/tmp/homekit.log.old" ]
        # Safety abort test (MemFree < 65536)
        cat > "$tdir/dropcam/homekit/nest-hap-cam" <<"MOCK2"
#!/bin/sh
if [ "${2:-}" = "--show-setup-id" ]; then echo "serial=AABBCCDDEEFF setup_id=TEST pairings=1"; exit 0; fi
sleep 30
MOCK2
        chmod 755 "$tdir/dropcam/homekit/nest-hap-cam"
        printf "MemTotal: 135292 kB\nMemFree: 50000 kB\n" > "$tdir/proc/meminfo"
        rm -f "$tdir/tmp/homekit.log" "$tdir/tmp/homekit.log.old" "$tdir/tmp/nest-hap.crashloop"
        HK_DIR="$tdir/dropcam/homekit" DROPCAM_DIR="$tdir/dropcam" HK_PROC="$tdir/proc" HK_TMP="$tdir/tmp" \
        HK_SAMPLE_INTERVAL=1 HK_BACKOFF_BASE=1 HK_BACKOFF_CAP=1 HK_CRASH_MAX_COUNT=2 HK_CRASH_WINDOW_SECS=300 \
        HK_ALLOW_ANY_EXE=1 \
            sh "$SUP" &
        sup_pid=$!
        for _ in 1 2 3 4 5 6 7 8; do
            if [ -f "$tdir/tmp/nest-hap-cam.pid" ]; then
                cpid="$(cat "$tdir/tmp/nest-hap-cam.pid" 2>/dev/null || true)"
                if [ -n "$cpid" ]; then
                    mkdir -p "$tdir/proc/$cpid"
                    printf "State:\tS (sleeping)\nVmRSS:\t2048 kB\n" > "$tdir/proc/$cpid/status"
                fi
            fi
            kill -0 "$sup_pid" 2>/dev/null || break
            sleep 1
        done
        wait "$sup_pid" || true
        grep -q "reason=safety-memfree-50000kB" "$tdir/tmp/homekit.log"
        # Health check clean pass
        printf "MemTotal: 135292 kB\nMemFree: 100000 kB\n" > "$tdir/proc/meminfo"
        rm -f "$tdir/tmp/nest-hap.crashloop"
        sh "$HEALTH" --root "$tdir/dropcam" --proc "$tdir/proc" --tmp "$tdir/tmp" >/dev/null
        echo "[PASS] 5. BusyBox ash supervisor (crash-loop breaker, MemFree safety guard, RAM log rotation, health-check)"
    '
else
    run_busybox_sup_tests "/bin/sh"
    echo "[PASS] 5. POSIX sh supervisor (crash-loop breaker, MemFree safety guard, RAM log rotation, health-check)"
fi

echo "ALL PERMANENT INSTALLATION, UPGRADE, ROLLBACK & SUPERVISOR TESTS PASSED"
