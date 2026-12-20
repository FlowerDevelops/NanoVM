#ifndef NANOVM_AGENTS_H
#define NANOVM_AGENTS_H

/* Built-in agent presets: the major AI coding agents and the APIs they
 * call. One table drives three things:
 *   - `nanovm proxy preset apply <name>`  (host allowlist + secrets)
 *   - `nanovm run --agent <name>`         (guest env injection)
 *   - `nanovm proxy preset ls`            (discovery)
 * Fake tokens are per-provider strings the guest sees in env vars;
 * secrets.conf maps them to the real values on the host. */

typedef struct {
    const char *env;  /* env var name inside the guest, e.g. ANTHROPIC_API_KEY */
    const char *fake; /* fake token value the guest is given for it */
} NvAgentEnv;

typedef struct {
    const char *name;        /* claude-code, codex, opencode, gemini, copilot */
    const char *label;       /* Claude Code (Anthropic) */
    const char *description;
    const char *const *domains; /* NULL-terminated allowlist */
    const NvAgentEnv *envs;     /* NULL-terminated by env==NULL */
    const char *cli;            /* guest command name, e.g. "claude" */
    const char *install;        /* shell snippet (guest, as root) that installs the CLI */
    const char *fetch_url;      /* official installer URL fetched ON THE HOST at
                                   create/agent-set and injected as a binary;
                                   NULL for npm-based agents (guest installs) */
} NvAgentPreset;

/* A proxy-only preset (common dev sites, no tokens). */
typedef struct {
    const char *name;
    const char *label;
    const char *description;
    const char *const *domains;
} NvProxyPreset;

const NvAgentPreset *nv_agent_lookup(const char *name);   /* NULL if unknown */
const NvAgentPreset *nv_agent_list(int *count_out);
const NvProxyPreset *nv_proxy_preset_lookup(const char *name);
const NvProxyPreset *nv_proxy_preset_list(int *count_out);

/* Is `list` a comma-separated list where every item is a known agent?
 * (Used to validate vm.conf agent= and --agent values.) */
int nv_agent_list_valid(const char *list);

/* Append token-env exports for a comma-separated agent list into a
 * guest profile.d script body (malloc'd). If ca_path is non-NULL, also
 * exports the trust vars pointing at it (MITM CA). */
char *nv_agent_profile_script(const char *agent_list, const char *ca_path);

/* First-boot installer script for a comma-separated agent list
 * (malloc'd): installs each selected CLI inside the guest via its
 * official installer, skipping ones already present. */
char *nv_agent_install_script(const char *agent_list);

#endif
