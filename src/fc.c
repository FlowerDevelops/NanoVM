#define _GNU_SOURCE 1
#include "fc.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

char *fc_json_escape(const char *s) {
    size_t cap = strlen(s) * 2 + 16;
    char *out = nv_xmalloc(cap);
    size_t o = 0;
    for (const char *p = s; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (ch == '"' || ch == '\\') { out[o++] = '\\'; out[o++] = (char)ch; }
        else if (ch == '\n') { out[o++] = '\\'; out[o++] = 'n'; }
        else if (ch == '\r') { out[o++] = '\\'; out[o++] = 'r'; }
        else if (ch == '\t') { out[o++] = '\\'; out[o++] = 't'; }
        else if (ch >= 0x20) out[o++] = (char)ch;
    }
    out[o] = '\0';
    return out;
}

int fc_api(const char *sockpath, const char *method, const char *path,
           const char *json_body, char **resp_out, int *status_out) {
    if (resp_out) *resp_out = NULL;
    if (status_out) *status_out = 0;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv;
    tv.tv_sec = 10; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(sockpath) >= sizeof(addr.sun_path)) { close(fd); return -1; }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sockpath);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { close(fd); return -1; }

    size_t bodylen = json_body ? strlen(json_body) : 0;
    char hdr[1024];
    int hn = snprintf(hdr, sizeof(hdr),
                      "%s %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"
                      "Content-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
                      method, path, bodylen);
    if (write(fd, hdr, (size_t)hn) != hn) { close(fd); return -1; }
    if (bodylen && write(fd, json_body, bodylen) != (ssize_t)bodylen) { close(fd); return -1; }

    size_t cap = 16384, len = 0;
    char *buf = nv_xmalloc(cap + 1);
    /* Firecracker keeps the HTTP connection alive, so reading till EOF
     * would stall for the full recv timeout on every request. Parse
     * Content-Length and stop as soon as the body is complete. */
    long want_body = -1; /* -1 unknown, >=0 expected body bytes */
    for (;;) {
        if (len == cap) { cap *= 2; buf = nv_xrealloc(buf, cap + 1); }
        ssize_t n = read(fd, buf + len, cap - len);
        if (n < 0) { if (errno == EINTR) continue; break; }
        if (n == 0) break;
        len += (size_t)n;
        buf[len] = '\0';
        if (want_body < 0) {
            char *sep = strstr(buf, "\r\n\r\n");
            if (sep) {
                size_t hoff = (size_t)(sep - buf);
                char *hdr = nv_xstrndup(buf, hoff);
                /* case-insensitive Content-Length search */
                want_body = 0;
                for (char *p = hdr; *p; p++) {
                    if (strncasecmp(p, "Content-Length:", 15) == 0) {
                        want_body = atol(p + 15);
                        break;
                    }
                }
                size_t have_body = len - (hoff + 4);
                free(hdr);
                if ((long)have_body >= want_body) break;
                continue;
            }
        } else {
            char *sep = strstr(buf, "\r\n\r\n");
            if (sep && (long)(len - ((size_t)(sep - buf) + 4)) >= want_body) break;
        }
    }
    close(fd);
    buf[len] = '\0';
    int status = 0;
    if (len > 12 && strncmp(buf, "HTTP/", 5) == 0) status = atoi(buf + 9);
    if (status_out) *status_out = status;
    if (resp_out) {
        /* Return body only (after header terminator). */
        char *sep = strstr(buf, "\r\n\r\n");
        if (sep) *resp_out = nv_xstrdup(sep + 4);
        else *resp_out = nv_xstrdup(buf);
    }
    free(buf);
    return status ? 0 : -1;
}

char *fc_boot_source_json(const NvConfig *c, const char *bundle_dir) {
    char kpath[1024], ipath[1024];
    nv_config_resolve(bundle_dir, c->kernel, kpath, sizeof(kpath));
    char *ek = fc_json_escape(kpath);
    char *ec = fc_json_escape(c->cmdline);
    char *out = nv_xmalloc(strlen(ek) + strlen(ec) + 4096);
    if (*c->initrd) {
        nv_config_resolve(bundle_dir, c->initrd, ipath, sizeof(ipath));
        char *ei = fc_json_escape(ipath);
        snprintf(out, strlen(ek) + strlen(ec) + strlen(ei) + 4096,
                 "{\"kernel_image_path\":\"%s\",\"boot_args\":\"%s\",\"initrd_path\":\"%s\"}",
                 ek, ec, ei);
        free(ei);
    } else {
        snprintf(out, strlen(ek) + strlen(ec) + 4096,
                 "{\"kernel_image_path\":\"%s\",\"boot_args\":\"%s\"}", ek, ec);
    }
    free(ek); free(ec);
    return out;
}

char *fc_machine_config_json(const NvConfig *c) {
    char *out = nv_xmalloc(256);
    snprintf(out, 256, "{\"vcpu_count\":%d,\"mem_size_mib\":%d}", c->vcpu, c->memory_mb);
    return out;
}

char *fc_drive_json(const char *rootfs_abspath) {
    char *e = fc_json_escape(rootfs_abspath);
    char *out = nv_xmalloc(strlen(e) + 256);
    snprintf(out, strlen(e) + 256,
             "{\"drive_id\":\"rootfs\",\"path_on_host\":\"%s\",\"is_root_device\":true,\"is_read_only\":false}",
             e);
    free(e);
    return out;
}

char *fc_network_json(const char *tap) {
    char *e = fc_json_escape(tap);
    char *out = nv_xmalloc(strlen(e) + 256);
    snprintf(out, strlen(e) + 256, "{\"iface_id\":\"eth0\",\"host_dev_name\":\"%s\"}", e);
    free(e);
    return out;
}

char *fc_vsock_json(const char *vmdir) {
    char udspath[1200];
    snprintf(udspath, sizeof(udspath), "%s/vsock.sock", vmdir);
    char *e = fc_json_escape(udspath);
    char *out = nv_xmalloc(strlen(e) + 256);
    snprintf(out, strlen(e) + 256,
             "{\"guest_cid\":3,\"uds_path\":\"%s\"}", e);
    free(e);
    return out;
}

static int fc_put(const char *sock, const char *path, const char *json) {
    char *resp = NULL;
    int status = 0;
    if (fc_api(sock, "PUT", path, json, &resp, &status) != 0) {
        fprintf(stderr, "nanovm: firecracker API %s %s failed (no/timed-out response)\n", "PUT", path);
        free(resp);
        return -1;
    }
    if (status < 200 || status >= 300) {
        fprintf(stderr, "nanovm: firecracker API PUT %s -> HTTP %d: %s\n", path, status,
                resp ? resp : "");
        free(resp);
        return -1;
    }
    free(resp);
    return 0;
}

int fc_configure_and_start(const char *sockpath, const NvConfig *c,
                           const char *bundle_dir, const char *rootfs_abspath) {
    int rc = -1;
    char *boot = fc_boot_source_json(c, bundle_dir);
    char *mach = fc_machine_config_json(c);
    char *drive = fc_drive_json(rootfs_abspath);
    char *net = NULL;

    if (fc_put(sockpath, "/boot-source", boot) != 0) goto out;
    if (fc_put(sockpath, "/machine-config", mach) != 0) goto out;
    if (fc_put(sockpath, "/drives/rootfs", drive) != 0) goto out;
    if (strcmp(c->net, "vsock") == 0) {
        char *vs = fc_vsock_json(bundle_dir);
        int vrc = fc_put(sockpath, "/vsock", vs);
        free(vs);
        if (vrc != 0) goto out;
    }
    if (strcmp(c->net, "proxy") == 0 || strcmp(c->net, "tap") == 0) {
        if (!*c->tap) {
            fprintf(stderr, "nanovm: net=%s but no tap= configured\n", c->net);
            goto out;
        }
        char tapdev[128];
        snprintf(tapdev, sizeof(tapdev), "/sys/class/net/%s", c->tap);
        if (!nv_exists(tapdev)) {
            fprintf(stderr,
                    "nanovm: tap device '%s' does not exist.\n"
                    "Create it (needs sudo) with:  nanovm net up %s\n", c->tap, c->name);
            goto out;
        }
        net = fc_network_json(c->tap);
        if (fc_put(sockpath, "/network-interfaces/eth0", net) != 0) goto out;
    }
    if (fc_put(sockpath, "/actions", "{\"action_type\":\"InstanceStart\"}") != 0) goto out;
    rc = 0;
out:
    free(boot); free(mach); free(drive); free(net);
    return rc;
}

int fc_wait_socket(const char *sockpath, pid_t pid, int timeout_sec) {
    for (int i = 0; i < timeout_sec * 10; i++) {
        if (nv_exists(sockpath)) return 0;
        int st;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return -1; /* child exited early */
        if (r < 0 && errno == ECHILD) {
            /* Not our child anymore (detached): fall back to liveness. */
            if (!nv_pid_alive(pid)) return -1;
        }
        usleep(100000);
    }
    return nv_exists(sockpath) ? 0 : -1;
}

/* Open a pty pair via POSIX APIs (no libutil). Returns master fd or -1. */
static int open_pty(int *slave_out) {
#ifdef __linux__
    int master = posix_openpt(O_RDWR);
    if (master < 0) return -1;
    if (grantpt(master) != 0 || unlockpt(master) != 0) { close(master); return -1; }
    const char *name = ptsname(master);
    if (!name) { close(master); return -1; }
    int slave = open(name, O_RDWR);
    if (slave < 0) { close(master); return -1; }
    *slave_out = slave;
    return master;
#else
    (void)slave_out;
    return -1;
#endif
}

int fc_launch(const char *vmname, const char *vmdir, const char *sockpath,
              int interactive, pid_t *pid_out, int *pty_master_out) {
    char *fcbin = nv_firecracker_path();
    unlink(sockpath);
    /* A previous session killed/crashed can leave the vsock UDS behind;
     * Firecracker then fails PUT /vsock with EADDRINUSE. The old owner
     * is gone by the time we launch (callers check running-state and
     * reap stale proxies), so clear the stale socket path up front. */
    {
        char vsockpath[1024];
        snprintf(vsockpath, sizeof(vsockpath), "%s/vsock.sock", vmdir);
        unlink(vsockpath);
    }

    int pty_master = -1, pty_slave = -1;
    if (interactive) {
        pty_master = open_pty(&pty_slave);
        if (pty_master < 0) {
            fprintf(stderr, "nanovm: cannot allocate a pty for interactive console\n");
            free(fcbin);
            return -1;
        }
    }

    pid_t pid = fork();
    if (pid < 0) {
        if (pty_master >= 0) close(pty_master);
        if (pty_slave >= 0) close(pty_slave);
        free(fcbin);
        return -1;
    }
    if (pid == 0) {
        /* Child: become the Firecracker process, detached from our session
         * so the VM survives this nanovm invocation exiting (docker -d). */
        setsid();
        umask(0077); /* fc.sock and serial.log are owner-only */
        if (interactive) {
            dup2(pty_slave, STDIN_FILENO);
            dup2(pty_slave, STDOUT_FILENO);
            dup2(pty_slave, STDERR_FILENO);
            close(pty_master);
            if (pty_slave > STDERR_FILENO) close(pty_slave);
        } else {
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) dup2(devnull, STDIN_FILENO);
            char logpath[1024];
            snprintf(logpath, sizeof(logpath), "%s/serial.log", vmdir);
            int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (logfd >= 0) {
                dup2(logfd, STDOUT_FILENO);
                dup2(logfd, STDERR_FILENO);
            }
        }
        execl(fcbin, "firecracker", "--api-sock", sockpath,
              "--id", vmname, (char *)NULL);
        fprintf(stderr, "nanovm: cannot exec firecracker (%s): %s\n", fcbin, strerror(errno));
        _exit(127);
    }
    free(fcbin);
    if (interactive) {
        close(pty_slave);
        if (pty_master_out) *pty_master_out = pty_master;
        else close(pty_master);
    }
    if (pid_out) *pid_out = pid;
    return 0;
}
