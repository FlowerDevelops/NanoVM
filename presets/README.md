# NanoVM presets

A **preset** (also called an *image*) is one folder:

```
my-image/
  preset.conf      # key=value config (see below)
  vmlinux          # Firecracker-compatible guest kernel
  rootfs.ext4      # guest root filesystem disk image (root device /dev/vda)
  initrd           # optional
  README-NANOVM.txt
```

Import it, then run it — Docker-style:

```
nanovm import ./my-image
nanovm images
nanovm run --name demo my-image
nanovm console demo        # or: nanovm run -i --name demo my-image
nanovm stop demo
```

Sharing today (local-only): `nanovm preset export <name> <folder>`,
hand over the folder (USB, file share, …), the other side runs
`nanovm import <folder>`. The future API ("download other's presets")
only has to serve these same folders — see `nanovm pull`.

## preset.conf format

`key=value` lines, `#` comments, no JSON needed:

| key | meaning | default |
|---|---|---|
| `name` | image name (letters/digits/`. _ -`) | folder basename |
| `description` | free text | |
| `arch` | `x86_64` (host arch must match your Firecracker build) | `x86_64` |
| `kernel` | kernel file, relative to the folder or absolute | `vmlinux` |
| `initrd` | optional initramfs file | *(none)* |
| `rootfs` | root disk image, relative or absolute | `rootfs.ext4` |
| `vcpu` | virtual CPUs | `1` |
| `memory_mb` | guest RAM in MiB | `512` |
| `cmdline` | kernel command line | `console=ttyS0 reboot=k panic=1 pci=off root=/dev/vda ro init=/sbin/init` |
| `net` | `none` \| `vsock` (rootless guest→host proxy) \| `proxy`/`tap` (needs tap) | `none` |
| `tap` | host tap device name (for `proxy`/`tap`) | |
| `host_ip` | host side of the tap link, e.g. `172.31.0.1/24` | |
| `guest_ip` | guest IP on that link, e.g. `172.31.0.2/24` | |
| `proxy_port` | MicroVM Proxy port | `3128` |
| `ssh_user`, `ssh_port` | used by `nanovm ssh` when `guest_ip` is set | `root`, `22` |

## Guest requirements (Firecracker)

The kernel must have been built for Firecracker-style virtual hardware:
`CONFIG_SERIAL_8250_CONSOLE=y`, virtio PCI/block/console enabled, and
the rootfs must contain an `/sbin/init` that works headless on
`/dev/vda` (ext4 root). Standard distro cloud images (qcow2) are *not*
Firecracker rootfs images, and neither are most distro installer kernels
(bzImage with drivers as modules, no ext4 in the initramfs). The kernel
must be an ELF `vmlinux` with ext4 + virtio-block built in — see
`scripts/make-ubuntu-fc.sh`, which downloads a verified-working pair
(Firecracker CI kernel + Ubuntu ext4 rootfs) into a preset folder.
