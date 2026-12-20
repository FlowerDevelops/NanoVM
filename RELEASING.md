# Releasing NanoVM (PGP-signed, key stays local)

Maintainer flow for producing signed releases, and how users verify them.

## Trust model — read this first

**The maintainer's PGP private key never leaves the maintainer's machine.**
It is never uploaded to GitHub Actions secrets, never imported into CI, and
never sent to any third party. A long-lived signing key in a CI secret store
means the CI platform (and every action/runner in the workflow) could
exfiltrate it — that trade is not worth the automation convenience.

Instead:

- **Local signing is authoritative.** The maintainer runs
  `scripts/release.sh` on their own machine; GPG signs there; only the
  finished tarball, checksums, and `.asc` signatures are uploaded.
- **CI is a convenience mirror only.** Pushing a `vX.Y.Z` tag runs tests and
  builds *unsigned* artifacts (`.github/workflows/release.yml` sets
  `NANOVM_SIGN=none`). The release page says so explicitly. Users must
  verify against the maintainer-signed `SHA256SUMS.asc`, not the CI upload.
- **Uploading public artifacts is not key custody.** Using `gh release
  upload` (or the web UI) to publish already-signed files exposes nothing
  secret — GitHub sees the same public bytes every user downloads.

## Release signing key (public)

- **Fingerprint:** `1B38 399B 7B79 9B71 F01D E258 635A D649 FC38 9D5F`
  (no-spaces: `1B38399B7B799B71F01DE258635AD649FC389D5F`)
- **Key ID:** `635AD649FC389D5F` — **UID:** `NanoVM Releases <nanovm@flowerdev.nl>`
- **Keyserver:** <https://keys.openpgp.org/vks/v1/by-fingerprint/1B38399B7B799B71F01DE258635AD649FC389D5F>
  (also findable via `keys.openpgp.org` search for `nanovm@flowerdev.nl`)
- **In this repo:** [`keys/nanovm-release-signing.asc`](keys/nanovm-release-signing.asc),
  also shipped inside every release tarball.

**Check both copies.** The repo file is convenient and works offline, but
anyone who can edit the repo could replace it — so fetch the keyserver
copy too and confirm *both* show the pinned fingerprint above before
trusting a signature. `scripts/install-release.sh` does exactly this:
it requires the imported key's fingerprint to equal the pin (hardcoded
in that script), cross-checks against keys.openpgp.org when online,
verifies **both** detached signatures, and only then checks SHA256SUMS.

## One-time maintainer setup (PGP, ideally hardware-backed)

Best option: a hardware token (e.g. YubiKey) holding a signing subkey,
primary key offline. Plain passphrase-protected software key on your own
machine also works — `release.sh` signs via your local gpg-agent either way.

```sh
# Generate a signing key (ed25519). Interactively, on YOUR machine:
gpg --quick-generate-key "NanoVM Releases <releases@YOUR_DOMAIN>" ed25519 sign never
KEYID=$(gpg --list-keys --with-colons | awk -F: '/^pub/{print $5; exit}')
echo "key id: $KEYID"   # publish the fingerprint somewhere users trust

# Publish the PUBLIC key (never the secret part, anywhere):
# current key is already at keys.openpgp.org (see "Release signing key"
# above) and in keys/nanovm-release-signing.asc in this repo.
gpg --armor --export "$KEYID" > keys/nanovm-release-signing.asc
gpg --keyserver hkps://keys.openpgp.org --send-keys "$KEYID"

# Optional but recommended: encrypted offline backup of the secret key
# on removable media, then remove working copies you don't need.
gpg --armor --export-secret-keys "$KEYID" > /path/to/offline-backup.asc

# With a YubiKey: move/create the signing subkey on the card
# (gpg --card-edit), keep the primary offline, and sign with:
export NANOVM_GPG_KEY=<subkey-id>   # release.sh will prompt for touch/PIN locally
```

There is deliberately **no** step that sends this key to GitHub or any CI.

## Cutting a release (one command: `publish-release.sh`)

```sh
scripts/publish-release.sh 0.2.0            # dry-run: prints every step, changes nothing
scripts/publish-release.sh 0.2.0 --execute  # bump + commit + test + sign + tag + CI-wait + upload + verify
```

`--execute` requires a clean tree, `gh` login, and the pinned signing
key's secret part on this machine; it bumps `VERSION`/`src/main.c`,
commits, pushes, builds/signs via `scripts/release.sh`
(`NANOVM_REQUIRE_SIGN=1` — unsigned output aborts *before* tagging),
verifies signatures + checksums, tags `v<VER>`, waits for CI, uploads
the signed artifacts over CI's unsigned ones, sets the release notes,
and re-downloads + verifies the published assets. The manual flow
below is exactly what it automates, step for step.

## Cutting a release (locally — this is the signed one, manual flow)

```sh
# 1. Bump the version in BOTH places (release.sh warns if they disagree):
#      VERSION            (e.g. 0.2.0)
#      src/main.c         (#define NANOVM_VERSION "0.2.0")
# 2. Build + test + tarball + SHA256SUMS + PGP signatures into dist/:
scripts/release.sh
# outputs: dist/nanovm-<ver>.tar.gz  dist/nanovm-<ver>.tar.gz.asc
#          dist/SHA256SUMS           dist/SHA256SUMS.asc
# 3. Publish the signed artifacts (public bytes only):
gh release create "v$(cat VERSION)" dist/* --title "NanoVM $(cat VERSION)" \
  --notes "PGP-signed locally; verify with the signed SHA256SUMS (see RELEASING.md)"
#    …or push the git tag (CI publishes UNSIGNED artifacts + tests), then:
gh release upload "v$(cat VERSION)" dist/*.asc dist/SHA256SUMS --clobber
```

Useful env vars: `NANOVM_GPG_KEY=<keyid>`, `NANOVM_GPG_PASSPHRASE=...`
(non-interactive local signing), `NANOVM_SIGN=none` (unsigned local build),
`NANOVM_REQUIRE_SIGN=1` (fail rather than produce an unsigned tarball).
`NANOVM_SIGN=minisign` + `NANOVM_MINISIGN_KEY=<path>` also works locally.

## What CI does (and doesn't do)

On a `vX.Y.Z` tag, GitHub Actions runs the test suite and builds unsigned
artifacts, clearly labelled as such. CI has no key, no secrets beyond the
default `GITHUB_TOKEN` (scoped to writing that release), and cannot create
a valid maintainer signature even if compromised — users verifying the
maintainer's fingerprint are unaffected by CI compromise except for
availability/trust of the hosting itself.

## Verifying a release (users)

```sh
# 0. Get the maintainer key from BOTH sources and check the fingerprint
#    on each equals the pin above (stop if either differs):
#    a) the copy in this repo:      keys/nanovm-release-signing.asc
#    b) the independent keyserver copy:
curl -fsSL 'https://keys.openpgp.org/vks/v1/by-fingerprint/1B38399B7B799B71F01DE258635AD649FC389D5F' \
  -o /tmp/nanovm-release-signing.asc
gpg --show-keys --with-fingerprint keys/nanovm-release-signing.asc /tmp/nanovm-release-signing.asc
# 1. Import it, then verify BOTH detached signatures, then the checksum:
gpg --import keys/nanovm-release-signing.asc
gpg --verify nanovm-0.2.0.tar.gz.asc nanovm-0.2.0.tar.gz
gpg --verify SHA256SUMS.asc SHA256SUMS
sha256sum -c SHA256SUMS
# 2. Install (re-verifies the pinned fingerprint against BOTH the repo
#    key and keys.openpgp.org, verifies both signatures + checksum,
#    then builds + installs):
scripts/install-release.sh nanovm-0.2.0.tar.gz
```

The tarball is built reproducibly *within one environment* (sorted entries,
fixed timestamps/owners, `gzip -n`): tagging and rebuilding on the same
toolchain reproduces the same bytes. The signature — verified against the
maintainer's published fingerprint — is the trust anchor, not the host
that served the file.

Never commit or upload anywhere: GPG secret keys, key passphrases, or
`~/.config/nanovm/secrets.conf` (proxy real tokens). (Committing the
*public* key in `keys/` is intended.) Key rotation = generate a new key,
publish it at keys.openpgp.org, replace `keys/nanovm-release-signing.asc`,
and update the pinned fingerprint in this file, `README.md`, and
`scripts/install-release.sh` in the same commit; old releases keep
verifying against the old key (pin per-release notes when rotating).
