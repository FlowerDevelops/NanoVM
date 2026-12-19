# NanoVM

**Docker-like MicroVMs on Firecracker — native C, local-only, no external libraries.**

NanoVM is a single C11 binary (libc + POSIX/Linux only — no libcurl, no JSON
library, no ncurses) that drives [Firecracker](https://firecracker-microvm.github.io/)
MicroVMs the way Docker drives containers: familiar commands, an image/preset
store on your disk, per-VM disk copies, snapshots, and a terminal dashboard —
plus things Docker doesn't have for VMs, like full-memory snapshots you can
restore in a blink and an egress proxy that keeps your real API tokens out of
the guest entirely.

```
nanovm run -i --name demo ubuntu-fc     # boots in well under a second
#   Welcome to Ubuntu 22.04.4 LTS ... root@ubuntu-fc-uvm:~#
```

Verified end-to-end on this machine: Firecracker 1.12.1 + NanoVM booting
Ubuntu 22.04 (Firecracker CI kernel + ext4 rootfs) to a serial root shell,
interactive console commands, snapshot → stop → in-place restore → resumed VM,
clone, and the proxy token-swap test in `tests/run_tests.sh` (25/25 checks).

## Design

```
┌────────────────────────────── host (you) ──────────────────────────────┐
│  nanovm (one C binary, no daemon)                                      │
│    ├─ CLI ── presets/images ── vms ── Firecracker API (unix socket)    │
│    ├─ TUI (raw ANSI terminal, hand-rolled)                             │
│    └─ MicroVM Proxy ───────────── real tokens live ONLY here            │
└───────────────┬──────────────────────────────────────┬─────────────────┘
                │  fc.sock (HTTP over unix socket)     │  tap link
        ┌───────▼────────┐               guest sets http_proxy ──▼──┐
        │  Firecracker   │                                          │
        │  ├─ vmlinux    │        Internet ◀── Proxy ◀── MicroVM    │
        │  └─ rootfs.ext4│        (allow/deny lists, fake→real       │
        └────────────────┘         token substitution, CONNECT       │
                                   tunnels for HTTPS)                │
└────────────────────────────────────────────────────────────────────┘
```

- **Backend:** Firecracker subprocess (`$NANOVM_FIRECRACKER` or `firecracker`
  on PATH), configured over its Unix-socket HTTP API with a hand-written
  client in C. Firecracker is the lightest real MicroVM hypervisor
  (~125 ms-class boots, minimal devices) — QEMU would be far heavier.
- **Local-only by default:** no daemon, no cloud, no listening server except
  the proxy (loopback/private binds only). State lives in
  `~/.local/share/nanovm` (`images/`, `vms/`), config in
  `~/.config/nanovm`. Override with `NANOVM_HOME` / `NANOVM_CONFIG`.
- **Presets = images:** a folder with `preset.conf` (key=value, see
  `presets/README.md`), an ELF `vmlinux`, and an ext4 `rootfs.ext4`.
  `nanovm import <folder>` copies it into the image store (reflink when the
  filesystem supports it); each VM then gets its own writable rootfs copy —
  the Docker image→container model.
- **Download other's presets / API: later, by design.** `nanovm pull` prints
  this honestly and exits non-zero; today you import a folder you obtained
  however you like (`nanovm preset export` makes sharing folders easy).
  Your future API only needs to serve these preset folders.

## Quickstart

```sh
make
scripts/install-firecracker.sh  # Firecracker is a separate binary (not bundled):
                                # downloads the official release to ~/.local/bin
./nanovm doctor                 # check firecracker + /dev/kvm

# A verified-bootable image (Firecracker CI kernel + Ubuntu ext4 rootfs):
scripts/make-ubuntu-fc.sh presets/ubuntu-fc
./nanovm import presets/ubuntu-fc

./nanovm run -i --name demo ubuntu-fc     # interactive serial console; Ctrl-C stops
# …or detached:
./nanovm run --name demo ubuntu-fc
./nanovm ps -a
./nanovm logs -f demo
./nanovm console demo           # follow the serial log (read-only)
./nanovm stop demo
```

Make your own preset:

```sh
./nanovm preset init ./my-image       # scaffolds preset.conf + README
# put vmlinux (ELF, ext4+virtio built in) and rootfs.ext4 (real /sbin/init) in it
./nanovm import ./my-image
./nanovm run --name mine my-image
```

> ⚠️ The kernel must be an **ELF** `vmlinux` with ext4 and virtio-block
> built in. Most distro kernels are bzImages with drivers as modules and
> their initramfs often lacks ext4 (verified the hard way with Alpine).
> `scripts/make-ubuntu-fc.sh` downloads a pair known to work.

## Commands (Docker words, MicroVM meaning)

| | |
|---|---|
| `preset init/import/ls/show/export/rm`, `images`, `import`, `rmi` | image store |
| `pull` | future API — explains itself, for now import local folders |
| `run [--name][--cpus][--memory][--net][--dry-run][-d\|-i] <image>` | create + start |
| `create`, `start`, `stop`, `restart`, `kill`, `rm [-f]` | lifecycle |
| `ps [-a]`, `inspect`, `logs [-f]`, `console`, `ssh` | observe / enter |
| `clone <vm> <name>` | copy a stopped VM incl. disk |
| `snapshot create/ls/rm/restore <vm> …` | Firecracker full snapshots |
| `proxy [start\|stop\|status]`, `net up/down <vm>` | egress proxy + tap |
| `tui` | raw-terminal dashboard: `j/k` move, `s` start, `x` stop, `c` console, `p` proxy, `d` delete, `q` quit |
| `doctor`, `completion bash` | diagnostics, shell completion |

Extras Docker-for-VMs usually lacks: `snapshots` (memory + disk, restore =
instant resume), `run --dry-run` (prints the exact Firecracker API plan),
per-VM `inspect` with live pid/cpu ticks, and preset `export` for sharing.

## The MicroVM Proxy (your token design)

```
Internet ◀── MicroVM Proxy (host only: real tokens, rules) ◀── MicroVM (fake tokens only)
```

The guest is pointed at the host proxy (`http_proxy=http://HOST:3128` inside
the guest). The proxy, in `~/.config/nanovm/`:

- `proxy.conf` — `listen=`, `default=deny|allow`, `allow=`/`deny=` domain
  rules (`*.example.com` supported; deny always wins).
- `secrets.conf` (**chmod 600**, host-only, never copied into a VM, preset or
  log) — lines `sub=FAKE_TOKEN=>REAL_TOKEN`. On plain-HTTP requests the proxy
  replaces fake tokens with real ones in the header block on the way out.
  The guest and anything inside it only ever see the fake values.
- HTTPS goes through `CONNECT` tunnels: allow/deny is enforced by hostname,
  and the tunnel is end-to-end TLS — so tokens **inside** TLS cannot be
  swapped without MITM (which would need a TLS stack; NanoVM has none by
  design). For HTTPS APIs needing credential injection, run the guest's
  traffic to the proxy as plain HTTP where possible, or terminate TLS with
  a dedicated tool in front of the proxy later. This limitation is real and
  documented, not hidden.
- The proxy refuses to bind public addresses (it holds real tokens):
  loopback or RFC1918 only, unless `NANOVM_PROXY_ALLOW_PUBLIC=1`.

Networking models:

- **`net=vsock` (recommended, rootless):** no tap, no `/dev/tun`, no sudo.
  NanoVM injects a tiny guest agent (`nanovm-bridge`, built by `make`) into
  the VM rootfs at create time (via `debugfs` — no mounting). It listens on
  guest `127.0.0.1:3128` and forwards each connection over virtio-vsock to
  a host-side proxy listener (a Unix socket Firecracker forwards to). Apt
  and shell proxy env are preconfigured inside the guest. Just run:
  `nanovm run -i --net vsock --name demo ubuntu-fc`, then inside the guest
  `curl http://example.com` (if your `proxy.conf` allows it) just works.
  The same injection also creates the missing `/var/lib/dpkg/status` on
  minimized images (see Troubleshooting).
- **`net=proxy`/`tap`:** guest NIC attaches to a host **tap** device
  (`nanovm net up <vm>` runs `sudo ip tuntap …` via exec — no shell, so
  config values can't inject commands; the VM config needs `tap=`,
  `host_ip=`, `guest_ip=`). Needs `/dev/tun` + CAP_NET_ADMIN on the host.
- **`net=none`** (default): no network at all.

## Sharing folders with a guest (on demand, off by default)

Nothing is shared automatically. For a running `net=vsock` VM you can copy
files/folders in and out explicitly over the vsock channel:

```sh
nanovm share ls   <vm> [guest-dir]
nanovm share push <vm> <local-file-or-dir> <guest-dir>   # recursive
nanovm share pull <vm> <guest-path> <local-file-or-dir>  # recursive
# e.g. nanovm share push demo ~/notes /srv/shared
#      nanovm share pull demo /srv/shared/notes ./notes-backup/
```

This transfers copies (not a live mount/sync): guest changes don't appear on
the host until you `pull`, and vice versa. VMs created before the share agent
existed need recreating with `--net vsock` to gain it.

## Troubleshooting guest quirks

The Ubuntu CI image is *minimized*, which surprises people:

- `lsblk` showing only a 300M `vda` is normal: the image is one whole-disk
  ext4 filesystem (no partitions), and it's the only disk Firecracker attaches.
- `sudo: command not found`, no `htop`/`btop`: you're already root in the
  guest, and the minimized image only ships a small package set.
- `apt` failing with `flAbsPath on /var/lib/dpkg/status failed`: the
  minimized image ships *no* dpkg status file. NanoVM's vsock guest prep
  creates an empty (valid) one at VM create; `scripts/make-ubuntu-fc.sh`
  does the same for fresh images. On an existing VM: `touch
  /var/lib/dpkg/status && apt-get update` (as root) fixes it.

## Snapshots — what works, what Firecracker forbids

`snapshot create` pauses the VM (`PATCH /vm {"state":"Paused"}` — the old
`InstancePause` action was removed in FC 1.12), writes a full snapshot
(state + guest memory), copies the disk while paused, and resumes.
`snapshot restore` is **in-place** (VM stopped): it replaces the VM's disk
with the snapshot's copy *at the same path* and `PUT /snapshot/load`s with
`resume_vm:true`. Restoring under a *different* VM name (`--as`) is refused
with an explanation: FC snapshots record the absolute disk path inside a
CRC64-protected state file, and FC 1.12's `snapshot-editor` cannot rewrite
it (verified by experiment). Use `clone` for a fresh VM from snapshot-time
disk contents instead.

## Build & test

```sh
make            # cc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror …
make install    # PREFIX=~/.local → ~/.local/bin/nanovm
make test       # tests/run_tests.sh — 25 checks, no KVM/Firecracker needed
```

No external libraries are linked: only libc and POSIX/Linux headers
(sockets, `fork`/`exec`, termios, ioctls for reflink copies). The test suite
covers preset import/export, VM create/clone/ps/rm, dry-run Firecracker
plans, `pull`'s API-later behaviour, the proxy (token swap visible upstream,
absent fake token, no real token in logs, deny → 403), and a TUI smoke test
under a pty.

Check the allowlist without sending traffic: `nanovm proxy test <host>`
(exit 0 = allowed), and `nanovm proxy status` summarizes policy, rule and
token-substitution counts (never the secret values).

## Releases (PGP-signed)

```sh
make release        # = scripts/release.sh → dist/nanovm-<ver>.tar.gz
                    #   + SHA256SUMS + detached PGP signatures (.asc)
```

The maintainer's PGP private key **never leaves their own machine** — it is
never uploaded to GitHub/CI. Local signing is authoritative; CI (on
`vX.Y.Z` tags) only tests and publishes clearly-labelled *unsigned*
artifacts, and the maintainer uploads the signed files themselves. Users
verify with `gpg --verify` + `scripts/install-release.sh`, which checks
both signature and checksum before building. Full guide:
[`RELEASING.md`](RELEASING.md). With no secret key present the build still
produces a checksum-only tarball and warns loudly; `NANOVM_REQUIRE_SIGN=1`
makes unsigned releases fail.

## Layout

```
src/main.c     CLI dispatch, doctor, net, completion
src/util.c     paths (~/.local/share/nanovm), reflink copy, names
src/preset.c   preset.conf parse/write, import/export/init/list
src/fc.c       Firecracker launch (pty/file stdio) + unix-socket HTTP client
src/vm.c       VM lifecycle, console pump, snapshots, clone, logs
src/proxy.c    HTTP proxy: rules, token substitution, CONNECT tunnels
src/tui.c      raw-terminal dashboard (ANSI escapes, termios)
presets/       preset format + examples (alpine-minimal skeleton, ubuntu-fc)
scripts/       make-ubuntu-fc.sh — build the verified bootable image
tests/         run_tests.sh
```

## Roadmap (deliberately later)

- **Your API** for `nanovm pull` (serve preset folders over HTTP; NanoVM's
  format is ready for it).
- TLS-terminating proxy mode for HTTPS credential injection (needs an
  explicit decision: a TLS tool/library is out of scope for v1's "no
  external libraries" rule).
- vsock guest↔host channel, `exec` via a guest agent, aarch64 images
  (arch field + host-Firecracker matching already modelled).
