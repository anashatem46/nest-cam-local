#!/usr/bin/env bash
# Run full ARMv6 soft-float runtime validation under qemu-arm -cpu arm1176 in an
# isolated network-none Docker container (no LAN/camera/DVR access).
set -euo pipefail

HOMEKIT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="nest-qemu-arm1176:alpine"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    docker build -t "$IMAGE" - <<'EOF'
FROM alpine:latest
RUN apk add --no-cache qemu-arm nodejs
EOF
fi

docker run --rm --network none -v "$HOMEKIT_DIR:/work:ro" "$IMAGE" sh -c '
set -e
if [ -x /work/build/native/arm/test-entropy ]; then
    echo "=== 0. ARM1176 QEMU: test-entropy ==="
    qemu-arm -cpu arm1176 /work/build/native/arm/test-entropy
fi
echo "=== 1. ARM1176 QEMU: test.js (nest-hap) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap node /work/native/test.js
echo "=== 2. ARM1176 QEMU: test-camera.js (nest-hap-cam synthetic) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-camera.js
echo "=== 3. ARM1176 QEMU: test-rtsp-ingest.js (nest-hap-cam RTSP + PCMU->Opus + Motion) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-rtsp-ingest.js
echo "=== 4. ARM1176 QEMU: test-snapshot.js (nest-hap-cam live non-blocking >32 KiB JPEG + fail-closed) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-snapshot.js
echo "=== 5. ARM1176 QEMU: test-seed-lifecycle.js (host seed-file, drbg.seed rotation, negative/tamper checks) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-seed-lifecycle.js
echo "=== 6. ARM1176 QEMU: test-talkback.js (Speaker 0x113, SRTP AES-128/256 Opus->PCMU, RTSP track3) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-talkback.js
echo "=== 7. ARM1176 QEMU: test-motion-e2e.js (Native HomeKit MotionSensor, EVENT push, IR/cooldown/restart) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-motion-e2e.js
echo "=== 8. ARM1176 QEMU: test-dvr-coexistence.js (DVR + HomeKit coexistence & resource guard) ==="
NEST_MEASURE=1 NEST_RUNNER="qemu-arm -cpu arm1176" NEST_BIN=/work/build/native/arm/nest-hap-cam node /work/native/test-dvr-coexistence.js
'
