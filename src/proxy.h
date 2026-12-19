#ifndef NANOVM_PROXY_H
#define NANOVM_PROXY_H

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

#endif
