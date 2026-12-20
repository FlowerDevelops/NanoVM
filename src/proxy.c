#define _GNU_SOURCE 1
#include "proxy.h"
#include "agents.h"
#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef HAVE_OPENSSL
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>
static const char *mitm_ensure_ca(void);
#endif

#define MAX_RULES 256
#define MAX_SUBS 64
#define MAX_HEADER 65536

typedef struct { char pattern[256]; int allow; } Rule;
typedef struct { char *fake; char *real; } Sub;
typedef struct { char *host; int port; } Upstream;

static Rule g_rules[MAX_RULES];
static int g_nrules = 0;
static Sub g_subs[MAX_SUBS];
static int g_nsubs = 0;
static int g_default_allow = 0;
static char g_listen[128] = "127.0.0.1:3128";
static int g_listen_port = 3128;
/* CONNECT tunnels may only target these ports (proxy.conf
 * connect_ports=443,8443). Default: 443 only — a guest must not use an
 * allowed hostname to tunnel to arbitrary host ports (22, 2375, ...). */
static int g_mitm = 0; /* proxy.conf mitm=on (needs HAVE_OPENSSL build) */
static int g_connect_ports[16] = { 443 };
static int g_nconnect_ports = 1;
static int connect_port_allowed(int port) {
    for (int i = 0; i < g_nconnect_ports; i++)
        if (g_connect_ports[i] == port) return 1;
    return 0;
}

/* Fork-flood cap for connection children. */
static volatile sig_atomic_t g_children = 0;
static void on_sigchld_count(int sig) {
    (void)sig;
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0)
        if (g_children > 0) g_children--;
}
static void install_child_reaper(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigchld_count;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);
}

static void lower_copy(char *dst, size_t cap, const char *src) {
    snprintf(dst, cap, "%s", src);
    nv_lower(dst);
}

static int host_matches(const char *pattern, const char *host) {
    /* pattern: "*" | "*.example.com" | "example.com" (case-insensitive) */
    char pat[256], h[256];
    lower_copy(pat, sizeof(pat), pattern);
    lower_copy(h, sizeof(h), host);
    if (strcmp(pat, "*") == 0) return 1;
    if (strncmp(pat, "*.", 2) == 0) {
        const char *suffix = pat + 1; /* ".example.com" */
        size_t hl = strlen(h), sl = strlen(suffix);
        if (hl > sl && strcmp(h + hl - sl, suffix) == 0) return 1;
        return strcmp(h, pat + 2) == 0;
    }
    return strcmp(pat, h) == 0;
}

static int host_allowed(const char *host) {
    int verdict = g_default_allow;
    for (int i = 0; i < g_nrules; i++)
        if (host_matches(g_rules[i].pattern, host)) verdict = g_rules[i].allow;
    /* Deny rules always win regardless of order. */
    for (int i = 0; i < g_nrules; i++)
        if (!g_rules[i].allow && host_matches(g_rules[i].pattern, host)) return 0;
    return verdict;
}

static void free_sub_value(char **p) { /* helper to keep -Wextra quiet about unused */
    free(*p); *p = NULL;
}

static int load_proxy_conf(void) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/proxy.conf", nv_config_dir());
    char *data = NULL;
    if (nv_read_file(path, &data, NULL) != 0) return 0; /* defaults: loopback, deny-all */
    char *save = NULL;
    for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *t = nv_trim(line);
        if (!*t || *t == '#') continue;
        if (strncmp(t, "listen=", 7) == 0) {
            snprintf(g_listen, sizeof(g_listen), "%s", nv_trim(t + 7));
        } else if (strncmp(t, "default=", 8) == 0) {
            char *v = nv_trim(t + 8);
            g_default_allow = (strcmp(v, "allow") == 0);
        } else if (strncmp(t, "mitm=", 5) == 0) {
            char *v = nv_trim(t + 5);
            g_mitm = (!strcmp(v, "on") || !strcmp(v, "yes") || !strcmp(v, "true") || !strcmp(v, "1"));
        } else if (strncmp(t, "connect_ports=", 14) == 0) {
            char *v = nv_trim(t + 14);
            g_nconnect_ports = 0;
            char *sv = NULL;
            for (char *tok = strtok_r(v, ",", &sv); tok && g_nconnect_ports < 16; tok = strtok_r(NULL, ",", &sv)) {
                tok = nv_trim(tok);
                if (!*tok) continue;
                int p = atoi(tok);
                if (p > 0 && p <= 65535) g_connect_ports[g_nconnect_ports++] = p;
            }
            if (g_nconnect_ports == 0) g_connect_ports[g_nconnect_ports++] = 443;
        } else if (strncmp(t, "allow=", 6) == 0 && g_nrules < MAX_RULES) {
            snprintf(g_rules[g_nrules].pattern, sizeof(g_rules[0].pattern), "%s", nv_trim(t + 6));
            g_rules[g_nrules].allow = 1;
            g_nrules++;
        } else if (strncmp(t, "deny=", 5) == 0 && g_nrules < MAX_RULES) {
            snprintf(g_rules[g_nrules].pattern, sizeof(g_rules[0].pattern), "%s", nv_trim(t + 5));
            g_rules[g_nrules].allow = 0;
            g_nrules++;
        }
    }
    free(data);
    return 0;
}

static int load_secrets(void) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/secrets.conf", nv_config_dir());
    struct stat st;
    if (stat(path, &st) == 0 && (st.st_mode & 0077) != 0) {
        /* Refuse (not warn): a group/world-readable secrets file means
         * the real tokens are already exposed to other local users. */
        fprintf(stderr,
                "nanovm proxy: REFUSING to load %s: it is group/world readable (mode %03o).\n"
                "It holds REAL tokens. Fix: chmod 600 %s — until then no token substitution runs.\n",
                path, (unsigned)(st.st_mode & 0777), path);
        return 0;
    }
    char *data = NULL;
    if (nv_read_file(path, &data, NULL) != 0) return 0; /* no substitutions */
    char *save = NULL;
    for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *t = nv_trim(line);
        if (!*t || *t == '#') continue;
        const char *arrow = NULL;
        if (strncmp(t, "sub=", 4) == 0) t += 4;
        arrow = strstr(t, "=>");
        if (!arrow || g_nsubs >= MAX_SUBS) continue;
        char *fake = nv_xstrndup(t, (size_t)(arrow - t));
        char *real = nv_xstrdup(arrow + 2);
        char *ff = nv_trim(fake);
        char *rr = nv_trim(real);
        if (!*ff || !*rr) { free(fake); free(real); continue; }
        g_subs[g_nsubs].fake = nv_xstrdup(ff);
        g_subs[g_nsubs].real = nv_xstrdup(rr);
        g_nsubs++;
        free(fake); free(real);
    }
    free(data);
    (void)free_sub_value;
    return 0;
}

/* Replace every occurrence of each fake token in buf (request headers only).
 * Returns a malloc'd new string; real tokens exist only in this process. */
static char *apply_subs(const char *buf) {
    char *cur = nv_xstrdup(buf);
    for (int i = 0; i < g_nsubs; i++) {
        const char *fake = g_subs[i].fake;
        const char *real = g_subs[i].real;
        size_t fl = strlen(fake), rl = strlen(real);
        size_t cap = strlen(cur) + 1, len = strlen(cur);
        char *out = nv_xmalloc(cap + (len + 1) * (rl + 1));
        size_t o = 0;
        const char *p = cur;
        const char *hit;
        while ((hit = strstr(p, fake)) != NULL) {
            size_t pre = (size_t)(hit - p);
            memcpy(out + o, p, pre); o += pre;
            memcpy(out + o, real, rl); o += rl;
            p = hit + fl;
        }
        memcpy(out + o, p, strlen(p));
        o += strlen(p);
        out[o] = '\0';
        free(cur);
        cur = out;
        (void)cap;
    }
    return cur;
}

/* Length-based replace-all (response bodies may contain NULs). */
static char *replace_all_len(const char *buf, size_t len, const char *from,
                             const char *to, size_t *outlen) {
    size_t fl = strlen(from), tl = strlen(to);
    char *out = nv_xmalloc(len + 1);
    size_t olen = 0, ocap = len + 1;
    const char *p = buf, *endp = buf + len;
    while (p < endp) {
        const char *hit = NULL;
        if (fl && (size_t)(endp - p) >= fl) hit = memmem(p, (size_t)(endp - p), from, fl);
        const char *seg_end = hit ? hit : endp;
        size_t seg = (size_t)(seg_end - p);
        if (olen + seg + tl + 1 > ocap) {
            ocap = (olen + seg + tl + 1) * 2;
            out = nv_xrealloc(out, ocap);
        }
        memcpy(out + olen, p, seg); olen += seg;
        if (!hit) break;
        memcpy(out + olen, to, tl); olen += tl;
        p = hit + fl;
    }
    out[olen] = '\0';
    *outlen = olen;
    return out;
}

/* Reverse substitution for RESPONSE bytes: real -> fake, so an upstream
 * that echoes request headers (httpbin-style) cannot hand the real
 * token back to the guest. Length-based; caller frees. */
static char *reverse_subs_len(const char *buf, size_t len, size_t *outlen) {
    char *cur = nv_xmalloc(len + 1);
    memcpy(cur, buf, len);
    cur[len] = '\0';
    size_t clen = len;
    for (int i = 0; i < g_nsubs; i++) {
        size_t nl = 0;
        char *nx = replace_all_len(cur, clen, g_subs[i].real, g_subs[i].fake, &nl);
        free(cur);
        cur = nx; clen = nl;
    }
    *outlen = clen;
    return cur;
}

static char *reverse_subs_str(const char *s) {
    size_t nl = 0;
    return reverse_subs_len(s, strlen(s), &nl);
}

/* --- buffered reader preserving bytes after header terminator --------- */
typedef struct {
    int fd;
    char buf[16384];
    size_t start, end;
} Reader;

static int reader_fill(Reader *r) {
    if (r->start < r->end) return 1;
    ssize_t n = read(r->fd, r->buf, sizeof(r->buf));
    if (n <= 0) return 0;
    r->start = 0; r->end = (size_t)n;
    return 1;
}

/* Read until \r\n\r\n; returns malloc'd header block (without terminator
 * handling left bytes in reader) plus *leftover_len bytes position. */
static char *read_headers(Reader *r, size_t *hdr_len, size_t *body_off) {
    char *acc = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        if (!reader_fill(r)) break;
        size_t avail = r->end - r->start;
        if (len + avail > MAX_HEADER) { free(acc); return NULL; }
        if (len + avail > cap) { cap = (len + avail) * 2 + 1024; acc = nv_xrealloc(acc, cap + 1); }
        memcpy(acc + len, r->buf + r->start, avail);
        len += avail;
        r->start = r->end = 0;
        acc[len] = '\0';
        char *sep = strstr(acc, "\r\n\r\n");
        if (sep) {
            size_t off = (size_t)(sep - acc) + 4;
            *hdr_len = off - 4;
            *body_off = off;
            /* Push back leftover into reader buffer. */
            size_t left = len - off;
            if (left) {
                memcpy(r->buf, acc + off, left);
                r->start = 0; r->end = left;
            }
            return acc;
        }
    }
    free(acc);
    return NULL;
}

static int write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/* Bidirectional relay until both sides EOF. Seeds with leftover bytes. */
static void relay(int a, int b, Reader *ra, Reader *rb) {
    struct pollfd p[2];
    int a_open = 1, b_open = 1;
    /* Drain any buffered leftovers first. */
    if (ra->end > ra->start) {
        write_all(b, ra->buf + ra->start, ra->end - ra->start);
        ra->start = ra->end = 0;
    }
    if (rb->end > rb->start) {
        write_all(a, rb->buf + rb->start, rb->end - rb->start);
        rb->start = rb->end = 0;
    }
    while (a_open || b_open) {
        p[0].fd = a; p[0].events = a_open ? POLLIN : 0; p[0].revents = 0;
        p[1].fd = b; p[1].events = b_open ? POLLIN : 0; p[1].revents = 0;
        int pr = poll(p, 2, 10000);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) continue;
        char tmp[16384];
        if (a_open && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(a, tmp, sizeof(tmp));
            if (n > 0) write_all(b, tmp, (size_t)n);
            else { a_open = 0; shutdown(b, SHUT_WR); }
        }
        if (b_open && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(b, tmp, sizeof(tmp));
            if (n > 0) write_all(a, tmp, (size_t)n);
            else { b_open = 0; shutdown(a, SHUT_WR); }
        }
    }
    (void)rb;
}

static void buf_append(char **buf, size_t *len, size_t *cap, const char *data, size_t n) {
    if (*len + n + 1 > *cap) {
        *cap = (*len + n + 1) * 2;
        *buf = nv_xrealloc(*buf, *cap);
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    (*buf)[*len] = '\0';
}

static int write_chunk_frame(int fd, const char *data, size_t len) {
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "%zx\r\n", len);
    if (write_all(fd, hdr, (size_t)hn) != 0) return -1;
    if (len && write_all(fd, data, len) != 0) return -1;
    return write_all(fd, "\r\n", 2);
}

/* Plain-HTTP response relay with reverse token filtering. The caller
 * has already sent chunked response headers (Content-Length removed),
 * so filtered (shorter) replacements cannot corrupt framing. Bytes are
 * held back by (max real-token length - 1) so a token split across
 * reads is still caught; the tail is flushed at upstream EOF, followed
 * by the terminating chunk. Client->upstream is relayed plainly. */
static void relay_response_filtered(int cfd, int ufd, Reader *cr, Reader *ur) {
    size_t holdback = 0;
    for (int i = 0; i < g_nsubs; i++) {
        size_t rl = strlen(g_subs[i].real);
        if (rl > 0 && rl - 1 > holdback) holdback = rl - 1;
    }
    char *pend = NULL;
    size_t plen = 0, pcap = 0;
    if (ur->end > ur->start) {
        buf_append(&pend, &plen, &pcap, ur->buf + ur->start, ur->end - ur->start);
        ur->start = ur->end = 0;
        size_t nl = 0;
        char *nx = reverse_subs_len(pend, plen, &nl);
        free(pend); pend = nx; plen = nl; pcap = nl + 1;
    }
    int c_open = 1, u_open = 1, flushed = 0;
    while (!flushed) {
        struct pollfd p[2];
        p[0].fd = cfd; p[0].events = c_open ? POLLIN : 0; p[0].revents = 0;
        p[1].fd = ufd; p[1].events = u_open ? POLLIN : 0; p[1].revents = 0;
        int pr = poll(p, 2, 10000);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) continue;
        if (c_open && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (cr->end > cr->start) {
                write_all(ufd, cr->buf + cr->start, cr->end - cr->start);
                cr->start = cr->end = 0;
            }
            char tmp[16384];
            ssize_t n = read(cfd, tmp, sizeof(tmp));
            if (n > 0) write_all(ufd, tmp, (size_t)n);
            else { c_open = 0; shutdown(ufd, SHUT_WR); }
        }
        if (u_open && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[16384];
            ssize_t n = read(ufd, tmp, sizeof(tmp));
            if (n > 0) {
                buf_append(&pend, &plen, &pcap, tmp, (size_t)n);
                size_t nl = 0;
                char *nx = reverse_subs_len(pend, plen, &nl);
                free(pend); pend = nx; plen = nl; pcap = nl + 1;
                if (plen > holdback) {
                    size_t emit = plen - holdback;
                    write_chunk_frame(cfd, pend, emit);
                    memmove(pend, pend + emit, plen - emit);
                    plen -= emit;
                    pend[plen] = '\0';
                }
            } else {
                u_open = 0;
                if (plen > 0) write_chunk_frame(cfd, pend, plen);
                write_chunk_frame(cfd, "", 0); /* terminating chunk (no trailing CRLF needed past it) */
                flushed = 1;
            }
        }
        if (!u_open) break;
    }
    free(pend);
    (void)cr;
}

/* Classify a resolved upstream address: 0 public, 1 loopback/private/
 * unique-local, 2 link-local (always blocked: 169.254.169.254 cloud
 * metadata, fe80::/10). Map IPv4-mapped IPv6 to its IPv4 class. */
static int addr_block_class(const struct sockaddr *sa) {
    if (sa->sa_family == AF_INET) {
        const unsigned char *b = (const unsigned char *)&((const struct sockaddr_in *)sa)->sin_addr.s_addr;
        if (b[0] == 169 && b[1] == 254) return 2;
        if (b[0] == 127 || b[0] == 10 || b[0] == 0) return 1;
        if (b[0] == 172 && b[1] >= 16 && b[1] <= 31) return 1;
        if (b[0] == 192 && b[1] == 168) return 1;
        return 0;
    }
    if (sa->sa_family == AF_INET6) {
        const unsigned char *b = ((const struct sockaddr_in6 *)sa)->sin6_addr.s6_addr;
        static const unsigned char mapped[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (memcmp(b, mapped, 12) == 0) {
            const unsigned char *v4 = b + 12;
            if (v4[0] == 169 && v4[1] == 254) return 2;
            if (v4[0] == 127 || v4[0] == 10 || v4[0] == 0) return 1;
            if (v4[0] == 172 && v4[1] >= 16 && v4[1] <= 31) return 1;
            if (v4[0] == 192 && v4[1] == 168) return 1;
            return 0;
        }
        if (b[0] == 0xfe && (b[1] & 0xc0) == 0x80) return 2; /* fe80::/10 */
        if (IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)sa)->sin6_addr)) return 1;
        if ((b[0] & 0xfe) == 0xfc) return 1; /* fc00::/7 */
        return 0;
    }
    return 0;
}

static int host_is_ip_literal(const char *host) {
    struct in_addr a4;
    struct in6_addr a6;
    return inet_pton(AF_INET, host, &a4) == 1 || inet_pton(AF_INET6, host, &a6) == 1;
}

static int connect_upstream(const char *host, int port) {
    char portbuf[32];
    snprintf(portbuf, sizeof(portbuf), "%d", port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portbuf, &hints, &res) != 0) return -1;
    /* SSRF guard on the RESOLVED addresses (same lookup we connect to,
     * so no re-resolution race): an allowed hostname that resolves to
     * loopback/private/link-local is refused — unless the operator
     * literally allowlisted that IP (tests/upstreams on loopback).
     * Link-local (cloud metadata) is refused unconditionally. This
     * also neutralizes decimal-IP forms (2130706433) and trailing-dot
     * loopback names, which resolve here but match no literal rule. */
    int literal = host_is_ip_literal(host);
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        int cls = addr_block_class(ai->ai_addr);
        if (cls == 2) continue;
        if (cls == 1 && !literal) continue;
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv; tv.tv_sec = 10; tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd); fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static void send_status(int fd, int code, const char *text) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf),
                     "HTTP/1.1 %d %s\r\nContent-Type: text/plain\r\n"
                     "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     code, (code == 403 ? "Forbidden" : "Error"),
                     strlen(text), text);
    write_all(fd, buf, (size_t)n);
}

/* Split "host[:port]" in place. Returns port or -1. */
static int split_hostport(char *authority, char **host_out) {
    *host_out = authority;
    char *colon = strrchr(authority, ':');
    if (colon && strchr(authority, ']') == NULL) {
        /* Only treat as port if what follows is all digits. */
        int digits = colon[1] != '\0';
        for (char *p = colon + 1; *p; p++) if (!isdigit((unsigned char)*p)) digits = 0;
        if (digits) {
            int port = atoi(colon + 1);
            *colon = '\0';
            return port;
        }
    }
    return -1;
}

static char *header_value(const char *headers, const char *name) {
    size_t nl = strlen(name);
    const char *p = headers;
    while (*p) {
        const char *line_end = strstr(p, "\r\n");
        size_t llen = line_end ? (size_t)(line_end - p) : strlen(p);
        if (llen > nl && strncasecmp(p, name, nl) == 0 && p[nl] == ':') {
            const char *v = p + nl + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t vl = llen - (size_t)(v - p);
            while (vl > 0 && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
            return nv_xstrndup(v, vl);
        }
        if (!line_end) break;
        p = line_end + 2;
    }
    return NULL;
}

#ifdef HAVE_OPENSSL
/* --- TLS MITM (mitm=on): decrypt CONNECT tunnels from the guest,
 * swap fake->real tokens in the inner HTTPS request, re-encrypt to the
 * real upstream (certificate VERIFIED against system roots). The CA
 * lives in the config dir (key 0600); guests trust it via the injected
 * bundle/env (see guest_prep_agent). Without this, HTTPS tunnels are
 * opaque and tokens inside TLS cannot be swapped. --- */

static X509 *g_ca_cert = NULL;
static EVP_PKEY *g_ca_key = NULL;
static int g_ca_tried = 0;
static char g_ca_cert_path[1024];
static char g_ca_key_path[1024];

static EVP_PKEY *gen_rsa_key(int bits) {
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL);
    if (!c) return NULL;
    EVP_PKEY *key = NULL;
    if (EVP_PKEY_keygen_init(c) <= 0 || EVP_PKEY_CTX_set_rsa_keygen_bits(c, bits) <= 0 ||
        EVP_PKEY_keygen(c, &key) <= 0)
        key = NULL;
    EVP_PKEY_CTX_free(c);
    return key;
}

static EVP_PKEY *gen_ec_key(void) {
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
    if (!c) return NULL;
    EVP_PKEY *params = NULL, *key = NULL;
    if (EVP_PKEY_paramgen_init(c) > 0 &&
        EVP_PKEY_CTX_set_ec_paramgen_curve_nid(c, NID_X9_62_prime256v1) > 0 &&
        EVP_PKEY_paramgen(c, &params) > 0) {
        EVP_PKEY_CTX *kc = EVP_PKEY_CTX_new(params, NULL);
        if (kc && EVP_PKEY_keygen_init(kc) > 0 && EVP_PKEY_keygen(kc, &key) <= 0) key = NULL;
        EVP_PKEY_CTX_free(kc);
    }
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(params);
    return key;
}

static int x509_add_ext(X509 *x, X509 *issuer_for_ctx, int nid, const char *val) {
    X509V3_CTX ctx;
    X509V3_set_ctx(&ctx, issuer_for_ctx ? issuer_for_ctx : x, x, NULL, NULL, 0);
    X509_EXTENSION *e = X509V3_EXT_conf_nid(NULL, &ctx, nid, val);
    if (!e) return -1;
    int ok = X509_add_ext(x, e, -1);
    X509_EXTENSION_free(e);
    return ok ? 0 : -1;
}

/* Issue a cert. issuer_cert==NULL means self-signed (the MITM CA). */
static X509 *make_cert(EVP_PKEY *subj_pub, const char *cn, int is_ca,
                       const char *san, X509 *issuer_cert, EVP_PKEY *sign_key, long days) {
    static long serial_seed = 0;
    X509 *x = X509_new();
    if (!x) return NULL;
    char cnbuf[65];
    snprintf(cnbuf, sizeof(cnbuf), "%s", cn);
    long serial = (long)time(NULL) ^ ((long)getpid() << 16) ^ (++serial_seed * 7919);
    ASN1_INTEGER_set(X509_get_serialNumber(x), serial);
    X509_gmtime_adj(X509_getm_notBefore(x), -86400);
    X509_gmtime_adj(X509_getm_notAfter(x), days * 86400L);
    if (X509_set_pubkey(x, subj_pub) != 1) { X509_free(x); return NULL; }
    /* OpenSSL 4 returns const X509_NAME*; x is ours (non-const), so the
     * cast is safe and compiles on both 3.x and 4.x. */
    X509_NAME *subj = (X509_NAME *)X509_get_subject_name(x);
    if (X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC,
                                   (const unsigned char *)cnbuf, -1, -1, 0) != 1) {
        X509_free(x); return NULL;
    }
    X509_set_issuer_name(x, issuer_cert ? (X509_NAME *)X509_get_subject_name(issuer_cert) : subj);
    X509 *ctx_cert = issuer_cert ? issuer_cert : x;
    if (x509_add_ext(x, ctx_cert, NID_basic_constraints,
                     is_ca ? "critical,CA:true" : "critical,CA:false") != 0 ||
        x509_add_ext(x, ctx_cert, NID_key_usage,
                     is_ca ? "critical,keyCertSign,cRLSign"
                           : "critical,digitalSignature,keyEncipherment") != 0) {
        X509_free(x); return NULL;
    }
    if (is_ca)
        x509_add_ext(x, ctx_cert, NID_subject_key_identifier, "hash");
    else
        x509_add_ext(x, ctx_cert, NID_authority_key_identifier, "keyid");
    if (san && x509_add_ext(x, ctx_cert, NID_subject_alt_name, san) != 0) {
        X509_free(x); return NULL;
    }
    if (X509_sign(x, sign_key, EVP_sha256()) <= 0) { X509_free(x); return NULL; }
    return x;
}

static int write_key_0600(const char *path, EVP_PKEY *key) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    (void)fchmod(fd, 0600);
    FILE *f = fdopen(fd, "w");
    if (!f) { close(fd); return -1; }
    int ok = PEM_write_PrivateKey(f, key, NULL, NULL, 0, NULL, NULL);
    fclose(f);
    return ok == 1 ? 0 : -1;
}

static const char *mitm_ensure_ca(void) {
    if (g_ca_cert) return g_ca_cert_path;
    if (g_ca_tried) return NULL;
    g_ca_tried = 1;
    nv_mkdir_p(nv_config_dir());
    snprintf(g_ca_cert_path, sizeof(g_ca_cert_path), "%s/mitm-ca.crt", nv_config_dir());
    snprintf(g_ca_key_path, sizeof(g_ca_key_path), "%s/mitm-ca.key", nv_config_dir());
    FILE *f = fopen(g_ca_key_path, "rb");
    if (f) { g_ca_key = PEM_read_PrivateKey(f, NULL, NULL, NULL); fclose(f); }
    f = fopen(g_ca_cert_path, "rb");
    if (f) { g_ca_cert = PEM_read_X509(f, NULL, NULL, NULL); fclose(f); }
    if (g_ca_key && g_ca_cert) return g_ca_cert_path;
    EVP_PKEY_free(g_ca_key); g_ca_key = NULL;
    X509_free(g_ca_cert); g_ca_cert = NULL;
    g_ca_key = gen_rsa_key(2048);
    if (!g_ca_key) return NULL;
    EVP_PKEY *pub = g_ca_key;
    X509 *cert = make_cert(pub, "NanoVM MITM CA", 1, NULL, NULL, g_ca_key, 3650);
    if (!cert) return NULL;
    if (write_key_0600(g_ca_key_path, g_ca_key) != 0) { X509_free(cert); return NULL; }
    f = fopen(g_ca_cert_path, "wb");
    if (!f) { X509_free(cert); return NULL; }
    int ok = PEM_write_X509(f, cert);
    fclose(f);
    if (ok != 1) { X509_free(cert); return NULL; }
    g_ca_cert = cert;
    fprintf(stderr, "nanovm proxy: MITM CA generated: %s (key %s, 0600)\n",
            g_ca_cert_path, g_ca_key_path);
    return g_ca_cert_path;
}

/* --- per-host leaf certificates (cached; children inherit the CA) --- */
typedef struct { char host[512]; SSL_CTX *ctx; X509 *cert; EVP_PKEY *key; } Leaf;
static Leaf g_leaves[64];
static int g_nleaves = 0;

/* Strip [] around IPv6/host and validate charset for CN/SAN use. */
static void sanitize_host(const char *in, char *out, size_t outsz) {
    const char *s = in;
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '[' && s[n - 1] == ']') { s++; n -= 2; }
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < outsz; i++) {
        unsigned char c = (unsigned char)s[i];
        if (isalnum(c) || c == '.' || c == '-' || c == '_' || c == ':') out[o++] = (char)c;
    }
    out[o] = '\0';
    if (!o) snprintf(out, outsz, "%s", "unknown");
}

static SSL_CTX *leaf_ctx_for(const char *host_in, X509 **cert_out, EVP_PKEY **key_out) {
    char host[512];
    sanitize_host(host_in, host, sizeof(host));
    for (int i = 0; i < g_nleaves; i++)
        if (!strcmp(g_leaves[i].host, host)) {
            if (cert_out) *cert_out = g_leaves[i].cert;
            if (key_out) *key_out = g_leaves[i].key;
            return g_leaves[i].ctx;
        }
    if (g_nleaves >= 64 || !g_ca_cert || !g_ca_key) return NULL;
    EVP_PKEY *key = gen_ec_key();
    if (!key) key = gen_rsa_key(2048);
    if (!key) return NULL;
    char san[640];
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, host, &a4) == 1 || inet_pton(AF_INET6, host, &a6) == 1)
        snprintf(san, sizeof(san), "IP:%s", host);
    else
        snprintf(san, sizeof(san), "DNS:%s", host);
    X509 *cert = make_cert(key, host, 0, san, g_ca_cert, g_ca_key, 825);
    if (!cert) { EVP_PKEY_free(key); return NULL; }
    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx || SSL_CTX_use_certificate(ctx, cert) != 1 ||
        SSL_CTX_use_PrivateKey(ctx, key) != 1 || SSL_CTX_check_private_key(ctx) != 1) {
        if (ctx) SSL_CTX_free(ctx);
        X509_free(cert); EVP_PKEY_free(key);
        return NULL;
    }
    Leaf *lf = &g_leaves[g_nleaves++];
    snprintf(lf->host, sizeof(lf->host), "%s", host);
    lf->ctx = ctx; lf->cert = cert; lf->key = key;
    if (cert_out) *cert_out = cert;
    if (key_out) *key_out = key;
    return ctx;
}

static int mitm_sni_cb(SSL *ssl, int *ad, void *arg) {
    (void)ad;
    const char *sn = SSL_get_servername(ssl, TLSEXT_NAMETYPE_host_name);
    const char *h = (sn && *sn) ? sn : (const char *)arg;
    SSL_CTX *lc = leaf_ctx_for(h, NULL, NULL);
    if (!lc) return SSL_TLSEXT_ERR_ALERT_FATAL;
    SSL_set_SSL_CTX(ssl, lc);
    return SSL_TLSEXT_ERR_OK;
}

static int mitm_debug(void);

static int ssl_write_all(SSL *s, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        int n = SSL_write(s, buf + off, (int)(len - off));
        if (n <= 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

/* Read until \r\n\r\n over TLS. *out = header block incl. terminator
 * (*outlen bytes, NUL-terminated); left/leftlen = body prefix bytes
 * already read past the headers. 0 on success. */
static int ssl_read_headers(SSL *s, char **out, size_t *outlen, char **left, size_t *leftlen) {
    char *acc = NULL;
    size_t len = 0, cap = 0;
    char tmp[8192];
    for (;;) {
        int n = SSL_read(s, tmp, sizeof(tmp));
        if (mitm_debug()) fprintf(stderr, "mitm: ssl_read_headers chunk n=%d err=%d\n", n, SSL_get_error(s, n));
        if (n <= 0) { free(acc); return -1; }
        if (len + (size_t)n > MAX_HEADER) { free(acc); return -1; }
        buf_append(&acc, &len, &cap, tmp, (size_t)n);
        char *sep = strstr(acc, "\r\n\r\n");
        if (sep) {
            size_t off = (size_t)(sep - acc) + 4;
            *out = acc;
            *outlen = off;
            size_t ll = len - off;
            *leftlen = ll;
            *left = nv_xmalloc(ll + 1);
            memcpy(*left, acc + off, ll);
            (*left)[ll] = '\0';
            return 0;
        }
    }
}

static int ssl_write_chunk(SSL *s, const char *data, size_t len) {
    char hdr[32];
    int hn = snprintf(hdr, sizeof(hdr), "%zx\r\n", len);
    if (ssl_write_all(s, hdr, (size_t)hn) != 0) return -1;
    if (len && ssl_write_all(s, data, len) != 0) return -1;
    return ssl_write_all(s, "\r\n", 2);
}

/* Decrypt one inner HTTPS request from the guest, swap tokens, verify
 * and forward over a fresh TLS connection upstream, then relay the
 * response back (reverse-filtered, chunked). One request per tunnel. */
static int mitm_debug(void) {
    static int v = -1;
    if (v < 0) v = getenv("NANOVM_PROXY_DEBUG") ? 1 : 0;
    return v;
}

static void handle_mitm_inner(int cfd, SSL *cssl, const char *tgt_host, int tgt_port) {
    char *raw = NULL, *left = NULL;
    size_t rawlen = 0, leftlen = 0;
    if (ssl_read_headers(cssl, &raw, &rawlen, &left, &leftlen) != 0) return;

    /* Parse request line; normalize absolute-form to origin-form. */
    char firstline[8192];
    {
        const char *eol = strstr(raw, "\r\n");
        size_t ll = eol ? (size_t)(eol - raw) : strlen(raw);
        if (ll >= sizeof(firstline)) ll = sizeof(firstline) - 1;
        memcpy(firstline, raw, ll);
        firstline[ll] = '\0';
    }
    char method[32] = "", target[4096] = "", version[32] = "";
    if (sscanf(firstline, "%31s %4095s %31s", method, target, version) < 2) {
        free(raw); free(left); return;
    }
    if (mitm_debug()) fprintf(stderr, "mitm: inner %s %s -> %s:%d\n", method, target, tgt_host, tgt_port);
    const char *origin = target;
    if (strncmp(target, "http://", 7) == 0 || strncmp(target, "https://", 8) == 0) {
        const char *a = strstr(target, "://") + 3;
        const char *slash = strchr(a, '/');
        origin = slash ? slash : "/";
    }
    /* Rebuild headers: origin-form line, drop Proxy-* headers, keep the
     * rest (Host included), then token-swap + Connection: close. */
    char *built = NULL;
    size_t blen = 0;
    FILE *ms = open_memstream(&built, &blen);
    if (!ms) { free(raw); free(left); return; }
    fprintf(ms, "%s %s %s\r\n", method, origin, *version ? version : "HTTP/1.1");
    {
        const char *lp = strstr(raw, "\r\n");
        lp = lp ? lp + 2 : NULL;
        size_t hdr_total = rawlen;
        while (lp && (size_t)(lp - raw) < hdr_total && *lp) {
            const char *le = strstr(lp, "\r\n");
            size_t ll = le ? (size_t)(le - lp) : strlen(lp);
            if (ll == 0) break;
            if (!(ll >= 6 && strncasecmp(lp, "Proxy-", 6) == 0))
                fprintf(ms, "%.*s\r\n", (int)ll, lp);
            if (!le) break;
            lp = le + 2;
        }
    }
    fclose(ms);
    free(raw); raw = NULL;
    /* built ends with the last header line's CRLF (no blank line yet,
     * unless there were fallback cases) — normalize ending, swap, send. */
    char *swapped = apply_subs(built);
    free(built);
    size_t swl = strlen(swapped);
    while (swl >= 2 && swapped[swl - 2] == '\r' && swapped[swl - 1] == '\n') swl -= 2;
    /* strip any trailing CRLFCRLF fully */
    while (swl >= 2 && swapped[swl - 2] == '\r' && swapped[swl - 1] == '\n') swl -= 2;
    char *final = nv_xmalloc(swl + 32);
    memcpy(final, swapped, swl);
    strcpy(final + swl, "\r\nConnection: close\r\n\r\n");
    free(swapped);

    int ufd = connect_upstream(tgt_host, tgt_port);
    if (ufd < 0) { free(final); free(left); return; }
    SSL_CTX *uctx = SSL_CTX_new(TLS_client_method());
    SSL *ussl = uctx ? SSL_new(uctx) : NULL;
    if (!ussl) { close(ufd); if (uctx) SSL_CTX_free(uctx); free(final); free(left); return; }
    BIO *ubio = BIO_new_socket(ufd, BIO_NOCLOSE);
    SSL_set_bio(ussl, ubio, ubio);
    SSL_CTX_set_default_verify_paths(uctx);
    SSL_set_verify(ussl, SSL_VERIFY_PEER, NULL);
    {
        char clean[512];
        sanitize_host(tgt_host, clean, sizeof(clean));
        /* SSL_set1_host is deprecated since OpenSSL 4.0; the verify-param
         * API is the supported replacement on both 3.x and 4.x. */
        {
            X509_VERIFY_PARAM *vparam = SSL_get0_param(ussl);
            struct in_addr pa4;
            struct in6_addr pa6;
            if (vparam) {
                if (inet_pton(AF_INET, clean, &pa4) == 1 || inet_pton(AF_INET6, clean, &pa6) == 1)
                    (void)X509_VERIFY_PARAM_set1_ip_asc(vparam, clean);
                else
                    (void)X509_VERIFY_PARAM_set1_host(vparam, clean, 0);
            }
        }
        if (!host_is_ip_literal(clean)) (void)SSL_set_tlsext_host_name(ussl, clean);
    }
    {
        static const unsigned char alpn[] = { 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
        SSL_set_alpn_protos(ussl, alpn, sizeof(alpn));
    }
    if (mitm_debug()) { fprintf(stderr, "mitm: forwarding headers:\n%s---end headers---\n", final); fflush(stderr); }
    if (mitm_debug()) fprintf(stderr, "mitm: upstream tcp connected fd=%d, starting TLS\n", ufd);
    if (SSL_connect(ussl) != 1) {
        if (mitm_debug()) fprintf(stderr, "mitm: upstream TLS connect failed: %s\n", ERR_error_string(ERR_get_error(), NULL));
        const char *msg502 = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ssl_write_all(cssl, msg502, strlen(msg502));
        SSL_free(ussl); SSL_CTX_free(uctx); close(ufd);
        free(final); free(left);
        return;
    }
    if (ssl_write_all(ussl, final, strlen(final)) != 0 ||
        (leftlen && ssl_write_all(ussl, left, leftlen) != 0)) {
        SSL_free(ussl); SSL_CTX_free(uctx); close(ufd);
        free(final); free(left);
        return;
    }
    free(final); free(left); left = NULL; leftlen = 0;

    /* Response headers: reverse-filter; re-frame chunked unless the
     * upstream itself used chunked (then headers-only filtering). */
    char *rraw = NULL, *rleft = NULL;
    size_t rrawlen = 0, rleftlen = 0;
    if (mitm_debug()) fprintf(stderr, "mitm: request forwarded upstream, reading response headers\n");
    if (ssl_read_headers(ussl, &rraw, &rrawlen, &rleft, &rleftlen) != 0) {
        if (mitm_debug()) fprintf(stderr, "mitm: upstream response headers read failed\n");
        SSL_free(ussl); SSL_CTX_free(uctx); close(ufd);
        return;
    }
    if (mitm_debug()) fprintf(stderr, "mitm: response headers %zu bytes, leftover %zu\n", rrawlen, rleftlen);
    char *te = header_value(rraw, "Transfer-Encoding");
    int chunked_up = (te && strcasestr(te, "chunked") != NULL);
    free(te);
    int filter_body = !chunked_up;
    if (filter_body) {
        char *nh = NULL;
        size_t nhsz = 0;
        FILE *rms = open_memstream(&nh, &nhsz);
        if (rms) {
            const char *lp = rraw;
            while (lp && (size_t)(lp - rraw) < rrawlen && *lp) {
                const char *le = strstr(lp, "\r\n");
                size_t ll = le ? (size_t)(le - lp) : strlen(lp);
                if (ll == 0) break;
                if (!(ll >= 15 && strncasecmp(lp, "Content-Length:", 15) == 0) &&
                    !(ll >= 11 && strncasecmp(lp, "Connection:", 11) == 0))
                    fprintf(rms, "%.*s\r\n", (int)ll, lp);
                if (!le) break;
                lp = le + 2;
            }
            fprintf(rms, "Transfer-Encoding: chunked\r\n\r\n");
            fclose(rms);
            char *fh = reverse_subs_str(nh);
            ssl_write_all(cssl, fh, strlen(fh));
            free(fh); free(nh);
        }
    } else {
        char *fh = reverse_subs_str(rraw);
        ssl_write_all(cssl, fh, strlen(fh));
        free(fh);
    }
    free(rraw);

    /* Relay loop (poll + SSL_pending; blocking fds have timeouts). */
    size_t holdback = 0;
    for (int i = 0; i < g_nsubs; i++) {
        size_t rl = strlen(g_subs[i].real);
        if (rl > 0 && rl - 1 > holdback) holdback = rl - 1;
    }
    char *pend = NULL;
    size_t plen = 0, pcap = 0;
    if (rleftlen) {
        buf_append(&pend, &plen, &pcap, rleft, rleftlen);
        if (filter_body) {
            size_t nl = 0;
            char *nx = reverse_subs_len(pend, plen, &nl);
            free(pend); pend = nx; plen = nl; pcap = nl + 1;
        }
    }
    free(rleft); rleft = NULL; rleftlen = 0;
    int c_open = 1, done = 0;
    char tmp[16384];
    while (!done) {
        struct pollfd p[2];
        p[0].fd = cfd; p[0].events = POLLIN; p[0].revents = 0;
        p[1].fd = ufd; p[1].events = POLLIN; p[1].revents = 0;
        int pr = poll(p, 2, 100);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        /* client -> upstream (plain forward of remaining body) */
        if (c_open && (SSL_pending(cssl) > 0 || (p[0].revents & (POLLIN | POLLHUP | POLLERR)))) {
            int n = SSL_read(cssl, tmp, sizeof(tmp));
            if (n > 0) ssl_write_all(ussl, tmp, (size_t)n);
            else c_open = 0;
        }
        /* upstream -> client */
        if (SSL_pending(ussl) > 0 || (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            int n = SSL_read(ussl, tmp, sizeof(tmp));
            if (n > 0) {
                if (!filter_body) {
                    ssl_write_all(cssl, tmp, (size_t)n);
                } else {
                    buf_append(&pend, &plen, &pcap, tmp, (size_t)n);
                    size_t nl = 0;
                    char *nx = reverse_subs_len(pend, plen, &nl);
                    free(pend); pend = nx; plen = nl; pcap = nl + 1;
                    if (plen > holdback) {
                        size_t emit = plen - holdback;
                        ssl_write_chunk(cssl, pend, emit);
                        memmove(pend, pend + emit, plen - emit);
                        plen -= emit;
                        pend[plen] = '\0';
                    }
                }
            } else {
                if (filter_body) {
                    if (plen > 0) ssl_write_chunk(cssl, pend, plen);
                    ssl_write_chunk(cssl, "", 0);
                }
                done = 1;
            }
        }
    }
    free(pend);
    SSL_free(ussl);
    SSL_CTX_free(uctx);
    close(ufd);
}

#endif /* HAVE_OPENSSL */

static void handle_client(int cfd) {
    struct timeval tv; tv.tv_sec = 30; tv.tv_usec = 0;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    Reader cr = { .fd = cfd, .start = 0, .end = 0 };
    size_t hdr_len = 0, body_off = 0;
    char *raw = read_headers(&cr, &hdr_len, &body_off);
    if (!raw) { send_status(cfd, 400, "nanovm proxy: bad or oversized request headers\n"); return; }

    /* Work on a NUL-terminated copy of just the header block. */
    char *headers = nv_xstrndup(raw, hdr_len + 4);
    char firstline[8192];
    {
        const char *eol = strstr(headers, "\r\n");
        size_t ll = eol ? (size_t)(eol - headers) : strlen(headers);
        if (ll >= sizeof(firstline)) ll = sizeof(firstline) - 1;
        memcpy(firstline, headers, ll);
        firstline[ll] = '\0';
    }
    char method[32] = "", target[4096] = "", version[32] = "";
    if (sscanf(firstline, "%31s %4095s %31s", method, target, version) < 2) {
        send_status(cfd, 400, "nanovm proxy: malformed request line\n");
        free(raw); free(headers);
        return;
    }

    char hostbuf[512] = "";
    int is_connect = (strcmp(method, "CONNECT") == 0);
    char *auth_copy = NULL;
    Upstream up = { hostbuf, 80 };

    if (is_connect) {
        auth_copy = nv_xstrdup(target);
        /* Strip any userinfo ("user@host:port") — last '@' wins, same as
         * the plain-HTTP branch, so the rule check sees the real host. */
        char *at = strrchr(auth_copy, '@');
        char *hp = at ? at + 1 : auth_copy;
        char *h = NULL;
        int p = split_hostport(hp, &h);
        snprintf(hostbuf, sizeof(hostbuf), "%s", h);
        up.port = (p > 0) ? p : 443;
        up.host = hostbuf;
    } else if (strncmp(target, "http://", 7) == 0) {
        const char *a = target + 7;
        const char *slash = strchr(a, '/');
        size_t alen = slash ? (size_t)(slash - a) : strlen(a);
        auth_copy = nv_xstrndup(a, alen);
        /* Strip userinfo if present. */
        char *at = strrchr(auth_copy, '@');
        char *h = at ? at + 1 : auth_copy;
        char *hh = NULL;
        int p = split_hostport(h, &hh);
        snprintf(hostbuf, sizeof(hostbuf), "%s", hh);
        up.port = (p > 0) ? p : 80;
        up.host = hostbuf;
        /* Rewrite request line to origin-form AND the Host header to the
         * authority we actually checked+connect to. Forwarding a guest-
         * supplied mismatched Host would let it select a different
         * vhost (possibly an internal admin app) on the allowed IP. */
        const char *origin = slash ? slash : "/";
        char *eol = strstr(headers, "\r\n");
        char authhost[600];
        if (p > 0) snprintf(authhost, sizeof(authhost), "%s:%d", hostbuf, p);
        else snprintf(authhost, sizeof(authhost), "%s", hostbuf);
        char *nh = NULL;
        size_t nhlen = 0;
        FILE *ms = open_memstream(&nh, &nhlen);
        if (!ms) { free(headers); free(raw); free(auth_copy); return; }
        fprintf(ms, "%s %s %s\r\n", method, origin, *version ? version : "HTTP/1.1");
        const char *lp = eol ? eol + 2 : NULL;
        while (lp && *lp) {
            const char *le = strstr(lp, "\r\n");
            size_t ll = le ? (size_t)(le - lp) : strlen(lp);
            if (ll == 0) { fprintf(ms, "\r\n"); break; }
            if (ll > 5 && strncasecmp(lp, "Host:", 5) == 0)
                fprintf(ms, "Host: %s\r\n", authhost);
            else
                fprintf(ms, "%.*s\r\n", (int)ll, lp);
            if (!le) break;
            lp = le + 2;
        }
        fclose(ms);
        free(headers);
        headers = nh;
    } else {
        /* Origin-form: upstream is the Host header (proxy-as-origin, used
         * in tests and simple clients). */
        char *hv = header_value(headers, "Host");
        if (!hv) {
            send_status(cfd, 400, "nanovm proxy: no Host header and request is not absolute-form\n");
            free(raw); free(headers);
            return;
        }
        char *h = NULL;
        int p = split_hostport(hv, &h);
        snprintf(hostbuf, sizeof(hostbuf), "%s", h);
        up.port = (p > 0) ? p : 80;
        up.host = hostbuf;
        free(hv);
    }

    if (!host_allowed(up.host)) {
        fprintf(stderr, "nanovm proxy: DENY %s %s:%d\n", method, up.host, up.port);
        send_status(cfd, 403, "nanovm proxy: domain denied by policy (proxy.conf)\n");
        free(raw); free(headers); free(auth_copy);
        return;
    }
    if (is_connect && !connect_port_allowed(up.port)) {
        fprintf(stderr, "nanovm proxy: DENY CONNECT %s:%d (port not in connect_ports)\n", up.host, up.port);
        send_status(cfd, 403, "nanovm proxy: CONNECT port denied (see connect_ports= in proxy.conf)\n");
        free(raw); free(headers); free(auth_copy);
        return;
    }
    /* Guard against proxy-to-itself loops (e.g. a test client probing the
     * proxy port as if it were an origin server). */
    if (up.port == g_listen_port &&
        (strcmp(up.host, "127.0.0.1") == 0 || strcmp(up.host, "localhost") == 0 || strcmp(up.host, "::1") == 0)) {
        send_status(cfd, 502, "nanovm proxy: upstream is this proxy itself\n");
        free(raw); free(headers); free(auth_copy);
        return;
    }
    fprintf(stderr, "nanovm proxy: ALLOW %s %s:%d\n", method, up.host, up.port);

#ifdef HAVE_OPENSSL
    if (is_connect && g_mitm && mitm_ensure_ca()) {
        /* TLS MITM: tell the guest the tunnel is up, then terminate TLS
         * ourselves (per-SNI leaf cert), swap tokens inside, and
         * re-encrypt to the verified upstream. */
        const char *okmsg = "HTTP/1.1 200 Connection Established\r\n\r\n";
        if (write_all(cfd, okmsg, strlen(okmsg)) == 0) {
            SSL_CTX *sctx = SSL_CTX_new(TLS_server_method());
            if (sctx) {
                X509 *dc = NULL;
                EVP_PKEY *dk = NULL;
                if (leaf_ctx_for(up.host, &dc, &dk)) {
                    SSL_CTX_use_certificate(sctx, dc);
                    SSL_CTX_use_PrivateKey(sctx, dk);
                }
                SSL_CTX_set_tlsext_servername_callback(sctx, mitm_sni_cb);
                SSL_CTX_set_tlsext_servername_arg(sctx, (void *)up.host);
                SSL *cssl = SSL_new(sctx);
                if (cssl) {
                    BIO *bio = BIO_new_socket(cfd, BIO_NOCLOSE);
                    SSL_set_bio(cssl, bio, bio);
                    if (SSL_accept(cssl) == 1) {
                        handle_mitm_inner(cfd, cssl, up.host, up.port);
                    } else {
                        fprintf(stderr, "nanovm proxy: MITM TLS handshake failed for %s (%s)\n",
                                up.host, ERR_error_string(ERR_get_error(), NULL));
                        ERR_clear_error();
                    }
                    SSL_free(cssl);
                }
                SSL_CTX_free(sctx);
            }
        }
        free(raw); free(headers); free(auth_copy);
        return;
    }
#endif

    int ufd = connect_upstream(up.host, up.port);
    if (ufd < 0) {
        send_status(cfd, 502, "nanovm proxy: cannot connect to upstream\n");
        free(raw); free(headers); free(auth_copy);
        return;
    }

    Reader ur = { .fd = ufd, .start = 0, .end = 0 };

    if (is_connect) {
        const char *ok = "HTTP/1.1 200 Connection Established\r\n\r\n";
        write_all(cfd, ok, strlen(ok));
        /* NOTE: bytes inside this tunnel are TLS-encrypted end-to-end.
         * The proxy cannot see or swap tokens inside it. */
        relay(cfd, ufd, &cr, &ur);
    } else {
        /* Token swap: replace fake tokens in the header block with the
         * real ones held only by this host process. Logged never. */
        char *swapped = apply_subs(headers);
        write_all(ufd, swapped, strlen(swapped));
        free(swapped);
        free(headers);
        /* Response path: reverse-filter real tokens back to fake ones
         * (an upstream echoing headers must not leak the real token to
         * the guest). We re-frame as chunked with Content-Length removed
         * so the length change cannot corrupt framing. Chunked/1xx
         * upstream responses are forwarded with filtered HEADERS only
         * (documented residual: their bodies are not re-framed). */
        size_t rhl = 0, roff = 0;
        char *rraw = read_headers(&ur, &rhl, &roff);
        if (!rraw) {
            relay(cfd, ufd, &cr, &ur);
        } else {
            char *te = header_value(rraw, "Transfer-Encoding");
            int chunked_resp = (te && strcasestr(te, "chunked") != NULL);
            free(te);
            int interim = (strncmp(rraw, "HTTP/", 5) == 0 && rraw[9] == '1');
            char *hdrblock = nv_xstrndup(rraw, rhl + 4);
            if (chunked_resp || interim) {
                char *fh = reverse_subs_str(hdrblock);
                write_all(cfd, fh, strlen(fh));
                free(fh);
                relay(cfd, ufd, &cr, &ur);
            } else {
                char *nh = NULL;
                size_t nhsz = 0;
                FILE *ms = open_memstream(&nh, &nhsz);
                if (ms) {
                    const char *lp = hdrblock;
                    while (lp && *lp && (size_t)(lp - hdrblock) < rhl) {
                        const char *le = strstr(lp, "\r\n");
                        size_t ll = le ? (size_t)(le - lp) : strlen(lp);
                        if (ll == 0) break;
                        if (!(ll >= 15 && strncasecmp(lp, "Content-Length:", 15) == 0))
                            fprintf(ms, "%.*s\r\n", (int)ll, lp);
                        if (!le) break;
                        lp = le + 2;
                    }
                    fprintf(ms, "Transfer-Encoding: chunked\r\n\r\n");
                    fclose(ms);
                    char *fh = reverse_subs_str(nh);
                    write_all(cfd, fh, strlen(fh));
                    free(fh); free(nh);
                    relay_response_filtered(cfd, ufd, &cr, &ur);
                } else {
                    relay(cfd, ufd, &cr, &ur);
                }
            }
            free(hdrblock);
            free(rraw);
        }
    }
    close(ufd);
    free(raw);
    free(auth_copy);
}

static int is_private_or_loopback_bind(const char *host) {
    if (strcmp(host, "localhost") == 0) return 1;
    struct in_addr a4;
    if (inet_pton(AF_INET, host, &a4) == 1) {
        unsigned char *b = (unsigned char *)&a4.s_addr;
        if (b[0] == 127) return 1;
        if (b[0] == 10) return 1;
        if (b[0] == 192 && b[1] == 168) return 1;
        if (b[0] == 172 && b[1] >= 16 && b[1] <= 31) return 1;
        if (b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0) return 0; /* 0.0.0.0 */
        return 0;
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        if (IN6_IS_ADDR_LOOPBACK(&a6)) return 1;
        if ((a6.s6_addr[0] & 0xfe) == 0xfc) return 1; /* fc00::/7 unique-local */
        return 0;
    }
    return 0; /* unparseable: treat as not safe */
}

static volatile sig_atomic_t g_proxy_stop = 0;
static void on_proxy_stop(int sig) { (void)sig; g_proxy_stop = 1; }

int nv_proxy_main(const char *listen_override, const char *uds_override) {
    nv_mkdir_p(nv_config_dir());
    load_proxy_conf();
    load_secrets();
#ifdef HAVE_OPENSSL
    if (g_mitm && !mitm_ensure_ca()) {
        fprintf(stderr, "nanovm proxy: MITM CA init failed; disabling mitm= (opaque CONNECT tunnels)\n");
        g_mitm = 0;
    }
#else
    if (g_mitm) {
        fprintf(stderr, "nanovm proxy: mitm=on is set but this build has no OpenSSL; HTTPS token swap unavailable\n");
        g_mitm = 0;
    }
#endif
    if (listen_override && *listen_override)
        snprintf(g_listen, sizeof(g_listen), "%s", listen_override);

    if (uds_override && *uds_override) {
        /* Vsock mode: Firecracker forwards guest-initiated vsock
         * connections to this AF_UNIX socket as plain streams. */
        int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (lfd < 0) { perror("nanovm proxy unix socket"); return 1; }
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        if (strlen(uds_override) >= sizeof(addr.sun_path)) {
            fprintf(stderr, "nanovm proxy: uds path too long: %s\n", uds_override);
            close(lfd);
            return 1;
        }
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", uds_override);
        unlink(uds_override);
        if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
            perror("nanovm proxy unix bind");
            close(lfd);
            return 1;
        }
        if (listen(lfd, 64) != 0) { perror("nanovm proxy unix listen"); close(lfd); return 1; }
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = on_proxy_stop;
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        install_child_reaper();
        signal(SIGPIPE, SIG_IGN);
        fprintf(stderr, "nanovm proxy: vsock-uds listening on %s (%d rules, default=%s, %d token substitutions)\n",
                uds_override, g_nrules, g_default_allow ? "allow" : "deny", g_nsubs);
        while (!g_proxy_stop) {
            struct pollfd pfd = { .fd = lfd, .events = POLLIN };
            int pr = poll(&pfd, 1, 500);
            if (pr < 0 && errno == EINTR) continue;
            if (pr <= 0) continue;
            int cfd = accept(lfd, NULL, NULL);
            if (cfd < 0) continue;
            if (g_children >= 128) { close(cfd); continue; } /* fork-flood cap */
            pid_t pid = fork();
            if (pid == 0) {
                close(lfd);
                alarm(120);
                handle_client(cfd);
                close(cfd);
                _exit(0);
            }
            if (pid > 0) g_children++;
            close(cfd);
        }
        close(lfd);
        unlink(uds_override);
        fprintf(stderr, "nanovm proxy: stopped\n");
        return 0;
    }

    char host[256] = "";
    int port = 3128;
    {
        char *copy = nv_xstrdup(g_listen);
        char *colon = strrchr(copy, ':');
        if (colon) {
            *colon = '\0';
            snprintf(host, sizeof(host), "%s", copy);
            port = atoi(colon + 1);
        } else {
            snprintf(host, sizeof(host), "%s", copy);
        }
        free(copy);
    }
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "nanovm proxy: bad listen port in '%s'\n", g_listen);
        return 1;
    }
    g_listen_port = port;
    int public_bind = !is_private_or_loopback_bind(host);
    const char *allowpub = getenv("NANOVM_PROXY_ALLOW_PUBLIC");
    int allow_public = allowpub && *allowpub && strcmp(allowpub, "0") != 0;
    if (public_bind && !allow_public) {
        fprintf(stderr,
                "nanovm proxy: refusing to bind '%s': the proxy holds REAL tokens.\n"
                "Bind loopback or a private (RFC1918) address, e.g. the tap host IP.\n"
                "Override only if you understand the risk: NANOVM_PROXY_ALLOW_PUBLIC=1\n", g_listen);
        return 1;
    }

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("nanovm proxy socket"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) != 1) {
        if (strcmp(host, "localhost") == 0) addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        else if (strcmp(host, "0.0.0.0") == 0) addr.sin_addr.s_addr = htonl(INADDR_ANY);
        else {
            fprintf(stderr, "nanovm proxy: cannot resolve listen host '%s'\n", host);
            close(lfd);
            return 1;
        }
    }
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        perror("nanovm proxy bind");
        close(lfd);
        return 1;
    }
    if (listen(lfd, 64) != 0) { perror("nanovm proxy listen"); close(lfd); return 1; }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_proxy_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    install_child_reaper(); /* reaps + counts connection children */
    signal(SIGPIPE, SIG_IGN);

    fprintf(stderr, "nanovm proxy: listening on %s (%d rules, default=%s, %d token substitutions)\n",
            g_listen, g_nrules, g_default_allow ? "allow" : "deny", g_nsubs);
    fprintf(stderr, "nanovm proxy: guest config: http_proxy=http://%s  https_proxy=http://%s (CONNECT tunnel)\n",
            g_listen, g_listen);
    fprintf(stderr, "nanovm proxy: Ctrl-C to stop.\n");

    while (!g_proxy_stop) {
        struct pollfd pfd = { .fd = lfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr < 0 && errno == EINTR) continue;
        if (pr <= 0) continue;
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        if (g_children >= 128) { close(cfd); continue; } /* fork-flood cap */
        pid_t pid = fork();
        if (pid == 0) {
            close(lfd);
            alarm(120);
            handle_client(cfd);
            close(cfd);
            _exit(0);
        }
        if (pid > 0) g_children++;
        close(cfd);
    }
    close(lfd);
    fprintf(stderr, "nanovm proxy: stopped\n");
    return 0;
}

/* --- daemon management -------------------------------------------------- */

static char *proxy_pidpath(void) {
    return nv_path_join(nv_home(), "proxy.pid");
}
static char *proxy_logpath(void) {
    return nv_path_join(nv_home(), "proxy.log");
}
static pid_t proxy_running_pid(void) {
    char *path = proxy_pidpath();
    char *data = NULL;
    pid_t pid = 0;
    if (nv_read_file(path, &data, NULL) == 0) {
        pid = (pid_t)atoi(data);
        free(data);
    }
    free(path);
    /* Identity check: a stale pidfile after a reboot must not make us
     * signal (or trust) a recycled pid owned by an unrelated process. */
    if (pid > 0 && nv_pid_alive(pid) && nv_pid_cmdline_has(pid, "proxy", "--foreground"))
        return pid;
    return 0;
}

int nv_proxy_start(void) {
    if (proxy_running_pid()) {
        printf("nanovm proxy already running (pid %d)\n", (int)proxy_running_pid());
        return 0;
    }
    nv_mkdir_p(nv_home());
    char *logpath = proxy_logpath();
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (logfd >= 0) { dup2(logfd, STDOUT_FILENO); dup2(logfd, STDERR_FILENO); }
        execl("/proc/self/exe", "nanovm", "proxy", "--foreground", (char *)NULL);
        _exit(127);
    }
    free(logpath);
    char *path = proxy_pidpath();
    char buf[64];
    snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    nv_write_file(path, buf);
    free(path);
    printf("nanovm proxy started (pid %d, log: ~/.local/share/nanovm/proxy.log)\n", (int)pid);
    return 0;
}

int nv_proxy_stop(void) {
    pid_t pid = proxy_running_pid();
    if (!pid) { printf("nanovm proxy is not running\n"); return 0; }
    kill(pid, SIGTERM);
    for (int i = 0; i < 30 && nv_pid_alive(pid); i++) usleep(100000);
    if (nv_pid_alive(pid)) kill(pid, SIGKILL);
    char *path = proxy_pidpath();
    unlink(path);
    free(path);
    printf("nanovm proxy stopped\n");
    return 0;
}

int nv_proxy_status(void) {
    pid_t pid = proxy_running_pid();
    /* Load config for a Docker-like summary. Secret values are counted
     * only — never printed. */
    g_nrules = 0; g_nsubs = 0; g_default_allow = 0;
    snprintf(g_listen, sizeof(g_listen), "%s", "127.0.0.1:3128");
    load_proxy_conf();
    load_secrets();
    printf("proxy: %s\n", pid ? "running" : "stopped");
    if (pid) printf("pid: %d\n", (int)pid);
    printf("listen (tcp daemon): %s\n", g_listen);
    printf("policy: default=%s, %d allow/deny rule(s), %d token substitution(s)\n",
           g_default_allow ? "allow" : "deny", g_nrules, g_nsubs);
    {
        char capath[1024];
        snprintf(capath, sizeof(capath), "%s/mitm-ca.crt", nv_config_dir());
#ifdef HAVE_OPENSSL
        printf("mitm: %s (compiled in), CA: %s\n", g_mitm ? "on" : "off",
               nv_exists(capath) ? capath : "(generated on first mitm=on use)");
#else
        printf("mitm: off (NOT compiled in: needs OpenSSL headers at build time)\n");
#endif
    }
    printf("vsock mode: per-VM proxy listeners are spawned automatically by `nanovm run --net vsock`\n");
    char *logpath = proxy_logpath();
    printf("log: %s\n", logpath);
    free(logpath);
    return 0;
}

int nv_proxy_test(const char *hostarg) {
    if (!hostarg || !*hostarg) {
        fprintf(stderr, "usage: nanovm proxy test <host>\n");
        return 2;
    }
    load_proxy_conf();
    load_secrets();
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", hostarg);
    char *slash = strchr(buf, '/');
    if (slash) *slash = '\0';
    char *host = NULL;
    split_hostport(buf, &host);
    int allowed = host_allowed(host);
    printf("%s %s\n", allowed ? "allow" : "deny", host);
    int any = 0;
    for (int i = 0; i < g_nrules; i++) {
        if (host_matches(g_rules[i].pattern, host)) {
            printf("  matched %s=%s\n", g_rules[i].allow ? "allow" : "deny", g_rules[i].pattern);
            any = 1;
        }
    }
    if (!any) printf("  no rule matched (default=%s)\n", g_default_allow ? "allow" : "deny");
    printf("  (%d rule(s), %d token substitution(s) loaded)\n", g_nrules, g_nsubs);
    return allowed ? 0 : 1;
}

/* --- agent/dev presets -------------------------------------------------- */

void nv_proxy_mitm_info(char *buf, size_t bufsz) {
    static int loaded = 0;
    if (!loaded) { load_proxy_conf(); loaded = 1; }
    char capath[1024];
    snprintf(capath, sizeof(capath), "%s/mitm-ca.crt", nv_config_dir());
#ifdef HAVE_OPENSSL
    snprintf(buf, bufsz, "mitm: %s (compiled in, OpenSSL), CA: %s",
             g_mitm ? "on" : "off", nv_exists(capath) ? capath : "(generated on first mitm=on use)");
#else
    snprintf(buf, bufsz, "mitm: off (NOT compiled in: needs OpenSSL headers at build time)");
#endif
}



const char *nv_proxy_ensure_ca(void) {
#ifdef HAVE_OPENSSL
    return mitm_ensure_ca();
#else
    return NULL;
#endif
}

int nv_proxy_preset_list_cmd(void) {
    int na = 0, np = 0;
    const NvAgentPreset *as = nv_agent_list(&na);
    const NvProxyPreset *ps = nv_proxy_preset_list(&np);
    printf("%-14s %-28s %s\n", "PRESET", "LABEL", "DOMAINS / FAKE-TOKEN ENV VARS IN GUEST");
    for (int i = 0; i < na; i++) {
        printf("%-14s %-28s ", as[i].name, as[i].label);
        int first = 1;
        for (const char *const *d = as[i].domains; *d; d++) {
            printf("%s%s", first ? "" : ", ", *d);
            first = 0;
        }
        printf("\n%-14s %-28s ", "", "");
        first = 1;
        for (const NvAgentEnv *e = as[i].envs; e && e->env; e++) {
            printf("%s%s", first ? "" : ", ", e->env);
            first = 0;
        }
        printf("\n");
    }
    for (int i = 0; i < np; i++) {
        printf("%-14s %-28s ", ps[i].name, ps[i].label);
        int first = 1;
        for (const char *const *d = ps[i].domains; *d; d++) {
            printf("%s%s", first ? "" : ", ", *d);
            first = 0;
        }
        printf("\n");
    }
    printf("Apply one with: nanovm proxy preset apply <name>\n");
    return 0;
}

static int file_has_allow(const char *content, const char *domain) {
    char *copy = nv_xstrdup(content);
    char *save = NULL;
    int found = 0;
    for (char *line = strtok_r(copy, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
        char *t = nv_trim(line);
        if (strncmp(t, "allow=", 6) != 0) continue;
        char *v = nv_trim(t + 6);
        char lv[256], ld[256];
        lower_copy(lv, sizeof(lv), v);
        lower_copy(ld, sizeof(ld), domain);
        if (!strcmp(lv, ld)) found = 1;
    }
    free(copy);
    return found;
}

static int file_has_fake(const char *content, const char *fake) {
    char *copy = nv_xstrdup(content);
    char *save = NULL;
    int found = 0;
    for (char *line = strtok_r(copy, "\n", &save); line && !found; line = strtok_r(NULL, "\n", &save)) {
        char *t = nv_trim(line);
        if (!*t || *t == '#') continue;
        if (strncmp(t, "sub=", 4) == 0) t += 4;
        char *arrow = strstr(t, "=>");
        if (!arrow) continue;
        char saved = *arrow;
        *arrow = '\0';
        char *name = nv_trim(t);
        if (!strcmp(name, fake)) found = 1;
        *arrow = saved;
    }
    free(copy);
    return found;
}

static int apply_preset_internal(const char *name, int verbose, int *changed_out) {
    if (changed_out) *changed_out = 0;
    const NvAgentPreset *agent = nv_agent_lookup(name);
    const NvProxyPreset *pp = agent ? NULL : nv_proxy_preset_lookup(name);
    if (!agent && !pp) {
        fprintf(stderr, "nanovm proxy preset: unknown preset '%s'\n", name ? name : "");
        fprintf(stderr, "Available: ");
        int na = 0, np = 0;
        const NvAgentPreset *as = nv_agent_list(&na);
        const NvProxyPreset *ps = nv_proxy_preset_list(&np);
        for (int i = 0; i < na; i++) fprintf(stderr, "%s%s", i ? " " : "", as[i].name);
        for (int i = 0; i < np; i++) fprintf(stderr, " %s", ps[i].name);
        fprintf(stderr, "\n(run `nanovm proxy preset ls` for details)\n");
        return 2;
    }
    nv_mkdir_p(nv_config_dir());
    char secpath[1024];
    snprintf(secpath, sizeof(secpath), "%s/secrets.conf", nv_config_dir());

    /* --- proxy.conf: add missing allow= lines (+ mitm=on for agents) --- */
    char confpath[1024];
    snprintf(confpath, sizeof(confpath), "%s/proxy.conf", nv_config_dir());
    char *conf = NULL;
    if (nv_read_file(confpath, &conf, NULL) != 0)
        conf = nv_xstrdup("# NanoVM proxy.conf (created by `nanovm proxy preset apply`)\n"
                          "listen=127.0.0.1:3128\ndefault=deny\n");
    char *out = NULL;
    size_t olen = 0;
    FILE *ms = open_memstream(&out, &olen);
    if (!ms) { free(conf); return 1; }
    fputs(conf, ms);
    if (olen == 0 || out[olen - 1] != '\n') fputc('\n', ms);
    int added_domains = 0;
    const char *const *doms = agent ? agent->domains : pp->domains;
    for (const char *const *d = doms; *d; d++) {
        if (!file_has_allow(conf, *d)) {
            fprintf(ms, "allow=%s\n", *d);
            added_domains++;
        }
    }
    int want_mitm = agent != NULL;
    int added_mitm = 0;
    if (want_mitm && !strstr(conf, "mitm=")) {
#ifdef HAVE_OPENSSL
        fprintf(ms, "mitm=on\n");
        added_mitm = 1;
#else
        fprintf(ms, "# mitm=on (uncomment after rebuilding with OpenSSL headers:\n"
                    "# HTTPS token swap for agents needs the TLS MITM build)\n");
#endif
    }
    fclose(ms);
    int rc = nv_write_file(confpath, out);
    free(out);
    free(conf);
    if (rc != 0) {
        fprintf(stderr, "nanovm: cannot write %s\n", confpath);
        return 1;
    }

    /* --- secrets.conf: add missing fake->placeholder lines ------------- */
    int added_secrets = 0;
    if (agent) {
        struct stat st;
        int existed = stat(secpath, &st) == 0;
        if (existed && (st.st_mode & 0077) != 0) {
            fprintf(stderr,
                    "nanovm: refusing to touch %s (mode %03o is group/world readable).\n"
                    "Fix first: chmod 600 %s\n",
                    secpath, (unsigned)(st.st_mode & 0777), secpath);
            if (changed_out) *changed_out = added_domains + added_mitm;
            return 1;
        }
        char *sec = NULL;
        if (!existed || nv_read_file(secpath, &sec, NULL) != 0) {
            free(sec);
            sec = nv_xstrdup("# NanoVM secrets: sub=FAKE_TOKEN_IN_GUEST=>REAL_TOKEN_ON_HOST\n"
                             "# The guest only ever sees the FAKE values. Fill in the REAL\n"
                             "# values below, keep this file chmod 600, never commit it.\n");
        }
        out = NULL; olen = 0;
        ms = open_memstream(&out, &olen);
        if (!ms) { free(sec); return 1; }
        fputs(sec, ms);
        if (olen == 0 || out[olen - 1] != '\n') fputc('\n', ms);
        /* one line per distinct fake token, named after its first env var */
        for (const NvAgentEnv *e = agent->envs; e && e->env; e++) {
            int dup = 0;
            for (const NvAgentEnv *o = agent->envs; o && o->env; o++)
                if (o != e && !strcmp(o->fake, e->fake) && o < e) dup = 1;
            if (dup) continue;
            if (!file_has_fake(sec, e->fake)) {
                fprintf(ms, "sub=%s=>PUT_REAL_%s_HERE\n", e->fake, e->env);
                added_secrets++;
            }
        }
        fclose(ms);
        rc = nv_write_file(secpath, out);
        chmod(secpath, 0600);
        free(out);
        free(sec);
        if (rc != 0) {
            fprintf(stderr, "nanovm: cannot write %s\n", secpath);
            return 1;
        }
    }

    {
        int changed = added_domains + added_secrets + added_mitm;
        if (changed_out) *changed_out = changed;
        if (verbose) {
            printf("Applied proxy preset '%s': %d allow rule(s) added to %s\n",
                   agent ? agent->name : pp->name, added_domains, confpath);
            if (agent) {
                printf("Added %d secret placeholder(s) to %s (chmod 600).\n"
                       "NEXT: edit that file and replace PUT_REAL_*_HERE with your real\n"
                       "API keys, then `nanovm proxy restart` and restart your VMs.\n"
                       "Guest side: create VMs with --agent %s so they receive the\n"
                       "fake-token env vars (and the MITM CA when mitm=on).\n",
                       added_secrets, secpath, agent->name);
            }
        } else if (changed > 0) {
            printf("nanovm: host proxy preset '%s' applied (+%d allow rule(s), +%d secret placeholder(s)%s)%s\n",
                   agent ? agent->name : pp->name, added_domains, added_secrets,
                   added_mitm ? ", mitm=on" : "",
                   added_secrets > 0 ? " — fill real keys in secrets.conf" : "");
        }
    }
    return 0;
}

int nv_proxy_preset_apply(const char *name) {
    return apply_preset_internal(name, 1, NULL);
}

int nv_proxy_restart_if_running(void) {
    if (!proxy_running_pid()) return 0;
    printf("nanovm: restarting standalone proxy daemon to load new rules...\n");
    return nv_proxy_restart();
}

/* Auto-apply host proxy presets for a comma-separated agent list (used
 * by create/run --agent, agent set, start of an agent VM, snapshot
 * fork). Quiet when everything is already applied. Returns 1 if any
 * config actually changed (so callers can note that a *running* VM's
 * per-VM proxy needs a restart to pick the change up). */
int nv_proxy_setup_for_agents(const char *agent_list) {
    if (!agent_list || !*agent_list) return 0;
    char *copy = nv_xstrdup(agent_list);
    char *save = NULL;
    int changed = 0;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        tok = nv_trim(tok);
        if (!*tok || !nv_agent_lookup(tok)) continue;
        int ch = 0;
        int rc = apply_preset_internal(tok, 0, &ch);
        if (ch) changed = 1;
        if (rc != 0)
            fprintf(stderr, "nanovm: warning: host proxy setup for agent '%s' incomplete (see above); continuing\n", tok);
    }
    free(copy);
    if (changed) (void)nv_proxy_restart_if_running();
    return changed;
}

int nv_proxy_restart(void) {
    nv_proxy_stop();
    return nv_proxy_start();
}
