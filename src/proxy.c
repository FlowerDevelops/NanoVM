#define _GNU_SOURCE 1
#include "proxy.h"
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
