#!/bin/sh
# NanoVM one-command installer for (almost) every Linux distro.
#
# From a checkout:
#   scripts/install.sh [--system] [--prefix DIR] [--with-image]
#                      [--no-firecracker] [--skip-deps] [--yes] [--dry-run]
#
# From anywhere (downloads this repo tarball, builds, installs):
#   curl -fsSL https://raw.githubusercontent.com/FlowerDevelops/NanoVM/master/scripts/install.sh | sh
#   # extra flags after | sh -s -- :  ... | sh -s -- --system --with-image
#
# What it does:
#   1. Detects your package manager (apt/dnf/yum/pacman/zypper/apk/xbps/emerge)
#      and installs build deps (compiler/make/libc headers) plus recommended
#      runtime deps (OpenSSL headers for HTTPS MITM, e2fsprogs/debugfs,
#      curl, iproute2, python3 for tests) — failures of the optional ones
#      only warn.
#   2. Builds with make (OpenSSL MITM auto-enabled when headers exist).
#   3. Installs to ~/.local (default) or /usr/local with --system.
#   4. Installs Firecracker (checksum-verified) unless --no-firecracker.
#   5. Optionally builds the verified Ubuntu image with --with-image.
#   6. Runs `nanovm doctor` and prints next steps.
#
# Re-running is fine (idempotent). Windows is not supported yet
# (Firecracker/KVM is Linux-only) — later, via WSL2 with nested virt.
#
# Env overrides: PREFIX, NANOVM_REPO=owner/repo,
# NANOVM_REF=master|tag, NANOVM_FIRECRACKER_VERSION=vX.Y.Z
set -eu

PREFIX=${PREFIX:-"$HOME/.local"}
SYSTEM=0
SKIP_DEPS=0
SKIP_FC=0
WITH_IMAGE=0
DRY_RUN=0
FC_VER=${NANOVM_FIRECRACKER_VERSION:-v1.12.1}
REPO=${NANOVM_REPO:-FlowerDevelops/NanoVM}
REF=${NANOVM_REF:-master}

usage() {
  sed -n '2,30p' "$0" 2>/dev/null | sed 's/^# \{0,1\}//' || true
}

while [ $# -gt 0 ]; do
  arg=$1; shift
  case "$arg" in
    --system) SYSTEM=1; PREFIX=/usr/local ;;
    --prefix)
      [ $# -ge 1 ] || { echo "error: --prefix needs a value" >&2; exit 2; }
      PREFIX=$1; shift ;;
    --prefix=*) PREFIX=${arg#--prefix=} ;;
    --skip-deps) SKIP_DEPS=1 ;;
    --no-firecracker) SKIP_FC=1 ;;
    --with-image) WITH_IMAGE=1 ;;
    --yes|-y) : ;; # package managers below already run non-interactively
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "error: unknown argument '$arg' (try --help)" >&2; exit 2 ;;
  esac
done

# --- sudo (not needed when already root; Alpine users are usually root) --
if [ "$(id -u)" -eq 0 ]; then
  SUDO=""
elif command -v sudo >/dev/null 2>&1; then
  SUDO=sudo
else
  echo "error: need sudo (or run as root) to install build dependencies." >&2
  echo "       Install sudo with your package manager first, e.g.:" >&2
  echo "         apt-get install sudo   # Debian/Ubuntu, as root" >&2
  echo "         dnf install sudo       # Fedora/RHEL, as root" >&2
  exit 1
fi

# --- distro / package-manager detection -----------------------------------
ID=""; ID_LIKE=""
if [ -f /etc/os-release ]; then
  ID=$(sed -n 's/^ID=//p' /etc/os-release | head -1 | tr -d '"')
  ID_LIKE=$(sed -n 's/^ID_LIKE=//p' /etc/os-release | head -1 | tr -d '"')
fi
PM=""
for c in apt-get dnf pacman zypper apk xbps-install emerge yum; do
  if command -v "$c" >/dev/null 2>&1; then PM=$c; break; fi
done
[ "$PM" = yum ] && PM=dnf
case " $ID $ID_LIKE " in
  *" debian "*|*" ubuntu "*) PM=${PM:-apt-get} ;;
  *" fedora "*|*" rhel "*|*" centos "*) PM=${PM:-dnf} ;;
  *" arch "*) PM=${PM:-pacman} ;;
  *" suse "*|*" opensuse "*) PM=${PM:-zypper} ;;
  *" alpine "*) PM=${PM:-apk} ;;
esac

PKGS_REQ=""; PKGS_REC=""
case "$PM" in
  apt-get)
    PKGS_REQ="build-essential ca-certificates tar curl"
    PKGS_REC="libssl-dev e2fsprogs iproute2 sudo python3" ;;
  dnf)
    PKGS_REQ="gcc make glibc-devel ca-certificates tar curl"
    PKGS_REC="openssl-devel e2fsprogs iproute sudo python3" ;;
  pacman)
    PKGS_REQ="base-devel ca-certificates tar curl"
    PKGS_REC="openssl e2fsprogs iproute2 sudo python" ;;
  zypper)
    PKGS_REQ="gcc make glibc-devel ca-certificates tar curl"
    PKGS_REC="libopenssl-devel e2fsprogs iproute2 sudo python3" ;;
  apk)
    PKGS_REQ="build-base ca-certificates tar curl"
    PKGS_REC="openssl-dev e2fsprogs iproute2 sudo python3" ;;
  xbps-install)
    PKGS_REQ="gcc make glibc-devel ca-certificates tar curl"
    PKGS_REC="libssl-devel e2fsprogs iproute2 sudo python3" ;;
  emerge)
    PKGS_REQ="sys-devel/gcc sys-devel/make virtual/libc app-misc/ca-certificates app-arch/tar net-misc/curl"
    PKGS_REC="dev-libs/openssl sys-fs/e2fsprogs sys-apps/iproute2 app-admin/sudo dev-lang/python" ;;
  *)
    PKGS_REQ=""; PKGS_REC="" ;;
esac

pm_install() { # $1 = packages (may be empty)
  [ -n "$1" ] || return 0
  case "$PM" in
    apt-get) $SUDO apt-get update -qq && $SUDO apt-get install -y $1 ;;
    dnf) $SUDO dnf install -y $1 ;;
    pacman) $SUDO pacman -Sy --noconfirm --needed $1 ;;
    zypper) $SUDO zypper --non-interactive install $1 ;;
    apk) $SUDO apk add --no-cache $1 ;;
    xbps-install) $SUDO xbps-install -Sy $1 ;;
    emerge) $SUDO emerge --quiet $1 ;;
    *) echo "warning: no known package manager found; install manually: $1" >&2; return 1 ;;
  esac
}

if [ "$DRY_RUN" = 1 ]; then
  echo ">> dry-run: distro id='${ID:-unknown}' id_like='${ID_LIKE:-}' package-manager=${PM:-none}"
  echo ">> dry-run: would install required deps:    ${PKGS_REQ:-<none known>}"
  echo ">> dry-run: would install recommended deps: ${PKGS_REC:-<none known>}"
  echo ">> dry-run: would run: make -j$(nproc 2>/dev/null || echo 2) && make install PREFIX=$PREFIX"
  [ "$SKIP_FC" = 0 ] && echo ">> dry-run: would install Firecracker $FC_VER (checksum-verified) to $PREFIX/bin"
  [ "$WITH_IMAGE" = 1 ] && echo ">> dry-run: would build+import the verified Ubuntu image"
  echo ">> dry-run: would finish with: $PREFIX/bin/nanovm doctor"
  exit 0
fi

# --- locate the sources (checkout, release tarball, or download) ---------
SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" 2>/dev/null && pwd || echo "")
ROOT=""
if [ -n "$SCRIPT_DIR" ] && [ -f "$SCRIPT_DIR/../Makefile" ] && [ -f "$SCRIPT_DIR/../src/main.c" ]; then
  ROOT=$(CDPATH= cd -- "$SCRIPT_DIR/.." && pwd)
else
  echo ">> no NanoVM checkout found next to this script; downloading $REPO@$REF ..."
  WORK=$(mktemp -d)
  trap 'rm -rf "$WORK"' EXIT INT TERM
  if command -v git >/dev/null 2>&1; then
    git clone --depth 1 --branch "$REF" "https://github.com/$REPO.git" "$WORK/repo" 2>/dev/null \
      || { rm -rf "$WORK/repo"; git clone --depth 1 "https://github.com/$REPO.git" "$WORK/repo"; }
    ROOT="$WORK/repo"
  elif command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1; then
    URL="https://github.com/$REPO/archive/refs/heads/$REF.tar.gz"
    if command -v curl >/dev/null 2>&1; then curl -fsSL -o "$WORK/repo.tgz" "$URL"; else wget -q -O "$WORK/repo.tgz" "$URL"; fi
    tar -xzf "$WORK/repo.tgz" -C "$WORK"
    ROOT=$(dirname "$(find "$WORK" -maxdepth 2 -name Makefile | head -1)")
  else
    echo "error: need git, or curl/wget+tar, to download NanoVM." >&2
    echo "       Or clone it first: git clone https://github.com/$REPO.git && cd NanoVM && scripts/install.sh" >&2
    exit 1
  fi
  echo ">> building from downloaded sources in $ROOT"
fi
cd "$ROOT"

# --- dependencies ----------------------------------------------------------
if [ "$SKIP_DEPS" = 0 ]; then
  echo ">> installing required build dependencies (${PM:-unknown package manager}) ..."
  if ! pm_install "$PKGS_REQ"; then
    echo "error: required dependencies failed to install (see above)." >&2
    echo "       Install them manually, then re-run with --skip-deps:" >&2
    echo "         $PKGS_REQ" >&2
    exit 1
  fi
  echo ">> installing recommended runtime dependencies ..."
  pm_install "$PKGS_REC" || echo "warning: some recommended packages failed (OpenSSL headers / e2fsprogs / iproute2 / python3); NanoVM still installs, with reduced features. See doctor output." >&2
  # Refresh hash for newly installed tools in this shell.
  hash -r 2>/dev/null || true
fi

if ! command -v cc >/dev/null 2>&1 || ! command -v make >/dev/null 2>&1; then
  echo "error: a C compiler and make are required but not found." >&2
  echo "       Install the build dependencies above, or re-run without --skip-deps." >&2
  exit 1
fi

# --- build + install ---------------------------------------------------------
echo ">> building NanoVM (make -j$(nproc 2>/dev/null || echo 2)) ..."
make -j"$(nproc 2>/dev/null || echo 2)"
echo ">> installing to $PREFIX/bin ..."
if [ "$SYSTEM" = 1 ] && [ -n "$SUDO" ]; then
  $SUDO make install PREFIX="$PREFIX"
else
  make install PREFIX="$PREFIX"
fi
BIN="$PREFIX/bin/nanovm"
[ -x "$BIN" ] || { echo "error: install did not produce $BIN" >&2; exit 1; }

# --- Firecracker -------------------------------------------------------------
ARCH=$(uname -m)
if [ "$SKIP_FC" = 0 ]; then
  case "$ARCH" in
    x86_64|aarch64)
      echo ">> installing Firecracker $FC_VER (checksum-verified) ..."
      if [ "$SYSTEM" = 1 ] && [ -n "$SUDO" ]; then
        $SUDO sh scripts/install-firecracker.sh "$FC_VER" "$PREFIX" \
          || echo "warning: Firecracker install failed (network?); install it later with scripts/install-firecracker.sh" >&2
      else
        sh scripts/install-firecracker.sh "$FC_VER" "$PREFIX" \
          || echo "warning: Firecracker install failed (network?); install it later with scripts/install-firecracker.sh" >&2
      fi
      ;;
    *)
      echo "warning: arch '$ARCH' has no official Firecracker build; NanoVM is installed but VMs cannot boot until a firecracker binary exists (see nanovm doctor)." >&2 ;;
  esac
fi

# --- optional verified image ---------------------------------------------------
if [ "$WITH_IMAGE" = 1 ]; then
  if [ "$ARCH" = x86_64 ]; then
    echo ">> building the verified Ubuntu image (one-time download) ..."
    if sh scripts/make-ubuntu-fc.sh presets/ubuntu-fc; then
      "$BIN" import presets/ubuntu-fc \
        || echo "warning: image built but import failed (already imported? run: $BIN import presets/ubuntu-fc)" >&2
    else
      echo "warning: image build failed; see scripts/make-ubuntu-fc.sh output above" >&2
    fi
  else
    echo "warning: --with-image downloads an x86_64 image; skipped on $ARCH (build a preset for your arch with: $BIN preset init ./my-image)" >&2
  fi
fi

# --- report ----------------------------------------------------------------------
echo ""
echo ">> NanoVM installed: $BIN"
case ":$PATH:" in
  *":$PREFIX/bin:"*) ;;
  *) echo ">> NOTE: $PREFIX/bin is not on your PATH. Add it, e.g.:"; echo "     export PATH=\"$PREFIX/bin:\$PATH\"   # in ~/.profile or ~/.bashrc" ;;
esac
"$BIN" doctor || true
echo ""
echo ">> Next steps:"
if [ "$WITH_IMAGE" = 1 ]; then
  echo "   $BIN run -i --name demo ubuntu-fc"
else
  echo "   scripts/make-ubuntu-fc.sh presets/ubuntu-fc   # verified bootable image (x86_64)"
  echo "   $BIN import presets/ubuntu-fc"
  echo "   $BIN run -i --name demo ubuntu-fc"
fi
echo "   $BIN proxy preset apply claude-code   # optional: agent API allowlist + token swap"
echo "   $BIN ps -a                            # your (permanent) VMs"
