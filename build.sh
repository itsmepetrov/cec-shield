#!/bin/sh
# Cross-compile standalone zero-Python cec-shield binary for LG webOS (Realtek RTD).
#
# Modes:
#   1) Universal static ARMv7 (works on ALL 32-bit LG webOS 3.5..24, no tvlibs needed):
#        ./build.sh --static-armv7 [OUTPUT_BIN]
#   2) Universal static AArch64 (64-bit LG webOS):
#        ./build.sh --static-aarch64 [OUTPUT_BIN]
#   3) Direct clang + rust-lld against TV glibc libs (no Zig/Docker/GCC needed on macOS):
#        ./build.sh TV_LIBS_DIR ARM_INCLUDE_DIR OUTPUT_BIN
set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
SRCS="
$DIR/src/main.c
$DIR/src/supervisor.c
$DIR/src/log.c
$DIR/src/json.c
$DIR/src/config.c
$DIR/src/platform_rtk.c
$DIR/src/webos_route.c
$DIR/src/cec_engine.c
$DIR/src/ext_backend.c
"

case "${1:-}" in
    --static-armv7)
        out="${2:-$DIR/cec-shield-armv7}"
        if command -v zig >/dev/null 2>&1; then
            exec zig cc -target arm-linux-musleabi -mcpu=generic+v7a -static -s \
                -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector $SRCS -o "$out"
        elif command -v arm-linux-musleabi-gcc >/dev/null 2>&1; then
            exec arm-linux-musleabi-gcc -march=armv7-a -mfloat-abi=soft -static -s \
                -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector $SRCS -o "$out"
        else
            echo "error: install zig or arm-linux-musleabi-gcc for static musl builds" >&2
            exit 1
        fi
        ;;
    --static-aarch64)
        out="${2:-$DIR/cec-shield-aarch64}"
        if command -v zig >/dev/null 2>&1; then
            exec zig cc -target aarch64-linux-musl -static -s \
                -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector $SRCS -o "$out"
        elif command -v aarch64-linux-musl-gcc >/dev/null 2>&1; then
            exec aarch64-linux-musl-gcc -static -s \
                -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector $SRCS -o "$out"
        else
            echo "error: install zig or aarch64-linux-musl-gcc for static musl builds" >&2
            exit 1
        fi
        ;;
esac

test "$#" -eq 3 || {
    echo "usage: $0 --static-armv7 [OUT] | --static-aarch64 [OUT] | TV_LIBS_DIR ARM_INCLUDE_DIR OUTPUT_BIN" >&2
    exit 2
}

TV_LIBS="$1"
ARM_INC="$2"
OUT="$3"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

linker="${LLD:-}"
if [ -z "$linker" ]; then
    if command -v ld.lld >/dev/null 2>&1; then
        linker=ld.lld
    else
        triple="$(rustc -vV | sed -n 's/^host: //p')"
        linker="$(rustc --print sysroot)/lib/rustlib/$triple/bin/rust-lld"
    fi
fi

builtins="$("${CC:-clang}" -print-resource-dir)/include"
CC_FLAGS="--target=armv7-linux-gnueabi -mfloat-abi=soft -march=armv7-a -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector -nostdinc -isystem $builtins -isystem $ARM_INC"

objs=""
for f in $SRCS; do
    base="$(basename "$f" .c)"
    "${CC:-clang}" $CC_FLAGS -c "$f" -o "$tmp/$base.o"
    objs="$objs $tmp/$base.o"
done

"${CC:-clang}" --target=armv7-linux-gnueabi -mfloat-abi=soft -march=armv7-a \
    -c "$DIR/src/crt_arm_min.S" -o "$tmp/crt_arm_min.o"
objs="$tmp/crt_arm_min.o $objs"

"$linker" -flavor gnu -e _start \
    --dynamic-linker /lib/ld-linux.so.3 \
    --hash-style=both -z max-page-size=4096 -z defs --no-as-needed \
    $objs "$TV_LIBS/libpthread.so.0" "$TV_LIBS/librt.so.1" "$TV_LIBS/libc.so.6" \
    -o "$OUT"
