# NanoVM

**Docker-like MicroVMs on Firecracker — native C, local-only, no external libraries.**

NanoVM is a single C11 binary (libc + POSIX/Linux only — no libcurl, no JSON
library, no ncurses; the proxy's optional TLS MITM additionally links
OpenSSL when its headers are present at build time) that drives [Firecracker](https://firecracker-microvm.github.io/)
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
clone, and the proxy token-swap + MITM tests in `tests/run_tests.sh` (91 checks).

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

## Install (all Linux distros)

One command — from a checkout, or piped from anywhere (it downloads the
repo, installs build dependencies for your distro, builds, installs,
and fetches a checksum-verified Firecracker):

```sh
# from anywhere:
curl -fsSL https://raw.githubusercontent.com/FlowerDevelops/NanoVM/master/scripts/install.sh | sh
# …with flags:  curl -fsSL …/install.sh | sh -s -- --system --with-image

# or from a clone:
git clone https://github.com/FlowerDevelops/NanoVM.git && cd NanoVM
scripts/install.sh            # user install to ~/.local (default)
scripts/install.sh --system   # system install to /usr/local
scripts/install.sh --help     # all options
```

`install.sh` detects your package manager — **apt** (Debian/Ubuntu and
derivatives), **dnf/yum** (Fedora/RHEL), **pacman** (Arch),
**zypper** (openSUSE), **apk** (Alpine/musl), **xbps** (Void), or
**emerge** (Gentoo) — installs the compiler/toolchain plus recommended
runtime deps (OpenSSL headers for the HTTPS MITM, `debugfs`, curl,
iproute2, python3), builds with `make`, installs, and downloads
Firecracker to `<prefix>/bin`. Useful flags: `--prefix DIR`,
`--with-image` (also build + import the verified Ubuntu image),
`--no-firecracker`, `--skip-deps`, `--dry-run` (print the plan).
Re-running is safe. NanoVM itself then needs a virtualization-capable
host: check with `nanovm doctor` (`/dev/kvm`).

Windows is **not supported yet** (Firecracker/KVM is Linux-only); a
future path is WSL2 with nested virtualization — later.

Prefer doing it by hand? The Quickstart below is exactly what the
script automates.

## Quickstart

Prerequisites: a Linux host with hardware virtualization (or nested KVM),
a C compiler + `make`, `curl` or `wget`, `tar`, and `debugfs` (e2fsprogs —
needed for `net=vsock` and the apt fix below). Get the code and enter it:
`git clone <repo> && cd NanoVM`. Firecracker needs `/dev/kvm` readable +
writable: if permission is denied, `sudo usermod -aG kvm $USER`, log out/in,
and make sure VT-x/AMD-V is enabled in firmware. Do **not** run `nanovm`
itself under `sudo` — everything lives under your `$HOME` (a root-run VM is
invisible to your normal user). `sudo` is only used for tap networking.

```sh
make
scripts/install-firecracker.sh  # Firecracker is a separate binary (not bundled):
                                # downloads the official release to ~/.local/bin
./nanovm doctor                 # must say firecracker [OK] + /dev/kvm OK (exit 1 otherwise)

# A verified-bootable image (Firecracker CI kernel + Ubuntu ext4 rootfs):
scripts/make-ubuntu-fc.sh presets/ubuntu-fc
./nanovm import presets/ubuntu-fc

./nanovm run -i --name demo ubuntu-fc     # interactive serial console; Ctrl-C STOPS the VM
# demo is now stopped but still EXISTS (permanent, see below). Resume the
# same VM detached — running the same `run --name demo` again would fail
# with "already exists":
./nanovm start demo
./nanovm ps -a
./nanovm logs -f demo           # Ctrl-C leaves this VIEW only; VM keeps running
./nanovm console demo           # follow the serial log (read-only; typing does nothing, q leaves)
./nanovm stop demo
# A fresh VM with the same name:  ./nanovm rm demo && ./nanovm run --name demo ubuntu-fc
```

> **Ctrl-C means three different things:** `run -i` Ctrl-C **stops the VM**
> (there is no detach key, and Ctrl-C will not interrupt a guest program
> separately); `logs -f`/`console` Ctrl-C only leaves the view; foreground
> `proxy` Ctrl-C stops the proxy. There is no `nanovm exec` yet — detached
> VMs are driven via the console/`logs`, `share`, or (tap mode) raw `ssh`.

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

## Permanence — VMs are permanent until you delete them

A VM is real files, not a session: `~/.local/share/nanovm/vms/<name>/`
holds its own **writable rootfs copy, its own kernel/initrd copies**,
`vm.conf`, logs, and `snapshots/`. That means:

- **`stop`, `restart`, and host reboots never delete a VM.** A stopped VM
  (including one that was running when the host rebooted) is still there
  afterwards — `nanovm ps -a` shows it as `stopped`, and
  `nanovm start <vm>` cold-boots the *same disk* again. Guest memory is
  gone after a reboot unless you restore a snapshot, which is exactly
  what snapshots are for.
- **Deleting the source image cannot break a VM.** Kernel/initrd are
  copied into the VM at create/clone time (reflinked when possible), so
  `preset rm` only removes the image; VMs made from it keep working.
  (VMs created by older NanoVM versions are healed automatically: their
  kernel is localized on next `start`, or when the image is removed.)
- **Nothing auto-deletes or auto-starts.** There is no daemon, restart
  policy, or autostart: a rebooted host simply has all VMs stopped until
  you `start` them. Snapshots live inside the VM dir, so they are deleted
  (or wiped) together with the VM. Clones are independent copies —
  erasing the original does **not** erase clones made from it.
- **State dirs are owner-only** (`0700`/`0600`) by default.

The only ways a VM disappears are the ones you type: `nanovm rm <vm>`
(plain unlink) or `nanovm wipe <vm>` (secure erase) — see
[Uninstall & erase](#uninstall--erase-its-data) below.

## Commands (Docker words, MicroVM meaning)

| | |
|---|---|
| `preset init/import/ls/show/export/rm`, `images`, `import`, `rmi` | image store |
| `pull` | future API — explains itself, for now import local folders |
| `run [--name][--cpus][--memory][--net][--dry-run][-d\|-i] <image>` | create + start |
| `create`, `start`, `stop`, `restart`, `kill`, `rm [-f] [--wipe]` | lifecycle (`--wipe` = secure-erase instead of unlink) |
| `ps [-a] [-q\|--format table\|json]`, `inspect`, `logs [-f] [--tail N]`, `console`, `ssh`, `exec <vm> -- <cmd>` | observe / enter (`console` is read-only; `exec` runs in a running vsock VM and returns its exit code) |
| `clone <vm> <name>` | copy a stopped VM incl. disk+kernel (not `cp` — that word means file copy: use `share`) |
| `wipe <vm>`, `wipe --vms`, `wipe --all [--yes]` | secure-erase a VM / all VMs / all NanoVM data |
| `uninstall [--purge] [--yes]` | stop everything + remove installed binaries; `--purge` also erases all data |
| `snapshot create/ls/rm/restore/fork <vm> …` | Firecracker full snapshots (`fork` = new stopped VM from a snapshot's disk; `rm` secure-erases the RAM dump) |
| `proxy [start\|stop\|restart\|status\|preset ls\|apply]`, `net up/down <vm>` | egress proxy + tap; agent presets (see below) |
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
  rules (`*.example.com` supported; deny always wins), and
  `connect_ports=443,8443` (default **443 only**: `CONNECT` tunnels may
  target only these ports, so an allowed hostname can't be used to reach
  `host:22`/`host:2375`/…). Rules match the *checked* host: userinfo
  (`http://allowed@evil/`) is stripped before matching, and an absolute-form
  request's forwarded `Host:` header is rewritten to the checked authority.
- `secrets.conf` (**chmod 600**, host-only, never copied into a VM, preset or
  log) — lines `sub=FAKE_TOKEN=>REAL_TOKEN`. On plain-HTTP requests the proxy
  replaces fake tokens with real ones in the header block on the way out.
  The guest and anything inside it only ever see the fake values. A
  group/world-readable `secrets.conf` is **refused** (no substitutions load).
  Responses are filtered back (**real → fake**) so an upstream that echoes
  request headers can't hand the real token to the guest; plain-HTTP
  responses are re-framed as chunked (Content-Length dropped) to make that
  safe. Residual: chunked/1xx upstream responses get header filtering only.
- SSRF guard on resolved addresses: an allowed *hostname* that resolves to
  loopback/private/link-local (incl. `169.254.169.254` metadata, which is
  always refused) is denied — only a literal IP the operator allowlisted
  may be private. Connection children are capped (128) against floods.
- HTTPS goes through `CONNECT` tunnels: allow/deny and `connect_ports=`
  are enforced by hostname/port. With **`mitm=on`** (builds with OpenSSL
  headers — `nanovm doctor` reports it), the proxy terminates TLS for
  allowlisted hosts using a local CA (`~/.config/nanovm/mitm-ca.crt`,
  key 0600), swaps fake→real tokens inside, and re-encrypts upstream
  with certificate verification — so HTTPS agent APIs get credential
  injection too. Guests trust that CA via injection (system bundle +
  `SSL_CERT_FILE`/`NODE_EXTRA_CA_CERTS` env). Without MITM, tunnels stay
  end-to-end TLS and tokens inside cannot be swapped. Agent presets
  (next section) turn MITM on and wire all of this up.
- The proxy refuses to bind public addresses (it holds real tokens):
  loopback or RFC1918 only, unless `NANOVM_PROXY_ALLOW_PUBLIC=1`.

### Agent presets (Claude Code, Codex, OpenCode, Gemini, Copilot)

One command each side wires it all up — allowlist domains, fake-token
env vars in the guest, real-token placeholders on the host, and MITM
for HTTPS token swap:

```sh
# Guest VM: fake-token env + MITM CA baked in at create time.
# The host proxy for these agents is set up AUTOMATICALLY by
# create/run --agent, agent set, start, and snapshot fork (allowlist +
# secret placeholders + mitm=on; a running standalone proxy is restarted).
nanovm run -i --net vsock --agent claude-code,codex ubuntu-fc

# Manual equivalent (idempotent) + the one step you must do yourself:
nanovm proxy preset apply claude-code    # codex | opencode | gemini | copilot | dev
$EDITOR ~/.config/nanovm/secrets.conf    # replace PUT_REAL_*_HERE with real keys (chmod 600)
nanovm proxy restart                     # standalone daemon only; per-VM vsock
                                         # proxies load config fresh at VM start
```

Inside the guest, `ANTHROPIC_API_KEY=nv-fake-anthropic-key` (etc.) is
already exported via `/etc/profile.d/nanovm-agent.sh`; the proxy swaps
it for the real key in `secrets.conf` on the way out — for plain HTTP
headers *and* inside HTTPS when `mitm=on` (preset apply enables it).
The agent CLIs themselves are installed for you: binary agents
(Claude Code, Codex, OpenCode) are **fetched on the host at create /
`agent set` time and injected into the guest disk** (cached in
`~/.config/nanovm/agent-cache/`, so the guest downloads nothing); npm
agents (Gemini, Copilot) and any fetch failure fall back to an
in-guest first-boot installer via systemd `nanovm-agent-install`
(needs `--net vsock`/tap networking; logs:
`journalctl -u nanovm-agent-install`). Interactive starts wait until
the CLIs are actually present before handing you the shell. Agent VMs’
rootfs is grown (sparse) by the binary sizes + 512 MB at prep time —
the stock 300 MB image cannot fit a ~310 MB CLI binary, which would
otherwise land truncated and segfault.
`--agent` takes a comma list (repeatable flag too) and is recorded in
`vm.conf` — **per VM**: each VM gets exactly its own agents' env inside
its disk (shorthand: `nanovm create --name claudecode claude` uses
`ubuntu-fc` — or your only image — with `--agent claude-code`).
`--agent` without an explicit `--net` defaults to `vsock` (agents need
network). Change a
stopped VM's agents in place with `nanovm agent set <vm> <agents>`
(`""` clears; `nanovm agent show <vm>` lists them) instead of recreating
it. Note the split: guest env/CA are per-VM, but the host allowlist +
`secrets.conf` are global — apply each agent's host preset you use and
fill its real key, and restart a VM after editing secrets (its per-VM
proxy loads config at VM start). The `dev`
preset is proxy-only (npm/PyPI/Go/crates/distro archives, no tokens).
Per-agent domains/env vars are listed by `nanovm proxy preset ls`,
documented in [`presets/agents/README.md`](presets/agents/README.md)
(with matching `*.conf` reference fragments), and defined once in
`src/agents.c`. Caveat: tools that only trust built-in WebPKI roots
ignore the injected CA — see that README's trust notes.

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

## Uninstall & erase its data

Uninstalling and erasing are **separate on purpose**: removing the binaries
keeps your permanent VMs (a reinstall resumes them); erasing destroys data
whether or not the binaries stay.

| Goal | Command |
|---|---|
| Remove binaries only (data kept) | `make uninstall` · or `nanovm uninstall` (installed layout) · or `scripts/uninstall.sh` |
| Secure-erase ONE VM (disk+snapshots+logs overwritten, then removed) | `nanovm wipe <vm>` · or `nanovm rm --wipe <vm>` |
| Secure-erase an image | `nanovm preset rm <image> --wipe` (alias `rmi --wipe`) |
| Secure-erase ALL VMs (images kept) | `nanovm wipe --vms --yes` |
| Erase EVERYTHING (VMs, images, config, `secrets.conf`) | `nanovm wipe --all --yes` · or `make purge` |
| Plain (fast, unlink-only) delete | `nanovm rm <vm>` / `nanovm preset rm <image>` |

`wipe --all`/`wipe --vms` stop every VM and the proxy first, require
confirmation (`--yes`, or type `yes` interactively — a non-interactive run
without `--yes` refuses), and refuse absurd target paths. `uninstall`
stops running VMs/proxy before removing `nanovm`, `nanovm-bridge`, and
`nanovm-share` from `<prefix>/bin`; `--purge` erases all data first.
`make purge` runs `scripts/uninstall.sh --with-data --yes` (honors
`NANOVM_HOME`/`NANOVM_CONFIG`; add `--remove-firecracker` to also remove
`~/.local/bin/firecracker`, which is a separate binary NanoVM never bundled).

Honest limits of "secure": `wipe` overwrites the VM's own files (allocated
extents) and fsyncs before unlinking — but plain copies share reflink
extents with their source image (writes are copy-on-write, so wiping one
never corrupts the other), and no userspace tool can guarantee erasure on
SSDs/flash (wear leveling) or against filesystem/OS snapshots taken
outside NanoVM. Clones are separate copies: wipe the clone too if its
data must go. `nanovm doctor` prints the exact data/config/binary paths
and VM/image counts on your machine.

## Troubleshooting guest quirks

The Ubuntu CI image is *minimized*, which surprises people:

- `lsblk` showing only a 300M `vda` is normal: the image is one whole-disk
  ext4 filesystem (no partitions), and it's the only disk Firecracker attaches.
  It is also **fixed-size** — NanoVM has no resize command; to grow a VM,
  build a larger ext4 rootfs (see `scripts/make-ubuntu-fc.sh`) and recreate.
- `sudo: command not found`, no `htop`/`btop`: you're already root in the
  guest, and the minimized image only ships a small package set. Run
  `apt-get …` directly (no `sudo` prefix) as your first commands.
- `apt` failing with `flAbsPath on /var/lib/dpkg/status failed`: the
  minimized image ships *no* dpkg status file. NanoVM's vsock guest prep
  creates an empty (valid) one at VM create; `scripts/make-ubuntu-fc.sh`
  does the same for fresh images. On an existing VM: `touch
  /var/lib/dpkg/status && apt-get update` (as root) fixes it — note
  `dpkg -l` will look empty afterwards (fresh status file; expected), and
  this does not fix networking: a `net=none` VM is still offline, recreate
  with `--net vsock` (and an `allow=` rule — default policy denies all;
  see `examples/config/proxy.conf.example`).
- Blank console / kernel panic right after boot: run `nanovm logs -f <vm>`
  (detached VMs log to `<vm-dir>/serial.log`). Panics about mounting
  `/dev/vda` or missing init usually mean the wrong kernel pair (must be
  ELF with ext4+virtio built in — check `file vmlinux`) or a rootfs
  without `/sbin/init`.
- After a host reboot, `ps -a` shows your VMs `stopped` — that is correct,
  not data loss (see Permanence). `nanovm start <vm>` resumes the same disk.

## Snapshots — what works, what Firecracker forbids

`snapshot create` pauses the VM (`PATCH /vm {"state":"Paused"}` — the old
`InstancePause` action was removed in FC 1.12), writes a full snapshot
(state + guest memory), copies the disk while paused, and resumes.
`snapshot restore` is **in-place** (VM stopped): it replaces the VM's disk
with the snapshot's copy *at the same path* and `PUT /snapshot/load`s with
`resume_vm:true`. Restoring under a *different* VM name (`--as`) is refused
with an explanation: FC snapshots record the absolute disk path inside a
CRC64-protected state file, and FC 1.12's `snapshot-editor` cannot rewrite
it (verified by experiment). Use `snapshot fork <vm> <snap> <new-vm>` for a
fresh, stopped VM from the snapshot-time disk instead (`clone` copies the
VM's *current* disk). In-place restore resumes the guest running, and the
pre-restore disk is kept as a backup until the load succeeds.

## Build & test

```sh
make            # cc -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror …
make install    # PREFIX=~/.local → ~/.local/bin/nanovm (DESTDIR= staging supported)
make uninstall  # remove those binaries only; data/VMs kept (make purge = + erase all data)
make test       # tests/run_tests.sh — 91 checks, no KVM/Firecracker needed
                # (needs python3 + curl for the proxy tests)
```

Core NanoVM links only libc and POSIX/Linux headers (sockets,
`fork`/`exec`, termios, ioctls for reflink copies); the one optional
dependency is OpenSSL (`-lssl -lcrypto`), auto-detected for the proxy
MITM (`WITH_OPENSSL=0` disables it). The test suite
covers preset import/export, VM create/clone/ps/rm, dry-run Firecracker
plans, `pull`'s API-later behaviour, the proxy (token swap visible upstream,
absent fake token, no real token in logs, deny → 403, HTTPS MITM swap when
OpenSSL is present), agent preset apply, and a TUI smoke test under a pty.

Check the allowlist without sending traffic: `nanovm proxy test <host>`
(exit 0 = allowed), and `nanovm proxy status` summarizes policy, rule and
token-substitution counts (never the secret values).

## Releases (PGP-signed)

```sh
scripts/publish-release.sh 0.2.0            # dry-run: prints the whole publish plan
scripts/publish-release.sh 0.2.0 --execute  # bump+commit+test+sign+tag+CI+upload+verify
make release        # = scripts/release.sh (build+sign only) → dist/nanovm-<ver>.tar.gz
                    #   + SHA256SUMS + detached PGP signatures (.asc)
```

The maintainer's PGP private key **never leaves their own machine** — it is
never uploaded to GitHub/CI. Local signing is authoritative; CI (on
`vX.Y.Z` tags) only tests and publishes clearly-labelled *unsigned*
artifacts, and the maintainer uploads the signed files themselves.

**Release signing key (public):** fingerprint
`1B38399B7B799B71F01DE258635AD649FC389D5F`
([keys.openpgp.org](https://keys.openpgp.org/vks/v1/by-fingerprint/1B38399B7B799B71F01DE258635AD649FC389D5F),
copy in [`keys/nanovm-release-signing.asc`](keys/nanovm-release-signing.asc)).
**Check both copies:** import the key from the repo file *and* fetch it
from keys.openpgp.org, confirm both show the pinned fingerprint, then
verify both detached signatures (`*.tar.gz.asc` and `SHA256SUMS.asc`)
and the checksum. `scripts/install-release.sh` does all of this for
you (pinned fingerprint enforced; keyserver cross-check when online)
before building. Full guide: [`RELEASING.md`](RELEASING.md). With no
secret key present the build still produces a checksum-only tarball and
warns loudly; `NANOVM_REQUIRE_SIGN=1` makes unsigned releases fail.

## Layout

```
src/main.c     CLI dispatch, doctor, net, completion
src/util.c     paths (~/.local/share/nanovm), reflink copy, names
src/preset.c   preset.conf parse/write, import/export/init/list
src/fc.c       Firecracker launch (pty/file stdio) + unix-socket HTTP client
src/vm.c       VM lifecycle, console pump, snapshots, clone, logs
src/proxy.c    HTTP proxy: rules, token substitution, CONNECT tunnels,
               optional OpenSSL TLS MITM, agent preset apply
src/agents.c   built-in agent presets (domains + fake-token env vars)
src/tui.c      raw-terminal dashboard (ANSI escapes, termios)
presets/       preset format + examples (alpine-minimal skeleton, ubuntu-fc);
               agents/ — per-agent preset reference fragments + README
keys/          release signing PUBLIC key (fingerprint pinned in RELEASING.md)
scripts/       make-ubuntu-fc.sh — build the verified bootable image;
               uninstall.sh — remove binaries (+ optionally erase all data)
tests/         run_tests.sh
```

## Roadmap (deliberately later)

- **Your API** for `nanovm pull` (serve preset folders over HTTP; NanoVM's
  format is ready for it).
- Proxy TLS MITM exists as an *option* (OpenSSL build, `mitm=on`) for
  HTTPS credential injection; making it default-on or dependency-free
  remains an open decision.
- vsock guest↔host channel, `exec` via a guest agent, aarch64 images
  (arch field + host-Firecracker matching already modelled).
