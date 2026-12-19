#!/bin/sh
# Download the official Firecracker release binary for this host arch and
# install it to ~/.local/bin/firecracker (NanoVM searches there even when
# ~/.local/bin is not on your PATH).
#
# Usage: scripts/install-firecracker.sh [version]   (default: v1.12.1)
set -eu

VER=${1:-v1.12.1}
ARCH=$(uname -m)
case "$ARCH" in
  x86_64|aarch64) ;;
  *) echo "error: unsupported arch '$ARCH' (Firecracker publishes x86_64/aarch64)" >&2; exit 1 ;;
esac

if ! command -v curl >/dev/null && ! command -v wget >/dev/null; then
  echo "error: need curl or wget to download Firecracker" >&2; exit 1
fi

URL="https://github.com/firecracker-microvm/firecracker/releases/download/${VER}/firecracker-${VER}-${ARCH}.tgz"
DEST="$HOME/.local/bin/firecracker"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM

echo ">> downloading Firecracker $VER ($ARCH) from $URL"
if command -v curl >/dev/null; then
  curl -fsSL -o "$WORK/fc.tgz" "$URL"
else
  wget -q -O "$WORK/fc.tgz" "$URL"
fi
tar -xzf "$WORK/fc.tgz" -C "$WORK"
BIN=$(find "$WORK" -maxdepth 2 -name "firecracker-${VER}-${ARCH}" -type f | head -1)
[ -n "$BIN" ] || { echo "error: firecracker binary not found in tarball" >&2; exit 1; }

mkdir -p "$HOME/.local/bin"
install -m 0755 "$BIN" "$DEST" 2>/dev/null || { cp "$BIN" "$DEST" && chmod 0755 "$DEST"; }
echo ">> installed: $DEST"
"$DEST" --version 2>/dev/null | head -1 || true
echo ">> verify with: ./nanovm doctor"
