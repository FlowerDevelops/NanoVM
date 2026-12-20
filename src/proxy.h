#ifndef NANOVM_PROXY_H
#define NANOVM_PROXY_H

#include <stddef.h>

/* MicroVM Proxy:  Internet <- Proxy (real tokens, rules) <- MicroVM (fake tokens)
 *
 * Runs on the host only. The guest is configured to use it as its HTTP
 * proxy (http://HOST_IP:PROXY_PORT). The proxy:
 *  - enforces allow/deny domain rules (proxy.conf), default deny
 *  - replaces fake token strings with real ones (secrets.conf, host-only,
 *    mode 0600, never copied into a VM/preset, never logged)
 *  - tunnels HTTPS via CONNECT (allow/deny by hostname; token swap inside
 *    TLS is impossible without MITM, see README)
 *
 * `nanovm proxy` runs in the foreground.
 * `nanovm proxy start|stop|status` manages a detached daemon. */
int nv_proxy_main(const char *listen_override, const char *uds_override);
int nv_proxy_start(void);
int nv_proxy_stop(void);
int nv_proxy_status(void);
/* Print allow/deny verdict for a host (host[:port]) per proxy.conf rules.
 * Returns 0 if allowed, 1 if denied, 2 on usage error. Never prints secrets. */
int nv_proxy_test(const char *host);
/* Agent/dev presets: list them, or apply one (merges allow= rules into
 * proxy.conf and adds missing fake->real placeholders to secrets.conf). */
int nv_proxy_preset_list_cmd(void);
int nv_proxy_preset_apply(const char *name);
int nv_proxy_restart(void);
/* Restart the standalone proxy daemon only if it is currently running. */
int nv_proxy_restart_if_running(void);
/* Auto-apply host presets for a comma-separated agent list (quiet when
 * already applied). Returns 1 if any proxy config changed. */
int nv_proxy_setup_for_agents(const char *agent_list);
/* Ensure the MITM CA exists in the config dir and return its cert path
 * (static buffer), or NULL when MITM is not compiled in. Never prints
 * key material; the key file is 0600. */
const char *nv_proxy_ensure_ca(void);
/* "mitm: on|off (compiled in|NOT compiled in), CA: <path|none>" into buf. */
void nv_proxy_mitm_info(char *buf, size_t bufsz);

#endif
