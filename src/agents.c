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
      claude_domains, claude_envs },
    { "codex", "Codex (OpenAI)",
      "OpenAI API + ChatGPT backend used by Muse",
      codex_domains, openai_envs },
    { "opencode", "OpenCode (multi-provider)",
      "OpenCode with Anthropic/OpenAI/Google/xAI/Groq/DeepSeek/Mistral/OpenRouter keys",
      opencode_domains, opencode_envs },
    { "gemini", "Gemini CLI (Google)",
      "Google AI Studio / Gemini API used by gemini-cli",
      gemini_domains, gemini_envs },
    { "copilot", "GitHub Copilot",
      "GitHub Copilot proxy endpoints",
      copilot_domains, copilot_envs },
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
