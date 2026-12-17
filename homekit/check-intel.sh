#!/bin/sh
# Workstation dependencies only. The camera target remains soft-float ARMv6.
set -eu
cd "$(dirname "$0")"
test "$(uname -s)" = Darwin && test "$(uname -m)" = x86_64 || {
  echo 'Expected an Intel macOS x86_64 workstation' >&2
  exit 1
}
ff=$(node -p "require('./camera').ff")
go2rtc="${GO2RTC_BIN:-/usr/local/bin/go2rtc}"
for binary in "$(command -v node)" "$(command -v python3)" "$(command -v clang)" \
  "${LLD:-/usr/local/Cellar/llvm/17.0.6_1/bin/ld.lld}" \
  "${READELF:-/usr/local/opt/llvm/bin/llvm-readelf}" \
  "$go2rtc" "$ff/ffmpeg" "$ff/ffprobe"; do
  [ -e "$binary" ] && /usr/bin/lipo "$binary" -verify_arch x86_64
done
if [ -n "${Z3_LIB:-}" ] && [ -e "$Z3_LIB" ]; then
  /usr/bin/lipo "$Z3_LIB" -verify_arch x86_64
fi
node -e 'if(process.arch!=="x64") process.exit(1); console.log("Node",process.version,process.arch)'
"$go2rtc" -v
for tool in ffmpeg ffprobe; do
  version=$(DYLD_LIBRARY_PATH="${NEST_FFMPEG_LIB_DIR:-$ff}" "$ff/$tool" -version)
  printf '%s\n' "$version" | head -1
done
echo 'PASS Intel macOS host tools and FFmpeg libraries'
