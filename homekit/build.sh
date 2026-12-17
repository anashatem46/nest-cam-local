#!/bin/sh
set -eu
cd "$(dirname "$0")"
mkdir -p build
flags="-std=gnu99 -Wall -Wextra -Werror -Oz"
clang $flags replay.c media/relay.c -o build/replay
lld=${LLD:-/usr/local/Cellar/llvm/17.0.6_1/bin/ld.lld}
readelf=${READELF:-/usr/local/opt/llvm/bin/llvm-readelf}
for unit in replay media/relay; do
  clang $flags -target arm-linux-gnueabi -march=armv6 -marm -mfloat-abi=soft -ffreestanding -fno-stack-protector -fomit-frame-pointer -c "$unit.c" -o "build/${unit##*/}.o"
done
DYLD_LIBRARY_PATH="${Z3_LIB_DIR:-/usr/local/Cellar/z3/4.12.6/lib}${DYLD_LIBRARY_PATH:+:$DYLD_LIBRARY_PATH}" "$lld" -static -s -z noexecstack --gc-sections -e _start -o build/replay.arm build/replay.o build/relay.o
"$readelf" -hAl build/replay.arm >build/elf.txt
grep -E 'Machine:|Flags:|CPU_arch|ARM v6|Description: v6|GNU_STACK' build/elf.txt
grep -Eq '0x5000200' build/elf.txt
if grep -Eq 'INTERP|DYNAMIC' build/elf.txt; then exit 1; fi
wc -c build/replay.arm
shasum -a 256 build/replay.arm
