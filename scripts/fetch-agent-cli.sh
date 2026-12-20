#!/bin/sh
# Fetch an agent CLI binary ON THE HOST (at VM create / agent set time)
# by running its official installer into a throwaway HOME, then store
# the resulting binary in the cache dir. NanoVM injects that file into
# the guest rootfs, so the guest never has to download it through the
# proxy. Cached binaries are reused; set NANOVM_AGENT_CACHE_BYPASS=1
# to force a fresh download.
#
# Usage: fetch-agent-cli.sh <agent> <cache-dir> [arch]
#   agent: claude-code | codex | opencode   (binary-distributed agents)
#   arch:  optional expected machine arch (x86_64|aarch64); the host
#          must match, since Firecracker guests run the host arch.
set -eu

AGENT=${1:?usage: fetch-agent-cli.sh <agent> <cache-dir> [arch]}
DEST=${2:?usage: fetch-agent-cli.sh <agent> <cache-dir> [arch]}
WANT_ARCH=${3:-}

PIN=""
case "$AGENT" in
  # Claude: use the MUSL build (fully static — no glibc allocator
  # interposition, the crash class behind Bun>=1.4.1 startup segfaults
  # on glibc<=2.35 guests) at pinned version 2.1.245 (last known-good
  # there). Override with NANOVM_CLAUDE_VERSION=latest|<version>.
  claude-code) CLI=claude;   URL=https://claude.ai/install.sh; PIN=${NANOVM_CLAUDE_VERSION:-2.1.245} ;;
  codex)       CLI=codex;    URL=https://chatgpt.com/codex/install.sh ;;
  opencode)    CLI=opencode; URL=https://opencode.ai/install ;;
  *) echo "error: '$AGENT' is not a host-fetchable agent (gemini/copilot install inside the guest via npm)" >&2; exit 2 ;;
esac

if [ -n "$WANT_ARCH" ] && [ "$(uname -m)" != "$WANT_ARCH" ]; then
  echo "error: host arch $(uname -m) != guest arch $WANT_ARCH (Firecracker guests run the host arch)" >&2
  exit 1
fi

mkdir -p "$DEST"
BIN="$DEST/$CLI"
if [ -x "$BIN" ] && [ -z "${NANOVM_AGENT_CACHE_BYPASS:-}" ]; then
  if [ -z "$PIN" ] || [ "$(cat "$DEST/.version" 2>/dev/null)" = "$PIN" ]; then
    echo "cached: $BIN"
    exit 0
  fi
  echo ">> cached $CLI is a different version than pinned $PIN; refetching"
fi

command -v curl >/dev/null 2>&1 || { echo "error: need curl on the host to fetch $CLI" >&2; exit 1; }

# Stage under DEST (same filesystem as the final binary), not /tmp:
# /tmp is often a small tmpfs and the installer downloads ~300MB.
WORK=$(mktemp -d "$DEST/.staging.XXXXXX")
trap 'rm -rf "$WORK"' EXIT INT TERM
export HOME="$WORK/home"
mkdir -p "$HOME/.local/bin"

echo ">> fetching $CLI installer from $URL"
curl -fsSL --retry 3 --retry-delay 5 -o "$WORK/install.sh" "$URL"
echo ">> running installer into staging HOME=$HOME"
if [ -n "$PIN" ]; then
  PATH="$HOME/.local/bin:$PATH" bash "$WORK/install.sh" "$PIN"
else
  PATH="$HOME/.local/bin:$PATH" bash "$WORK/install.sh"
fi

SRC="$HOME/.local/bin/$CLI"
if [ -L "$SRC" ]; then
  SRC=$(readlink -f "$SRC" 2>/dev/null || echo "$SRC")
fi
if [ ! -f "$SRC" ]; then
  # Some installers lay out versioned binaries elsewhere under HOME.
  SRC=$(find "$HOME" -name "$CLI" -type f -perm -u+x 2>/dev/null | head -1)
fi
[ -n "$SRC" ] && [ -f "$SRC" ] || {
  echo "error: installer did not produce a $CLI binary under $HOME:" >&2
  find "$HOME" -maxdepth 4 2>/dev/null | head -30 >&2
  exit 1
}
cp "$SRC" "$BIN.tmp"
chmod +x "$BIN.tmp"
mv "$BIN.tmp" "$BIN"
if [ -n "$PIN" ]; then printf '%s\n' "$PIN" > "$DEST/.version"; fi
echo ">> fetched: $BIN ($(du -h "$BIN" | cut -f1))"
"$BIN" --version >/dev/null 2>&1 || true
