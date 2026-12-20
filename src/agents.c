#define _GNU_SOURCE 1
#include "agents.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const claude_domains[] = {
    "api.anthropic.com",
    "console.anthropic.com",
    "claude.ai",
    "downloads.claude.ai",
    "statsig.anthropic.com",
    NULL
};
static const NvAgentEnv claude_envs[] = {
    { "ANTHROPIC_API_KEY", "nv-fake-anthropic-key" },
    { "ANTHROPIC_AUTH_TOKEN", "nv-fake-anthropic-key" },
    { NULL, NULL }
};

static const char *const codex_domains[] = {
    "api.openai.com",
    "chatgpt.com",
    "auth.openai.com",
    "platform.openai.com",
    "releases.openai.com",
    NULL
};
static const NvAgentEnv openai_envs[] = {
    { "OPENAI_API_KEY", "nv-fake-openai-key" },
    { NULL, NULL }
};

static const char *const opencode_domains[] = {
    "api.anthropic.com",
    "api.openai.com",
    "generativelanguage.googleapis.com",
    "api.x.ai",
    "api.groq.com",
    "openrouter.ai",
    "api.deepseek.com",
    "api.mistral.ai",
    "models.dev",
    "github.com",
    "raw.githubusercontent.com",
    "objects.githubusercontent.com",
    "opencode.ai",
    NULL
};
static const NvAgentEnv opencode_envs[] = {
    { "ANTHROPIC_API_KEY", "nv-fake-anthropic-key" },
    { "OPENAI_API_KEY", "nv-fake-openai-key" },
    { "GOOGLE_GENERATIVE_AI_API_KEY", "nv-fake-google-key" },
    { "GEMINI_API_KEY", "nv-fake-google-key" },
    { "XAI_API_KEY", "nv-fake-xai-key" },
    { "GROQ_API_KEY", "nv-fake-groq-key" },
    { "OPENROUTER_API_KEY", "nv-fake-openrouter-key" },
    { "DEEPSEEK_API_KEY", "nv-fake-deepseek-key" },
    { "MISTRAL_API_KEY", "nv-fake-mistral-key" },
    { NULL, NULL }
};

static const char *const gemini_domains[] = {
    "generativelanguage.googleapis.com",
    "oauth2.googleapis.com",
    "www.googleapis.com",
    "storage.googleapis.com",
    "cloudcode-pa.googleapis.com",
    "nodejs.org",
    "registry.npmjs.org",
    NULL
};
static const NvAgentEnv gemini_envs[] = {
    { "GEMINI_API_KEY", "nv-fake-google-key" },
    { "GOOGLE_API_KEY", "nv-fake-google-key" },
    { NULL, NULL }
};

static const char *const copilot_domains[] = {
    "api.githubcopilot.com",
    "copilot-proxy.githubusercontent.com",
    "github.com",
    "api.github.com",
    "nodejs.org",
    "registry.npmjs.org",
    NULL
};
static const NvAgentEnv copilot_envs[] = {
    { "GITHUB_TOKEN", "nv-fake-github-token" },
    { "GH_TOKEN", "nv-fake-github-token" },
    { NULL, NULL }
};

static const NvAgentPreset agents[] = {
    { "claude-code", "Claude Code (Anthropic)",
      "Anthropic API used by Claude Code / Claude API clients",
      claude_domains, claude_envs, "claude",
      /* Direct pinned-binary download (NOT the vendor installer): >=2.1.246
       * (Bun 1.4.1+) segfaults at startup on older glibc (2.35 in the guest);
       * 2.1.245 is the last known-good. (The musl build was tried and
       * reverted: it needs /lib/ld-musl-*.so.1, absent on glibc guests.)
       * Host fetch honours NANOVM_CLAUDE_VERSION; guest fallback downloads
       * the same pin. --version smoke-tests it. */
      "arch=$(uname -m); case \"$arch\" in x86_64) plat=linux-x64;; aarch64) plat=linux-arm64;; *) echo \"unsupported arch $arch\" >&2; exit 1;; esac\n"
      "curl -fsSL https://downloads.claude.ai/claude-code-releases/2.1.245/$plat/claude -o /usr/local/bin/claude && chmod +x /usr/local/bin/claude && /usr/local/bin/claude --version >/dev/null",
      "https://claude.ai/install.sh" },
    { "codex", "Codex (OpenAI)",
      "OpenAI API + ChatGPT backend used by Muse",
      codex_domains, openai_envs, "codex",
      "curl -fsSL https://chatgpt.com/codex/install.sh -o /tmp/nanovm-codex-install.sh && bash /tmp/nanovm-codex-install.sh\n"
      "[ -x \"$HOME/.local/bin/codex\" ] && ln -sf \"$HOME/.local/bin/codex\" /usr/local/bin/codex",
      "https://chatgpt.com/codex/install.sh" },
    { "opencode", "OpenCode (multi-provider)",
      "OpenCode with Anthropic/OpenAI/Google/xAI/Groq/DeepSeek/Mistral/OpenRouter keys",
      opencode_domains, opencode_envs, "opencode",
      "curl -fsSL https://opencode.ai/install -o /tmp/nanovm-opencode-install.sh && bash /tmp/nanovm-opencode-install.sh\n"
      "[ -x \"$HOME/.local/bin/opencode\" ] && ln -sf \"$HOME/.local/bin/opencode\" /usr/local/bin/opencode",
      "https://opencode.ai/install" },
    { "gemini", "Gemini CLI (Google)",
      "Google AI Studio / Gemini API used by gemini-cli",
      gemini_domains, gemini_envs, "gemini",
      "ensure_node && npm install -g @google/gemini-cli", NULL },
    { "copilot", "GitHub Copilot",
      "GitHub Copilot proxy endpoints",
      copilot_domains, copilot_envs, "copilot",
      "ensure_node && npm install -g @github/copilot-cli", NULL },
};
static const int n_agents = (int)(sizeof(agents) / sizeof(agents[0]));

static const char *const dev_domains[] = {
    "github.com",
    "api.github.com",
    "raw.githubusercontent.com",
    "objects.githubusercontent.com",
    "registry.npmjs.org",
    "registry.yarnpkg.com",
    "pypi.org",
    "files.pythonhosted.org",
    "proxy.golang.org",
    "sum.golang.org",
    "index.crates.io",
    "static.crates.io",
    "crates.io",
    "dl.google.com",
    "storage.googleapis.com",
    "deb.debian.org",
    "archive.ubuntu.com",
    "security.ubuntu.com",
    "nodejs.org",
    "*.ubuntu.com",
    "*.debian.org",
    NULL
};

static const NvProxyPreset proxy_presets[] = {
    { "dev", "Common dev sites",
      "GitHub, npm, PyPI, Go, crates.io, distro archives (package installs in guests)",
      dev_domains },
};
static const int n_proxy_presets = (int)(sizeof(proxy_presets) / sizeof(proxy_presets[0]));

const NvAgentPreset *nv_agent_lookup(const char *name) {
    if (!name || !*name) return NULL;
    /* also accept short aliases */
    const char *n = name;
    if (strcmp(n, "claude") == 0) n = "claude-code";
    if (strcmp(n, "openai") == 0) n = "codex";
    if (strcmp(n, "github-copilot") == 0) n = "copilot";
    for (int i = 0; i < n_agents; i++)
        if (!strcmp(agents[i].name, n)) return &agents[i];
    return NULL;
}

const NvAgentPreset *nv_agent_list(int *count_out) {
    if (count_out) *count_out = n_agents;
    return agents;
}

const NvProxyPreset *nv_proxy_preset_lookup(const char *name) {
    if (!name) return NULL;
    for (int i = 0; i < n_proxy_presets; i++)
        if (!strcmp(proxy_presets[i].name, name)) return &proxy_presets[i];
    return NULL;
}

const NvProxyPreset *nv_proxy_preset_list(int *count_out) {
    if (count_out) *count_out = n_proxy_presets;
    return proxy_presets;
}

int nv_agent_list_valid(const char *list) {
    if (!list || !*list) return 1; /* empty = no agents, fine */
    char *copy = nv_xstrdup(list);
    char *save = NULL;
    int ok = 1;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        tok = nv_trim(tok);
        if (*tok && !nv_agent_lookup(tok)) ok = 0;
    }
    free(copy);
    return ok;
}

char *nv_agent_profile_script(const char *agent_list, const char *ca_path) {
    char *out = NULL;
    size_t olen = 0, ocap = 0;
    FILE *ms = open_memstream(&out, &olen);
    if (!ms) return nv_xstrdup("");
    (void)ocap;
    fprintf(ms,
            "# NanoVM agent preset: FAKE tokens only. The host proxy swaps\n"
            "# these for real ones (secrets.conf never enters the guest).\n");
    char *copy = nv_xstrdup(agent_list ? agent_list : "");
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        tok = nv_trim(tok);
        const NvAgentPreset *a = nv_agent_lookup(tok);
        if (!a) continue;
        fprintf(ms, "# %s\n", a->label);
        for (const NvAgentEnv *e = a->envs; e && e->env; e++)
            fprintf(ms, "export %s=%s\n", e->env, e->fake);
    }
    free(copy);
    if (ca_path && *ca_path) {
        fprintf(ms,
                "# NanoVM MITM CA: HTTPS to allowlisted agent APIs is decrypted\n"
                "# by the host proxy (token swap) and re-encrypted upstream.\n"
                "export SSL_CERT_FILE=%s\n"
                "export NODE_EXTRA_CA_CERTS=%s\n"
                "export REQUESTS_CA_BUNDLE=%s\n"
                "export CURL_CA_BUNDLE=%s\n",
                ca_path, ca_path, ca_path, ca_path);
    }
    fclose(ms);
    return out ? out : nv_xstrdup("");
}

char *nv_agent_install_script(const char *agent_list) {
    char *out = NULL;
    size_t olen = 0;
    FILE *ms = open_memstream(&out, &olen);
    if (!ms) return nv_xstrdup("");
    fputs("#!/bin/bash\n"
          "# NanoVM agent auto-installer — generated at VM create / agent set.\n"
          "# Runs inside the guest at first boot (nanovm-agent-install.service):\n"
          "# installs each selected agent CLI via its official installer.\n"
          "# Idempotent: agents already present are skipped. Logs: journalctl\n"
          "# -u nanovm-agent-install. Retry manually: systemctl start nanovm-agent-install\n"
          "set -u\n"
          "# systemd system services do not set $HOME: default it before any use\n"
          ": \"${HOME:=/root}\"; export HOME\n"
          "FAIL=0\n"
          "mkdir -p /run/nanovm && rm -f /run/nanovm/agent-install.failed\n"
          "# Wait briefly for the guest proxy bridge to actually listen\n"
          "# (After= only orders process starts, not socket readiness).\n"
          "if [ -n \"${http_proxy:-}\" ]; then\n"
          "  _hp=${http_proxy#*://}; _hp=${_hp%%/*}; _h=${_hp%%:*}; _p=${_hp##*:}\n"
          "  for _i in $(seq 1 60); do (exec 3<>/dev/tcp/$_h/$_p) 2>/dev/null && break; sleep 0.5; done\n"
          "fi\n\n"
          "ensure_node() {\n"
          "  if command -v node >/dev/null 2>&1 && command -v npm >/dev/null 2>&1; then return 0; fi\n"
          "  ver=v22.14.0; arch=$(uname -m)\n"
          "  case \"$arch\" in x86_64) arch=x64;; aarch64) arch=arm64;; *) echo \"nanovm-agents: unsupported arch $arch for Node.js\" >&2; return 1;; esac\n"
          "  echo \"nanovm-agents: installing Node.js $ver ...\"\n"
          "  curl -fsSL \"https://nodejs.org/dist/$ver/node-$ver-linux-$arch.tar.gz\" -o /tmp/nanovm-node.tar.gz || return 1\n"
          "  mkdir -p /usr/local/lib/node && tar -xzf /tmp/nanovm-node.tar.gz -C /usr/local/lib/node --strip-components=1 || return 1\n"
          "  for b in node npm npx corepack; do ln -sf \"/usr/local/lib/node/bin/$b\" \"/usr/local/bin/$b\"; done\n"
          "}\n\n", ms);
    char *copy = nv_xstrdup(agent_list ? agent_list : "");
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        tok = nv_trim(tok);
        const NvAgentPreset *a = nv_agent_lookup(tok);
        if (!a || !a->cli || !a->install) continue;
        fprintf(ms, "# %s (command: %s)\n", a->label, a->cli);
        fprintf(ms, "if ! command -v %s >/dev/null 2>&1; then\n", a->cli);
        fprintf(ms, "  echo \"nanovm-agents: installing %s (%s) ...\"\n", a->cli, a->label);
        fprintf(ms, "  install_ok=0\n");
        fprintf(ms, "  for attempt in 1 2 3; do\n");
        fprintf(ms, "    if ( %s\n    ); then install_ok=1; break; fi\n", a->install);
        fprintf(ms, "    echo \"nanovm-agents: %s install attempt $attempt failed; retrying in 5s\"\n", a->cli);
        fprintf(ms, "    sleep 5\n");
        fprintf(ms, "  done\n");
        fprintf(ms, "  [ \"$install_ok\" = 1 ] || { echo \"nanovm-agents: %s install FAILED (see journal above)\"; FAIL=1; }\n",
                a->cli);
        fprintf(ms, "fi\n\n");
    }
    free(copy);
    fputs("if [ \"$FAIL\" = 1 ]; then\n"
          "  mkdir -p /run/nanovm\n"
          "  : > /run/nanovm/agent-install.failed\n"
          "  echo \"nanovm-agents: one or more agent installs FAILED\"\n"
          "  exit 1\n"
          "fi\n", ms);
    fclose(ms);
    return out ? out : nv_xstrdup("");
}
