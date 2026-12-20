#!/bin/sh
# Download the official Firecracker release binary for this host arch,
# verify its SHA256 checksum (upstream .sha256.txt), and install it to
# <prefix>/bin/firecracker (default ~/.local/bin; NanoVM searches there
# even when that dir is not on your PATH).
#
# Usage: scripts/install-firecracker.sh [version] [prefix]
#   version   default: v1.12.1
#   prefix    default: ~/.local
set -eu

case "${1:-}" in
  -h|--help) sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
esac

VER=${1:-v1.12.1}
PREFIX=${2:-"$HOME/.local"}
ARCH=$(uname -m)
case "$ARCH" in
  x86_64|aarch64) ;;
  *) echo "error: unsupported arch '$ARCH' (Firecracker publishes x86_64/aarch64)" >&2; exit 1 ;;
esac

if ! command -v curl >/dev/null && ! command -v wget >/dev/null; then
  echo "error: need curl or wget to download Firecracker" >&2; exit 1
fi

BASE="https://github.com/firecracker-microvm/firecracker/releases/download/${VER}"
URL="$BASE/firecracker-${VER}-${ARCH}.tgz"
DEST="$PREFIX/bin/firecracker"
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM

download() { # $1=url $2=out
  if command -v curl >/dev/null; then curl -fsSL -o "$2" "$1"; else wget -q -O "$2" "$1"; fi
}

echo ">> downloading Firecracker $VER ($ARCH) from $URL"
download "$URL" "$WORK/fc.tgz"

# Integrity: verify against upstream .sha256.txt when available.
# A downloaded-but-mismatching checksum is fatal; a missing checksum
# file (very old versions) warns loudly and continues.
if download "$URL.sha256.txt" "$WORK/fc.tgz.sha256.txt" 2>/dev/null; then
  EXPECTED=$(awk '{print $1; exit}' "$WORK/fc.tgz.sha256.txt")
  case "$EXPECTED" in
    *[!0-9a-fA-F]*|"") echo "error: could not parse upstream checksum" >&2; exit 1 ;;
  esac
  if command -v sha256sum >/dev/null; then
    ACTUAL=$(sha256sum "$WORK/fc.tgz" | awk '{print $1; exit}')
  elif command -v shasum >/dev/null; then
    ACTUAL=$(shasum -a 256 "$WORK/fc.tgz" | awk '{print $1; exit}')
  else
    echo "error: need sha256sum or shasum to verify the download" >&2; exit 1
  fi
  [ "$ACTUAL" = "$EXPECTED" ] || { echo "error: SHA256 mismatch for Firecracker tarball (expected $EXPECTED, got $ACTUAL)" >&2; exit 1; }
  echo ">> checksum verified ($ACTUAL)"
else
  echo "warning: no upstream .sha256.txt for $VER; installing WITHOUT checksum verification" >&2
fi

tar -xzf "$WORK/fc.tgz" -C "$WORK"
BIN=$(find "$WORK" -maxdepth 2 -name "firecracker-${VER}-${ARCH}" -type f | head -1)
[ -n "$BIN" ] || { echo "error: firecracker binary not found in tarball" >&2; exit 1; }

mkdir -p "$PREFIX/bin"
install -m 0755 "$BIN" "$DEST" 2>/dev/null || { cp "$BIN" "$DEST" && chmod 0755 "$DEST"; }
echo ">> installed: $DEST"
"$DEST" --version 2>/dev/null | head -1 || true
echo ">> verify with: nanovm doctor"
