#!/bin/sh
# Build a *bootable* NanoVM image bundle using the Firecracker project's own
# CI kernel (ELF, ext4+virtio built in) and Ubuntu ext4 rootfs.
# This is the exact pair verified to boot to a root shell through NanoVM.
#
# Usage: scripts/make-ubuntu-fc.sh <dest-folder>   (default: presets/ubuntu-fc)
# Requires: curl (or wget)
set -eu

DEST=${1:-presets/ubuntu-fc}
S3="https://s3.amazonaws.com/spec.ccfc.min"
mkdir -p "$DEST"

DL() { if command -v curl >/dev/null; then curl -fsSL -o "$1" "$2"; else wget -q -O "$1" "$2"; fi; }

# Pinned to the exact kernel verified to boot with this rootfs through NanoVM.
# (Firecracker docs/getting-started.md shows how to discover the very latest
# CI kernel via an S3 listing if you prefer the newest.)
KERNEL_URL="$S3/firecracker-ci/20261216-389b9d58e0cc-0/x86_64/vmlinux-6.1.188"
ROOTFS_URL="$S3/firecracker-ci/v1.8/x86_64/ubuntu-22.04.ext4"

echo ">> kernel:  $KERNEL_URL"
echo ">> rootfs:  $ROOTFS_URL"
DL "$DEST/vmlinux" "$KERNEL_URL"
DL "$DEST/rootfs.ext4" "$ROOTFS_URL"

# The FC CI Ubuntu image is "minimized": /var/lib/dpkg/status is missing,
# which makes apt fail with flAbsPath errors. Create an empty (valid) one.
if command -v debugfs >/dev/null; then
  EMPTY=$(mktemp); : > "$EMPTY"
  debugfs -w -R "write $EMPTY /var/lib/dpkg/status" "$DEST/rootfs.ext4" >/dev/null 2>&1 || true
  rm -f "$EMPTY"
fi

if [ ! -f "$DEST/preset.conf" ]; then
cat > "$DEST/preset.conf" <<'EOF'
name=ubuntu-fc
description=Ubuntu 22.04 (Firecracker CI ext4) on Firecracker CI kernel — boots to serial root shell
arch=x86_64
kernel=vmlinux
initrd=
rootfs=rootfs.ext4
vcpu=2
memory_mb=1024
cmdline=console=ttyS0 reboot=k panic=1 pci=off
net=none
tap=
host_ip=
guest_ip=
proxy_port=3128
ssh_port=22
ssh_user=root
EOF
fi

echo "done: $DEST/{vmlinux,rootfs.ext4,preset.conf}"
echo "next: nanovm import $DEST && nanovm run -i --name demo ubuntu-fc"
echo "      (Ubuntu rootfs: automatic root login on ttyS0, then a root shell)"
