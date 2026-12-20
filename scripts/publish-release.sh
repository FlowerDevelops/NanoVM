#!/bin/sh
# Publish a NanoVM release end to end, wrapping scripts/release.sh.
#
#   scripts/publish-release.sh [VERSION] [--execute]
#
# Default is a DRY-RUN: it prints every command it would run and
# changes nothing (no edits, commits, tags, pushes, or uploads).
# With --execute it:
#   1. checks a clean tree, gh auth, and that the pinned signing key
#      (635AD649FC389D5F) has its secret part available locally
#   2. bumps VERSION + src/main.c to VERSION (default: contents of
#      ./VERSION) and commits the bump if needed
#   3. runs make test, pushes master
#   4. builds + PGP-signs with scripts/release.sh (REQUIRE_SIGN=1;
#      your key is prompted for locally and never uploaded)
#   5. verifies both signatures + SHA256SUMS
#   6. tags v<VERSION> and pushes the tag (CI builds unsigned artifacts
#      and creates the GitHub release)
#   7. waits for the CI run, then uploads the SIGNED artifacts over
#      CI's unsigned ones (--clobber) and replaces the release notes
#   8. re-downloads the published assets and verifies them
#
# Nothing here ever sends secret key material anywhere; signing is
# local via gpg-agent exactly as in scripts/release.sh. See RELEASING.md.
set -eu

PINNED_FPR="1B38399B7B799B71F01DE258635AD649FC389D5F"
EXECUTE=0
VER_IN=""

usage() { sed -n '2,25p' "$0" | sed 's/^# \{0,1\}//'; }
while [ $# -gt 0 ]; do
  case "$1" in
    --execute) EXECUTE=1 ;;
    --dry-run) EXECUTE=0 ;;
    -h|--help) usage; exit 0 ;;
    v*) VER_IN=${1#v} ;;
    [0-9]*) VER_IN=$1 ;;
    *) echo "error: unknown argument '$1' (try --help)" >&2; exit 2 ;;
  esac
  shift
done

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"
CURVER=$(tr -d ' \t\r\n' < VERSION)
VER=${VER_IN:-$CURVER}
VER=${VER#v}
case "$VER" in
  *[!0-9.]*|"") echo "error: bad version '$VER' (expected X.Y.Z)" >&2; exit 2 ;;
esac
case "$VER" in
  *.*.*) ;;
  *) echo "error: version must be X.Y.Z (got '$VER')" >&2; exit 2 ;;
esac
TAG="v$VER"
SRCVER=$(sed -n 's/.*#define NANOVM_VERSION "\(.*\)".*/\1/p' src/main.c | head -1)
BUMP_NEEDED=0
if [ "$VER" != "$CURVER" ] || [ "$VER" != "$SRCVER" ]; then BUMP_NEEDED=1; fi

say() { printf '%s\n' "$*"; }
run() {
  printf '+'
  for a in "$@"; do printf ' %s' "$a"; done
  printf '\n'
  [ "$EXECUTE" = 1 ] || return 0
  "$@"
}

if [ "$EXECUTE" = 0 ]; then
  say "== publish-release DRY-RUN for $VER (nothing will change; rerun with --execute to publish) =="
else
  say "== publishing NanoVM $VER (execute mode) =="
  [ -z "$(git status --porcelain)" ] || { echo "error: working tree is not clean; commit/stash first" >&2; exit 1; }
  [ "$(git branch --show-current)" = master ] || { echo "error: publish from the master branch" >&2; exit 1; }
  command -v gh >/dev/null || { echo "error: gh CLI not found" >&2; exit 1; }
  gh auth status >/dev/null 2>&1 || { echo "error: gh is not logged in (gh auth login)" >&2; exit 1; }
  command -v gpg >/dev/null || { echo "error: gpg not found" >&2; exit 1; }
  gpg --list-secret-keys --with-colons 2>/dev/null | awk -F: '$1=="fpr"{print $10}' \
    | grep -qx "$PINNED_FPR" \
    || { echo "error: pinned signing key $PINNED_FPR has no secret part here." >&2
         echo "       Insert the YubiKey or import your secret-key backup on THIS machine." >&2; exit 1; }
  if git rev-parse -q --verify "refs/tags/$TAG" >/dev/null 2>&1; then
    echo "error: tag $TAG already exists locally" >&2; exit 1
  fi
  if [ -n "$(git ls-remote --tags origin "refs/tags/$TAG")" ]; then
    echo "error: tag $TAG already exists on origin" >&2; exit 1
  fi
fi

# --- bump version -------------------------------------------------------------
if [ "$BUMP_NEEDED" = 1 ]; then
  say ">> bump VERSION + src/main.c: $CURVER/$SRCVER -> $VER"
  if [ "$EXECUTE" = 1 ]; then
    printf '%s\n' "$VER" > VERSION
    sed "s/#define NANOVM_VERSION \".*\"/#define NANOVM_VERSION \"$VER\"/" src/main.c > src/main.c.tmp
    mv src/main.c.tmp src/main.c
  else
    printf '+ update VERSION to %s and src/main.c NANOVM_VERSION to "%s"\n' "$VER" "$VER"
  fi
  run git add VERSION src/main.c
  run git commit -m "chore: release $VER"
else
  say ">> version already $VER in VERSION and src/main.c; no bump commit needed"
fi

# --- test + push master ---------------------------------------------------------
run make test
run git push origin HEAD

# --- build + sign locally (release.sh verifies its own signatures) --------------
say ">> building signed release artifacts with scripts/release.sh ..."
if [ "$EXECUTE" = 1 ]; then
  NANOVM_REQUIRE_SIGN=1 NANOVM_RELEASE_SKIP_TESTS=1 scripts/release.sh "$VER"
else
  printf '+ NANOVM_REQUIRE_SIGN=1 NANOVM_RELEASE_SKIP_TESTS=1 scripts/release.sh %s\n' "$VER"
fi

# --- verify artifacts before any tag exists --------------------------------------
run gpg --verify "dist/nanovm-$VER.tar.gz.asc" "dist/nanovm-$VER.tar.gz"
run gpg --verify dist/SHA256SUMS.asc dist/SHA256SUMS
if [ "$EXECUTE" = 1 ]; then
  (cd dist && sha256sum -c SHA256SUMS)
else
  printf '+ (cd dist && sha256sum -c SHA256SUMS)\n'
fi

# --- tag (triggers CI: unsigned artifacts + release creation) ---------------------
run git tag "$TAG"
run git push origin "$TAG"

if [ "$EXECUTE" = 1 ]; then
  say ">> waiting for CI release run for $TAG ..."
  RUN_ID=""
  for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26 27 28 29 30; do
    RUN_ID=$(gh run list --workflow Release --branch "$TAG" --limit 1 \
               --json databaseId --jq '.[0].databaseId' 2>/dev/null || true)
    [ -n "$RUN_ID" ] && [ "$RUN_ID" != null ] && break
    sleep 10
  done
  [ -n "$RUN_ID" ] && [ "$RUN_ID" != null ] || { echo "error: CI run for $TAG not found" >&2; exit 1; }
  gh run watch "$RUN_ID" --exit-status
else
  printf '+ gh run watch <CI_RUN_ID> --exit-status   # for %s\n' "$TAG"
fi

# --- upload signed artifacts over CI's unsigned ones -----------------------------
run gh release upload "$TAG" \
  "dist/nanovm-$VER.tar.gz" "dist/nanovm-$VER.tar.gz.asc" \
  dist/SHA256SUMS dist/SHA256SUMS.asc --clobber

NOTES="/tmp/nanovm-$VER-release-notes.md"
if [ "$EXECUTE" = 1 ]; then
  cat > "$NOTES" <<EOF
NanoVM $VER — PGP-signed locally by the maintainer.

Verify before installing (check BOTH the repo key and the keyserver copy):
- Fingerprint: 1B38399B7B799B71F01DE258635AD649FC389D5F
- Key: https://keys.openpgp.org/vks/v1/by-fingerprint/1B38399B7B799B71F01DE258635AD649FC389D5F
- In-repo copy: keys/nanovm-release-signing.asc
- gpg --verify nanovm-$VER.tar.gz.asc nanovm-$VER.tar.gz
- gpg --verify SHA256SUMS.asc SHA256SUMS && sha256sum -c SHA256SUMS

Install: scripts/install-release.sh nanovm-$VER.tar.gz
    or:  curl -fsSL https://raw.githubusercontent.com/FlowerDevelops/NanoVM/master/scripts/install.sh | sh
EOF
else
  printf '+ write release notes to %s\n' "$NOTES"
fi
run gh release edit "$TAG" --title "NanoVM $VER" --notes-file "$NOTES"

# --- re-download and verify what is actually published ---------------------------
if [ "$EXECUTE" = 1 ]; then
  VERIFY_DIR=$(mktemp -d)
  say ">> verifying published assets in $VERIFY_DIR ..."
  ( cd "$VERIFY_DIR" \
    && gh release download "$TAG" --repo FlowerDevelops/NanoVM \
    && gpg --verify "nanovm-$VER.tar.gz.asc" "nanovm-$VER.tar.gz" \
    && gpg --verify SHA256SUMS.asc SHA256SUMS \
    && sha256sum -c SHA256SUMS )
  say ">> published release $TAG verified OK"
else
  printf '+ gh release download %s --repo FlowerDevelops/NanoVM  # then verify signatures + sha256sum -c in a temp dir\n' "$TAG"
  say "== dry-run complete: rerun with --execute to actually publish $TAG =="
fi
