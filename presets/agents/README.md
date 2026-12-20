# Agent presets — Claude Code, Codex, OpenCode, Gemini, Copilot

These presets make AI coding agents work inside a NanoVM guest while
your **real API tokens never enter the guest**.

## How it works

```
Guest (fake tokens only) ──HTTPS──▶ host proxy (MITM, mitm=on)
                                      │ swaps nv-fake-* → real keys
                                      │ allowlist enforced (domains + CONNECT ports)
                                      ▼
                                 api.anthropic.com / api.openai.com / …
```

Agent APIs are HTTPS, so plain CONNECT tunnels would hide the tokens
from the proxy. With `mitm=on`, the proxy terminates TLS from the
guest using a local CA (`~/.config/nanovm/mitm-ca.crt`, key 0600),
swaps fake→real tokens in the decrypted request, and opens a fresh
TLS connection to the real API **with certificate verification**.
Responses are reverse-filtered (real→fake) so an upstream echoing
headers can't leak the real token back. The guest trusts the MITM CA
via injection at VM create time (system bundle +
`SSL_CERT_FILE`/`NODE_EXTRA_CA_CERTS`/`REQUESTS_CA_BUNDLE`).

MITM needs OpenSSL at build time (detected automatically;
`nanovm doctor` reports it). Without it, presets still configure the
allowlist, but tokens inside TLS cannot be swapped.

## Use (3 steps)

```sh
# 1. Host side: allowlist + secret placeholders (merges, idempotent).
#    NOTE: create/run --agent, agent set, start, and snapshot fork do
#    this automatically for their VM's agents — this manual command is
#    only the explicit equivalent.
nanovm proxy preset apply claude-code        # also: codex, opencode, gemini, copilot, dev
#    then put your REAL keys in ~/.config/nanovm/secrets.conf
#    (replace PUT_REAL_*_HERE; file is chmod 600; guest never sees it)

# 2. Restart the proxy so it loads the new rules/secrets
nanovm proxy restart                          # per-VM vsock proxies load config at VM start

# 3. Guest side: create the VM with the agent preset(s) baked in
nanovm run -i --net vsock --agent claude-code,codex ubuntu-fc
#    inside the guest the env is already set, e.g.:
#      ANTHROPIC_API_KEY=nv-fake-anthropic-key
#      OPENAI_API_KEY=nv-fake-openai-key
#    just run your agent as usual.
```

Agents are **per VM**: different VMs can carry different agents
(`--agent` is baked into that VM's disk + `vm.conf` at create time;
`nanovm create --name claudecode claude` is shorthand for the
`ubuntu-fc` image with `--agent claude-code`). Change a stopped VM's
agents later with `nanovm agent set <vm> <agents>` (`""` clears;
`nanovm agent show <vm>` lists them). The host allowlist/`secrets.conf`
remain global, shared by all VMs — apply each preset you use.

**Auto-install:** the preset also arranges for the agent CLI itself to
install inside the guest on first boot (official installers, via the
proxy; systemd unit `nanovm-agent-install`, logs with
`journalctl -u nanovm-agent-install`). Claude Code/Codex/OpenCode
install as standalone binaries; Gemini/Copilot bootstrap Node.js and
install via npm. Needs guest networking (`--net vsock` or tap) — with
`net=none` the env is injected but nothing can download. Already-present
CLIs are skipped on later boots.

`nanovm proxy preset ls` lists everything. Presets can be combined
(`--agent claude-code,codex,opencode`); applying several host presets
merges their rules without duplicates. `dev` is a proxy-only preset
(package registries: npm/PyPI/Go/crates/distros) with no tokens.

The `*.conf` files in this folder are human-readable references of
exactly what each built-in preset adds — copy their `allow=` lines
into `proxy.conf` by hand if you prefer. The built-in table in
`src/agents.c` is the source of truth used by the commands above.

## Trust notes per tool type

- **Node/Bun agents** (Claude Code, Gemini CLI): trust injected via
  `NODE_EXTRA_CA_CERTS` (appended to Node's roots) — works.
- **Go agents** (OpenCode): read the system bundle
  (`/etc/ssl/certs/ca-certificates.crt`, where the CA is appended)
  and `SSL_CERT_FILE` — works.
- **Python/curl**: `REQUESTS_CA_BUNDLE`/`CURL_CA_BUNDLE` env +
  system bundle — works.
- **Rustls-based tools** that only use built-in WebPKI roots ignore
  system CAs; for those, MITM can't be trusted by the tool. Check
  your agent's docs for a custom-CA/base-URL option, or run that
  agent's traffic in plain-HTTP-to-proxy mode where supported.
  (Allowlist + `connect_ports=` still apply either way.)

## Security notes

- `mitm-ca.key` is as sensitive as `secrets.conf` (it can mint certs
  your guests trust): it lives in `~/.config/nanovm/` at mode 0600
  and is erased by `nanovm wipe --all`. Rotate by deleting
  `mitm-ca.{key,crt}`, restarting the proxy, and recreating VMs.
- The proxy still refuses non-private binds, denies by default,
  restricts CONNECT to `connect_ports=` (default 443), and blocks
  resolved-private/SSRF upstreams. MITM only applies to hosts that
  pass the allowlist.
- Fake tokens are recognizable (`nv-fake-…`) and useless upstream:
  if one leaks, nothing happens; if a real key rotates, edit
  `secrets.conf` and `nanovm proxy restart` — guests don't change.
