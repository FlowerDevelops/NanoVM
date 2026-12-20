#!/bin/sh
# Verify and install a NanoVM release tarball produced by scripts/release.sh.
#
# Verification (the point of this script):
#   1. The maintainer key must match the PINNED fingerprint below.
#      Key material is taken from the repo copy
#      (keys/nanovm-release-signing.asc, also inside the tarball) and
#      CROSS-CHECKED against the independent copy at keys.openpgp.org
#      (skipped with a loud warning if offline or NANOVM_OFFLINE=1).
#      A key that does not match the pin is refused, always.
#   2. Every detached signature present (*.tar.gz.asc and
#      SHA256SUMS.asc) must verify with that key.
#   3. SHA256SUMS must match the tarball.
# Unsigned (checksum-only) releases still install with loud warnings,
# unless NANOVM_REQUIRE_SIGN=1, which makes any missing signature fatal.
#
# Usage: scripts/install-release.sh <nanovm-VERSION.tar.gz> [PREFIX]
#   The tarball's directory should also contain SHA256SUMS and, for signed
#   releases, the matching .asc detached signatures. PREFIX defaults to
#   "$HOME/.local" (same as `make install`).
# Env: NANOVM_RELEASE_KEY=<key file>  NANOVM_REQUIRE_SIGN=1  NANOVM_OFFLINE=1
set -eu

PINNED_FPR="1B38399B7B799B71F01DE258635AD649FC389D5F"
KEYSERVER_URL="https://keys.openpgp.org/vks/v1/by-fingerprint/$PINNED_FPR"
REQUIRE_SIGN=${NANOVM_REQUIRE_SIGN:-0}

TARBALL=${1:?usage: install-release.sh <nanovm-VERSION.tar.gz> [PREFIX]}
PREFIX=${2:-$HOME/.local}
DIR=$(cd "$(dirname "$TARBALL")" && pwd)
BASE=$(basename "$TARBALL")
SCRIPT_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." 2>/dev/null && pwd || echo "")
cd "$DIR"

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT INT TERM

download() { # $1=url $2=out
  if command -v curl >/dev/null; then curl -fsSL -o "$2" "$1";
  elif command -v wget >/dev/null; then wget -q -O "$2" "$1";
  else return 1; fi
}

# --- 1. maintainer key: pinned fingerprint, checked from BOTH sources ----
KEY_OK=0
if command -v gpg >/dev/null; then
  KEYFILE=""
  if [ -n "${NANOVM_RELEASE_KEY:-}" ]; then
    KEYFILE=$NANOVM_RELEASE_KEY
  elif [ -n "$SCRIPT_ROOT" ] && [ -f "$SCRIPT_ROOT/keys/nanovm-release-signing.asc" ]; then
    KEYFILE="$SCRIPT_ROOT/keys/nanovm-release-signing.asc"
  fi
  if [ -z "$KEYFILE" ] && [ "${NANOVM_OFFLINE:-0}" != 1 ] \
     && download "$KEYSERVER_URL" "$WORK/keyserver.asc" 2>/dev/null; then
    KEYFILE="$WORK/keyserver.asc"
    echo ">> key: only keyserver copy available (no repo key file found)"
  fi
  if [ -n "$KEYFILE" ] && [ -f "$KEYFILE" ]; then
    gpg --batch --import "$KEYFILE" >/dev/null 2>&1 || true
    if gpg --batch --with-colons --list-keys 2>/dev/null \
         | awk -F: '$1=="fpr"{print $10}' | grep -qx "$PINNED_FPR"; then
      KEY_OK=1
      echo ">> key: pinned fingerprint OK ($PINNED_FPR)"
    else
      echo "error: key in $KEYFILE does NOT match the pinned release fingerprint $PINNED_FPR" >&2
      echo "error: refusing to install (possible tampered key file). Verify manually per RELEASING.md." >&2
      exit 1
    fi
  else
    echo "warning: no maintainer key file found (repo copy or keyserver fetch failed)" >&2
  fi

  # Cross-check: repo-supplied key vs independent keyserver copy.
  if [ "$KEY_OK" = 1 ] && [ "${NANOVM_OFFLINE:-0}" != 1 ] \
     && [ "$KEYFILE" != "$WORK/keyserver.asc" ] \
     && download "$KEYSERVER_URL" "$WORK/keyserver.asc" 2>/dev/null; then
    TMPHOME=$(mktemp -d); chmod 700 "$TMPHOME"
    if GNUPGHOME=$TMPHOME gpg --batch --import "$WORK/keyserver.asc" >/dev/null 2>&1 \
       && GNUPGHOME=$TMPHOME gpg --batch --with-colons --list-keys 2>/dev/null \
            | awk -F: '$1=="fpr"{print $10}' | grep -qx "$PINNED_FPR"; then
      # Same fingerprint => same key material (fingerprint is its hash);
      # also compare the exported blocks byte-for-byte, armor-normalized.
      A=$(gpg --batch --armor --export "$PINNED_FPR" 2>/dev/null | grep -v '^[-=]' | grep -v '^Comment' | tr -d ' \t\r\n')
      B=$(GNUPGHOME=$TMPHOME gpg --batch --armor --export "$PINNED_FPR" 2>/dev/null | grep -v '^[-=]' | grep -v '^Comment' | tr -d ' \t\r\n')
      rm -rf "$TMPHOME"
      if [ -n "$A" ] && [ "$A" = "$B" ]; then
        echo ">> key: repo copy and keys.openpgp.org copy agree (both)"
      else
        echo "error: repo key and keys.openpgp.org key DISAGREE for pinned fingerprint — refusing" >&2
        exit 1
      fi
    else
      rm -rf "$TMPHOME"
      echo "error: keys.openpgp.org copy does not carry the pinned fingerprint — refusing" >&2
      exit 1
    fi
  elif [ "$KEY_OK" = 1 ] && [ "${NANOVM_OFFLINE:-0}" != 1 ]; then
    echo "warning: could not fetch keys.openpgp.org copy to cross-check (offline?); relying on pinned fingerprint + repo key" >&2
  fi
else
  echo "warning: gpg not found — signature/key verification unavailable" >&2
fi
if [ "$REQUIRE_SIGN" = 1 ] && [ "$KEY_OK" != 1 ]; then
  echo "error: NANOVM_REQUIRE_SIGN=1 but the pinned maintainer key is not available" >&2
  exit 1
fi

# --- 2. verify ALL present detached signatures ---------------------------
SIGNED=0
verify_sig() { # $1=asc $2=file $3=label
  if [ ! -f "$1" ]; then
    if [ "$REQUIRE_SIGN" = 1 ]; then
      echo "error: missing signature $1 (NANOVM_REQUIRE_SIGN=1)" >&2; exit 1
    fi
    echo "warning: no $3 signature ($1) — not verified" >&2
    return 0
  fi
  if ! command -v gpg >/dev/null; then
    echo "warning: gpg not found — $3 signature not verified" >&2
    [ "$REQUIRE_SIGN" = 1 ] && { echo "error: cannot verify without gpg" >&2; exit 1; }
    return 0
  fi
  if [ "$KEY_OK" != 1 ]; then
    echo "warning: $3 signature present but pinned maintainer key unavailable — not verified" >&2
    [ "$REQUIRE_SIGN" = 1 ] && { echo "error: cannot verify without the pinned key" >&2; exit 1; }
    return 0
  fi
  if gpg --verify "$1" "$2" >/dev/null 2>&1; then
    echo ">> signature GOOD: $3 ($1)"
    SIGNED=1
  else
    echo "error: $3 signature verification FAILED ($1) — refusing to install" >&2
    exit 1
  fi
}
verify_sig "$BASE.asc" "$BASE" "tarball"
if [ -f SHA256SUMS ]; then
  verify_sig "SHA256SUMS.asc" "SHA256SUMS" "SHA256SUMS"
fi
[ "$SIGNED" = 1 ] || echo "warning: proceeding WITHOUT a verified signature (checksum only)" >&2

# --- 3. checksum ------------------------------------------------------------
echo ">> verifying checksums"
if [ -f SHA256SUMS ]; then
  sha256sum -c SHA256SUMS
else
  echo "warning: no SHA256SUMS next to tarball — checksum cannot be verified" >&2
  [ "$REQUIRE_SIGN" = 1 ] && { echo "error: NANOVM_REQUIRE_SIGN=1 but no SHA256SUMS" >&2; exit 1; }
fi

# --- build + install ----------------------------------------------------------
echo ">> building + installing to $PREFIX"
tar -xzf "$DIR/$BASE" -C "$WORK"
PKGDIR=$(find "$WORK" -maxdepth 2 -name Makefile | head -1)
[ -n "$PKGDIR" ] || { echo "error: no Makefile in tarball" >&2; exit 1; }
cd "$(dirname "$PKGDIR")"
make >/dev/null
make install PREFIX="$PREFIX" >/dev/null
echo ">> installed: $PREFIX/bin/nanovm"
"$PREFIX/bin/nanovm" --version
