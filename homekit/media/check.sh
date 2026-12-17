#!/bin/sh
set -eu
cd "$(dirname "$0")"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang -std=c99 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined relay.c test.c -o "$tmp/check"
"$tmp/check"
clang -std=c99 -Wall -Wextra -Werror -target arm-linux-gnueabi -march=armv6 -mfloat-abi=soft -ffreestanding -Oz -c relay.c -o "$tmp/relay.o"
file "$tmp/relay.o"
wc -c "$tmp/relay.o"
clang -std=c99 -Wall -Wextra -Werror -O1 -fsanitize=address,undefined session.c lifecycle.c -o "$tmp/lifecycle"
"$tmp/lifecycle"
clang -std=c99 -Wall -Wextra -Werror -target arm-linux-gnueabi -march=armv6 -mfloat-abi=soft -ffreestanding -Oz -c session.c -o "$tmp/session.o"
file "$tmp/session.o"
clang -std=c99 -Wall -Wextra -Werror -target arm-linux-gnueabi -march=armv6 -mfloat-abi=soft -ffreestanding -Oz -c talkback.c -o "$tmp/talkback.o"
file "$tmp/talkback.o"
