#!/bin/sh
# Verify and install a NanoVM release tarball produced by scripts/release.sh.
#
# Usage: scripts/install-release.sh <nanovm-VERSION.tar.gz> [PREFIX]
#   The tarball's directory should also contain SHA256SUMS and, for signed
#   releases, the matching .asc detached signatures. PREFIX defaults to
#   "$HOME/.local" (same as `make install`).
set -eu

TARBALL=${1:?usage: install-release.sh <nanovm-VERSION.tar.gz> [PREFIX]}
PREFIX=${2:-$HOME/.local}
DIR=$(cd "$(dirname "$TARBALL")" && pwd)
BASE=$(basename "$TARBALL")
cd "$DIR"

echo ">> verifying checksums"
if [ -f SHA256SUMS ]; then
  sha256sum -c SHA256SUMS
else
  echo "warning: no SHA256SUMS next to tarball — checksum cannot be verified" >&2
fi

echo ">> verifying PGP signature (if present)"
if [ -f "$BASE.asc" ]; then
  if command -v gpg >/dev/null; then
    if gpg --verify "$BASE.asc" "$BASE" 2>/dev/null; then
      echo ">> signature: GOOD ($(gpg --verify "$BASE.asc" "$BASE" 2>&1 | grep -oE 'using [A-Z0-9]+[[:space:]]+key [A-F0-9]+' | head -1))"
    else
      # Distinguish "signature invalid" from "key not imported".
      if gpg --verify "$BASE.asc" "$BASE" 2>&1 | grep -qi "no public key"; then
        echo "warning: signature present but maintainer key not imported." >&2
        echo "warning: import the release key first (see RELEASING.md) for full verification." >&2
        echo "warning: proceeding on checksum only." >&2
      else
        echo "error: signature verification FAILED — refusing to install" >&2
        exit 1
      fi
    fi
  else
    echo "warning: gpg not found — signature not verified" >&2
  fi
else
  echo "warning: no .asc signature for this release — checksum only" >&2
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM
echo ">> building + installing to $PREFIX"
tar -xzf "$DIR/$BASE" -C "$WORK"
cd "$WORK"/nanovm-*/
make >/dev/null
make install PREFIX="$PREFIX" >/dev/null
echo ">> installed: $PREFIX/bin/nanovm"
"$PREFIX/bin/nanovm" --version
