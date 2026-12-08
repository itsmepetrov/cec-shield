#!/bin/sh
# One-command installer for cec-shield on rooted LG webOS TVs (webosbrew).
# Usage:
#   curl -fsSL https://raw.githubusercontent.com/itsmepetrov/cec-shield/main/install.sh | sh
#   CEC_SHIELD_VERSION=v1.0.0 curl -fsSL ... | sh
set -eu

REPO="itsmepetrov/cec-shield"
INSTALL_DIR="/var/lib/webosbrew/cec-shield"
INIT_DIR="/var/lib/webosbrew/init.d"
INIT_HOOK="$INIT_DIR/67-cec-shield"
BIN_PATH="$INSTALL_DIR/cec-shield"

ARCH="$(uname -m)"
case "$ARCH" in
    armv7*|armv6*|arm*) ASSET="cec-shield-armv7" ;;
    aarch64|arm64)      ASSET="cec-shield-aarch64" ;;
    *)
        echo "Error: unsupported architecture '$ARCH' (expected armv7l or aarch64)" >&2
        exit 1
        ;;
esac

if [ -n "${CEC_SHIELD_VERSION:-}" ]; then
    BASE_URL="https://github.com/$REPO/releases/download/$CEC_SHIELD_VERSION"
    HOOK_URL="https://raw.githubusercontent.com/$REPO/$CEC_SHIELD_VERSION/init.d/67-cec-shield"
else
    BASE_URL="https://github.com/$REPO/releases/latest/download"
    HOOK_URL="https://raw.githubusercontent.com/$REPO/main/init.d/67-cec-shield"
fi

echo "==> Detected arch: $ARCH (downloading $ASSET)"
mkdir -p "$INSTALL_DIR" "$INIT_DIR"

if [ -x "$INIT_HOOK" ]; then
    "$INIT_HOOK" stop || true
fi

TMP_BIN="$INSTALL_DIR/.cec-shield.tmp"
curl -fsSL "$BASE_URL/$ASSET" -o "$TMP_BIN"
chmod 755 "$TMP_BIN"

echo "==> Checking TV hardware compatibility..."
if ! "$TMP_BIN" --check; then
    rm -f "$TMP_BIN"
    echo "Error: this TV does not appear to have a compatible Realtek rtk-cec controller." >&2
    exit 2
fi

mv "$TMP_BIN" "$BIN_PATH"
curl -fsSL "$HOOK_URL" -o "$INIT_HOOK"
chmod 755 "$INIT_HOOK"

echo "==> Starting cec-shield..."
"$INIT_HOOK" start
sleep 2
"$INIT_HOOK" status
echo "==> Done! Logs: /run/cec-shield/events.log"
