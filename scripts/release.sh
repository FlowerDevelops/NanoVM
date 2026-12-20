#!/bin/sh
# Build a NanoVM release tarball, checksum it, and PGP-sign it (detached
# armor signatures). See RELEASING.md for maintainer key setup.
#
# TRUST MODEL: signing happens HERE, on the maintainer's machine, with a
# key that never leaves it. Never upload the secret key to CI/GitHub —
# CI builds unsigned artifacts only (NANOVM_SIGN=none there).
#
# Usage: scripts/release.sh [VERSION] [OUTDIR]
#   VERSION   default: contents of ./VERSION (a leading "v" is stripped)
#   OUTDIR    default: dist/
#
# Signing (auto = GPG if a secret key is available, else minisign, else
# checksum-only with a loud warning):
#   NANOVM_SIGN=gpg|minisign|none|auto   (default auto)
#   NANOVM_GPG_KEY=<key id>              (default key if unset)
#   NANOVM_GPG_PASSPHRASE=...            (for non-interactive CI signing)
#   NANOVM_REQUIRE_SIGN=1                (fail the release if unsigned)
set -eu

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

VER=${1:-$(cat VERSION 2>/dev/null || echo 0.1.0)}
VER=${VER#v}
OUT=${2:-dist}
mkdir -p "$OUT"
OUT=$(cd "$OUT" && pwd)

# Keep the version in sync with the binary (warn only — release.sh is not
# allowed to edit sources).
SRCVER=$(sed -n 's/.*#define NANOVM_VERSION "\(.*\)".*/\1/p' src/main.c | head -1)
if [ -n "$SRCVER" ] && [ "$SRCVER" != "$VER" ]; then
  echo "warning: VERSION is $VER but src/main.c says $SRCVER — bump both" >&2
fi

echo "== NanoVM release $VER =="
if [ "${NANOVM_RELEASE_SKIP_TESTS:-0}" != "1" ]; then
  make clean >/dev/null
  make >/dev/null
  ./tests/run_tests.sh >/dev/null && echo "tests: OK" || { echo "error: tests failed" >&2; exit 1; }
else
  make >/dev/null
fi

STAGE=$(mktemp -d)
trap 'rm -rf "$STAGE"' EXIT INT TERM
PKG="$STAGE/nanovm-$VER"
mkdir -p "$PKG"
for f in src guest presets scripts examples tests keys Makefile README.md LICENSE RELEASING.md VERSION .gitignore nanovm; do
  cp -R "$f" "$PKG/"
done
# Built objects / stray test dirs must not leak into a release.
find "$PKG" -name '*.o' -delete 2>/dev/null || true
rm -rf "$PKG"/dist "$PKG"/.script-test-* 2>/dev/null || true
# Downloaded guest images in preset folders (hundreds of MB, gitignored
# locally) are user data, not release source.
rm -f "$PKG"/presets/*/vmlinux "$PKG"/presets/*/rootfs.ext4 "$PKG"/presets/*/initrd 2>/dev/null || true

EPOCH=${SOURCE_DATE_EPOCH:-$(date +%s)}
echo ">> dist/nanovm-$VER.tar.gz (reproducible timestamps, gzip -n)"
tar --sort=name --mtime="@$EPOCH" --owner=0 --group=0 --numeric-owner \
    -cf - -C "$STAGE" "nanovm-$VER" | gzip -n > "$OUT/nanovm-$VER.tar.gz"

(cd "$OUT" && sha256sum "nanovm-$VER.tar.gz" > SHA256SUMS)
echo ">> checksums: dist/SHA256SUMS"

# ---- signing -------------------------------------------------------------
SIGN=${NANOVM_SIGN:-auto}
SIGNED=0
gpg_sign() {
  # $1 = file to sign (produces $1.asc, armored)
  _file=$1
  if [ -n "${NANOVM_GPG_KEY:-}" ]; then set -- -u "$NANOVM_GPG_KEY"; else set --; fi
  if [ -n "${NANOVM_GPG_PASSPHRASE:-}" ]; then
    printf '%s' "$NANOVM_GPG_PASSPHRASE" | gpg --batch --yes --pinentry-mode loopback \
      --passphrase-fd 0 --armor --detach-sign "$@" -o "$_file.asc" "$_file"
  else
    # Local use: let gpg-agent prompt via pinentry if the key has a passphrase.
    gpg --batch --yes --armor --detach-sign "$@" -o "$_file.asc" "$_file"
  fi
}

case "$SIGN" in
  none) echo ">> signing SKIPPED (NANOVM_SIGN=none)" ;;
  gpg|auto)
    if command -v gpg >/dev/null && gpg --list-secret-keys --with-colons 2>/dev/null | grep -q '^sec:'; then
      echo ">> PGP-signing with gpg ..."
      gpg_sign "$OUT/nanovm-$VER.tar.gz"
      gpg_sign "$OUT/SHA256SUMS"
      gpg --verify "$OUT/nanovm-$VER.tar.gz.asc" "$OUT/nanovm-$VER.tar.gz" >/dev/null 2>&1 \
        && gpg --verify "$OUT/SHA256SUMS.asc" "$OUT/SHA256SUMS" >/dev/null 2>&1 \
        && { SIGNED=1; echo ">> signatures verified OK"; }
    else
      echo "warning: no GPG secret key available — tarball will be UNSIGNED" >&2
    fi
    ;;
esac

if [ "$SIGNED" = 0 ] && [ "$SIGN" = "minisign" ] || [ "$SIGNED" = 0 ] && [ "$SIGN" = "auto" ]; then
  if [ "$SIGN" != "gpg" ] && command -v minisign >/dev/null && [ -n "${NANOVM_MINISIGN_KEY:-}" ]; then
    echo ">> signing with minisign ..."
    minisign -Sm "$OUT/nanovm-$VER.tar.gz" -s "$NANOVM_MINISIGN_KEY" && SIGNED=1
    minisign -Sm "$OUT/SHA256SUMS" -s "$NANOVM_MINISIGN_KEY" || true
  fi
fi

if [ "$SIGNED" = 0 ]; then
  if [ "${NANOVM_REQUIRE_SIGN:-0}" = "1" ]; then
    echo "error: NANOVM_REQUIRE_SIGN=1 but no signature was produced" >&2
    exit 1
  fi
  echo "warning: release is UNSIGNED (checksums only). See RELEASING.md to set up PGP signing." >&2
fi

echo "== release artifacts in $OUT =="
ls -l "$OUT"
