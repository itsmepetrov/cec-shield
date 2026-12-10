# Makefile for cec-shield (standalone zero-Python C daemon for LG webOS Realtek RTD TVs)
#
# Portable builds for ANY LG webOS TV:
#   make TARGET=armv7-musl      # Universal static ARMv7 binary (webOS 3.5..24, armel/armhf) via zig cc / musl-gcc
#   make TARGET=aarch64-musl    # Universal static AArch64 binary (64-bit webOS) via zig cc / musl-gcc
#   make CC=arm-linux-gnueabi-gcc LDFLAGS="-lpthread -lrt"   # Standard cross-GCC / webOS SDK
#   make TARGET=tvlibs TV_LIBS=/path/to/tvlibs ARM_INC=/path/to/arm-include OUT=./cec-shield

SRCS := \
	src/main.c \
	src/supervisor.c \
	src/log.c \
	src/json.c \
	src/config.c \
	src/platform_rtk.c \
	src/webos_route.c \
	src/cec_engine.c \
	src/ext_backend.c

CFLAGS_COMMON := -std=c11 -O2 -Wall -Wextra -Werror -fno-stack-protector
OUT ?= cec-shield
TARGET ?= native

.PHONY: all clean test armv7-musl aarch64-musl tvlibs

all: $(TARGET)

native:
	$(CC) $(CFLAGS_COMMON) $(CFLAGS) $(SRCS) -o $(OUT) -lpthread -lrt $(LDFLAGS)

armv7-musl:
	@if command -v zig >/dev/null 2>&1; then \
		zig cc -target arm-linux-musleabi -mcpu=generic+v7a -static -s $(CFLAGS_COMMON) $(SRCS) -o $(OUT); \
	elif command -v arm-linux-musleabi-gcc >/dev/null 2>&1; then \
		arm-linux-musleabi-gcc -march=armv7-a -mfloat-abi=soft -static -s $(CFLAGS_COMMON) $(SRCS) -o $(OUT); \
	else \
		echo "Need 'zig' (zig cc) or 'arm-linux-musleabi-gcc' (or Docker: alpine/zig)" >&2; exit 1; \
	fi

aarch64-musl:
	@if command -v zig >/dev/null 2>&1; then \
		zig cc -target aarch64-linux-musl -static -s $(CFLAGS_COMMON) $(SRCS) -o $(OUT); \
	elif command -v aarch64-linux-musl-gcc >/dev/null 2>&1; then \
		aarch64-linux-musl-gcc -static -s $(CFLAGS_COMMON) $(SRCS) -o $(OUT); \
	else \
		echo "Need 'zig' (zig cc) or 'aarch64-linux-musl-gcc'" >&2; exit 1; \
	fi

tvlibs:
	@test -n "$(TV_LIBS)" && test -n "$(ARM_INC)" || { echo "Usage: make TARGET=tvlibs TV_LIBS=... ARM_INC=... [OUT=cec-shield]" >&2; exit 2; }
	./build.sh "$(TV_LIBS)" "$(ARM_INC)" "$(OUT)"

test:
	$(CC) $(CFLAGS_COMMON) -Isrc tests/test_supervisor.c src/supervisor.c -o /tmp/test_cec_shield_supervisor
	/tmp/test_cec_shield_supervisor
	rm -f /tmp/test_cec_shield_supervisor

clean:
	rm -f cec-shield cec-shield-armv7 cec-shield-aarch64
