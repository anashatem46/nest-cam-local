#!/bin/sh
set -eu
cd "$(dirname "$0")"
if [ -n "${NEST_FFMPEG_LIB_DIR:-}" ]; then
  export DYLD_LIBRARY_PATH="$NEST_FFMPEG_LIB_DIR${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}"
fi
if [ -n "${NEST_FFMPEG_DIR:-}" ]; then
  export PATH="$NEST_FFMPEG_DIR:$PATH"
fi
sh build.sh
node check.js
node startup.test.js
sh media/check.sh
python3 -B media/check-talkback.py
python3 -B events/check.py
python3 media/decode.py
if command -v qemu-arm >/dev/null; then
  REPLAY="qemu-arm -cpu arm1176 build/replay.arm" python3 media/decode.py
else
  echo "SKIP ARM execution (no qemu-arm)"
fi
python3 bench.py
