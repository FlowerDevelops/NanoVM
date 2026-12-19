#!/bin/sh
# Uninstall NanoVM: remove the installed binaries, optionally erase all
# NanoVM data (VMs, images, snapshots, logs, proxy config + secrets).
#
#   scripts/uninstall.sh [--prefix DIR] [--with-data] [--remove-firecracker]
#                        [--yes] [--dry-run]
#
# Default (no flags): stop running VMs + the proxy, remove the binaries
# from $PREFIX/bin. Data in $NANOVM_HOME / $NANOVM_CONFIG is KEPT, so a
# later reinstall resumes the same permanent VMs.
# --with-data: secure-erase ALL data first (asks for confirmation unless
# --yes; refuses in non-interactive shells without --yes).
# --remove-firecracker: also remove ~/.local/bin/firecracker (the binary
# scripts/install-firecracker.sh installed). Nothing else is touched.
set -eu

PREFIX=${PREFIX:-"$HOME/.local"}
WITH_DATA=0
REMOVE_FC=0
YES=0
DRY_RUN=0
while [ $# -gt 0 ]; do
  arg=$1; shift
  case "$arg" in
    --with-data|--purge) WITH_DATA=1 ;;
    --remove-firecracker) REMOVE_FC=1 ;;
    --yes|-y) YES=1 ;;
    --dry-run) DRY_RUN=1 ;;
    --prefix)
      [ $# -ge 1 ] || { echo "error: --prefix needs a value" >&2; exit 2; }
      PREFIX=$1; shift ;;
    --prefix=*) PREFIX=${arg#--prefix=} ;;
    -h|--help)
      sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
      exit 0 ;;
    *) echo "error: unknown argument '$arg' (try --help)" >&2; exit 2 ;;
  esac
done

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DATA=${NANOVM_HOME:-"$HOME/.local/share/nanovm"}
CONFIG=${NANOVM_CONFIG:-"$HOME/.config/nanovm"}
BIN="$PREFIX/bin/nanovm"
[ -x "$BIN" ] || BIN="$ROOT/nanovm"

echo ">> NanoVM uninstall"
echo "   binaries: $PREFIX/bin/nanovm{,-bridge,-share}"
echo "   data:     $DATA"
echo "   config:   $CONFIG"

if [ "$DRY_RUN" = 1 ]; then
  echo ">> dry-run: would stop VMs/proxy, remove the binaries above"
  [ "$WITH_DATA" = 1 ] && echo ">> dry-run: would secure-erase ALL data in the two dirs above"
  [ "$REMOVE_FC" = 1 ] && echo ">> dry-run: would remove $HOME/.local/bin/firecracker"
  exit 0
fi

# --- stop everything (never leave orphaned Firecracker/proxy behind) ---
if [ -x "$BIN" ]; then
  "$BIN" proxy stop >/dev/null 2>&1 || true
  if [ -d "$DATA/vms" ]; then
    for d in "$DATA"/vms/*/; do
      [ -d "$d" ] || continue
      name=$(basename "$d")
      "$BIN" stop "$name" >/dev/null 2>&1 || true
    done
  fi
else
  echo "warning: no nanovm binary found at $PREFIX/bin/nanovm or $ROOT/nanovm;" >&2
  echo "warning: cannot stop VMs gracefully — any running Firecracker will be orphaned." >&2
fi

# --- erase data (opt-in, confirmed) --------------------------------------
if [ "$WITH_DATA" = 1 ]; then
  for p in "$DATA" "$CONFIG"; do
    case "$p" in
      /|"$HOME"|""|.*) echo "error: refusing to erase suspicious path '$p'" >&2; exit 1 ;;
    esac
  done
  if [ -x "$BIN" ]; then
    # The binary stops VMs, secure-erases every VM/image, then the
    # data + config roots, with its own path guards.
    if [ "$YES" = 1 ]; then
      NANOVM_HOME="$DATA" NANOVM_CONFIG="$CONFIG" "$BIN" wipe --all --yes
    else
      NANOVM_HOME="$DATA" NANOVM_CONFIG="$CONFIG" "$BIN" wipe --all
    fi
  else
    [ "$YES" = 1 ] || { echo "error: --with-data needs --yes when no nanovm binary is available" >&2; exit 1; }
    echo "warning: no nanovm binary; plain rm -rf (NOT a secure erase)" >&2
    rm -rf "$DATA" "$CONFIG"
  fi
fi

# --- remove binaries -------------------------------------------------------
rm -f "$PREFIX/bin/nanovm" "$PREFIX/bin/nanovm-bridge" "$PREFIX/bin/nanovm-share"
echo ">> removed $PREFIX/bin/nanovm{,-bridge,-share}"

if [ "$REMOVE_FC" = 1 ]; then
  rm -f "$HOME/.local/bin/firecracker"
  echo ">> removed $HOME/.local/bin/firecracker"
fi

if [ "$WITH_DATA" = 1 ]; then
  echo ">> all NanoVM data erased ($DATA, $CONFIG)"
else
  echo ">> data kept: $DATA and $CONFIG"
  echo ">> erase it later with: nanovm wipe --all --yes   (needs a nanovm binary)"
  echo ">> or delete those two directories by hand."
fi
echo ">> uninstall complete"
