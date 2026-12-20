#define _GNU_SOURCE 1
#include "vm.h"
#include "agents.h"
#include "fc.h"
#include "proxy.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* ---- folder sharing (on-demand, vsock) — forward decls used by the
 * agent-wait path in nv_vm_start, defined with the share code below --- */
typedef struct { char type; long long size; char name[512]; } ShareEntry;
static int share_list_remote(const char *vmdir, const char *guestpath,
                             ShareEntry **out, int *count_out, int quiet);
static int share_connect_fd(const char *vmdir, int quiet);

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int nv_vm_list_names(char ***names_out) {
    *names_out = NULL;
    char *dir = nv_vms_dir();
    nv_mkdir_p(dir);
    DIR *d = opendir(dir);
    if (!d) { free(dir); return 0; }
    char **names = NULL;
    size_t n = 0, cap = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char *full = nv_path_join(dir, e->d_name);
        if (nv_is_dir(full)) {
            if (n == cap) { cap = cap ? cap * 2 : 16; names = nv_xrealloc(names, cap * sizeof(*names)); }
            names[n++] = nv_xstrdup(e->d_name);
        }
        free(full);
    }
    closedir(d);
    free(dir);
    if (n > 1) qsort(names, n, sizeof(*names), cmp_str);
    *names_out = names;
    return (int)n;
}

int nv_vm_load(const char *name, NvConfig *cfg_out, char *vmdir_out, size_t vmdirsz) {
    if (!nv_valid_name(name)) return -1;
    char *dir = nv_vm_dir(name);
    if (vmdir_out) snprintf(vmdir_out, vmdirsz, "%s", dir);
    char *conf = nv_path_join(dir, "vm.conf");
    int rc = nv_config_parse_file(conf, cfg_out);
    free(conf); free(dir);
    return rc;
}

static void pid_sock_paths(const char *vmdir, char *pidpath, size_t ppsz,
                           char *sockpath, size_t spsz) {
    snprintf(pidpath, ppsz, "%s/fc.pid", vmdir);
    snprintf(sockpath, spsz, "%s/fc.sock", vmdir);
}

int nv_vm_running_pid(const char *name) {
    NvConfig c;
    char vmdir[1024], pidpath[1024], sockpath[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) return 0;
    pid_sock_paths(vmdir, pidpath, sizeof(pidpath), sockpath, sizeof(sockpath));
    char *data = NULL;
    if (nv_read_file(pidpath, &data, NULL) != 0) return 0;
    pid_t pid = (pid_t)atoi(data);
    free(data);
    if (pid <= 0 || !nv_pid_alive(pid)) return 0;
    if (!nv_exists(sockpath)) return 0;
    /* Stale-pid guard: after a host reboot/crash the pidfile and socket
     * file survive, and the pid may have been recycled by an unrelated
     * process. Such a VM is stopped (permanent on disk, just not
     * running) — never trust the pid alone, and never signal it. */
    if (!nv_pid_cmdline_has(pid, "firecracker", sockpath)) return 0;
    return (int)pid;
}

int nv_vm_state(const char *name) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) return -1;
    return nv_vm_running_pid(name) ? 1 : 0;
}

static int write_pidfile(const char *vmdir, pid_t pid) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/fc.pid", vmdir);
    char buf[64];
    snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    return nv_write_file(path, buf);
}
static void clear_pidfile(const char *vmdir) {
    char path[1024], sock[1024];
    pid_sock_paths(vmdir, path, sizeof(path), sock, sizeof(sock));
    unlink(path);
    unlink(sock);
    /* Also clear the vsock UDS: a stale one makes the next
     * PUT /vsock fail with EADDRINUSE ("Address in use"). */
    char vsockpath[1024];
    snprintf(vsockpath, sizeof(vsockpath), "%s/vsock.sock", vmdir);
    unlink(vsockpath);
}

/* Wait (briefly) for a just-signalled Firecracker child to actually
 * exit, escalating to SIGKILL. Without this, rollback paths could
 * clear the pidfile while the child still held the disk/vsock socket,
 * orphaning it invisibly. */
static void reap_or_kill(pid_t pid) {
    if (pid <= 0) return;
    for (int i = 0; i < 20; i++) {
        int st = 0;
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return;
        if (r < 0 && errno == ECHILD) {
            if (!nv_pid_alive(pid)) return;
            break; /* not our child anymore but alive: fall through to kill */
        }
        usleep(100000);
    }
    kill(pid, SIGKILL);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
}

static const char *file_base(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

/* Is `resolved` already inside `dir`? */
static int path_inside_dir(const char *resolved, const char *dir) {
    size_t dl = strlen(dir);
    return strncmp(resolved, dir, dl) == 0 && resolved[dl] == '/';
}

/* Copy `src` (already resolved) into vmdir under its basename and write
 * that basename to field_out. No-op copy if src is already that file. */
static int copy_to_vm_file(const char *src, const char *vmdir,
                           char *field_out, size_t fieldsz) {
    const char *base = file_base(src);
    if (!*base || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) return -1;
    char dst[1024];
    snprintf(dst, sizeof(dst), "%s/%s", vmdir, base);
    if (strcmp(src, dst) != 0 && nv_copy_file(src, dst) != 0) return -1;
    snprintf(field_out, fieldsz, "%s", base);
    return 0;
}

int nv_vm_detach_from_image(const char *name) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) return -1;
    int changed = 0;
    char *fields[2] = { c.kernel, c.initrd };
    size_t fieldsz[2] = { sizeof(c.kernel), sizeof(c.initrd) };
    for (int i = 0; i < 2; i++) {
        if (!*fields[i]) continue;
        char resolved[1024];
        nv_config_resolve(vmdir, fields[i], resolved, sizeof(resolved));
        /* Already a plain local basename inside the VM dir? Nothing to do. */
        if (path_inside_dir(resolved, vmdir) &&
            strcmp(file_base(resolved), fields[i]) == 0)
            continue;
        if (!nv_exists(resolved)) return -1; /* kernel/initrd gone: leave conf untouched */
        char localname[1024];
        if (copy_to_vm_file(resolved, vmdir, localname, sizeof(localname)) != 0)
            return -1;
        snprintf(fields[i], fieldsz[i], "%s", localname);
        changed = 1;
    }
    if (changed) {
        char *conf = nv_path_join(vmdir, "vm.conf");
        int rc = nv_config_write_file(conf, &c);
        free(conf);
        (void)nv_fsync_dir(vmdir);
        if (rc != 0) return -1;
    }
    (void)nv_fsync_dir(vmdir);
    return 0;
}

/* ---- vsock proxy: host UDS listener + guest bridge injection ---------- */

static void vsock_uds_path(const char *vmdir, int proxy_port, char *out, size_t outsz) {
    snprintf(out, outsz, "%s/vsock.sock_%d", vmdir, proxy_port);
}

/* Run argv, capture stdout+stderr merged. Returns exit status or -1. */
static int run_capture(char *const argv[], char **out) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        dup2(pipefd[1], STDERR_FILENO);
        close(pipefd[0]); close(pipefd[1]);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t cap = 8192, len = 0;
    char *buf = nv_xmalloc(cap + 1);
    char tmp[4096];
    ssize_t n;
    while ((n = read(pipefd[0], tmp, sizeof(tmp))) > 0) {
        if (len + (size_t)n > cap) { cap = (len + (size_t)n) * 2; buf = nv_xrealloc(buf, cap + 1); }
        memcpy(buf + len, tmp, (size_t)n);
        len += (size_t)n;
    }
    close(pipefd[0]);
    buf[len] = '\0';
    if (out) *out = buf; else free(buf);
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int debugfs_exists(const char *rootfs, const char *path) {
    char cmd[1200];
    snprintf(cmd, sizeof(cmd), "stat %s", path);
    char *out = NULL;
    char *argv[] = { "debugfs", "-R", cmd, (char *)rootfs, NULL };
    int rc = run_capture(argv, &out);
    int found = rc == 0 && out && strstr(out, "Inode:") != NULL;
    free(out);
    return found;
}

static char *find_guest_binary(const char *fname, const char *envname) {
    const char *env = getenv(envname);
    if (env && *env && access(env, X_OK) == 0) return nv_xstrdup(env);
    char exepath[1024];
    ssize_t n = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
    if (n > 0) {
        exepath[n] = '\0';
        char *slash = strrchr(exepath, '/');
        if (slash) {
            *slash = '\0';
            char *cand = nv_path_join(exepath, fname);
            if (access(cand, X_OK) == 0) return cand;
            free(cand);
            /* Repo layout: <root>/nanovm + <root>/guest/<agent>, so
             * running the repo binary from another cwd still finds
             * the agents (the installed layout co-locates them above). */
            char *sub = nv_path_join(exepath, "guest");
            cand = nv_path_join(sub, fname);
            free(sub);
            if (access(cand, X_OK) == 0) return cand;
            free(cand);
        }
    }
    if (access(fname, X_OK) == 0) {
        char buf[1200];
        snprintf(buf, sizeof(buf), "./%s", fname);
        return nv_xstrdup(buf);
    }
    {
        char buf[1200];
        snprintf(buf, sizeof(buf), "guest/%s", fname);
        if (access(buf, X_OK) == 0) return nv_xstrdup(buf);
    }
    return NULL;
}

/* Inject bridge agent + systemd unit + apt/proxy env into a VM rootfs
 * copy (via debugfs, no mounting/root needed). Best-effort: warns only. */
static void guest_prep_vsock(const char *vmdir, const char *rootfs_path, int proxy_port) {
    char *bridge = find_guest_binary("nanovm-bridge", "NANOVM_BRIDGE");
    char *sharebin = find_guest_binary("nanovm-share", "NANOVM_SHARE");
    if (!bridge) {
        fprintf(stderr,
                "nanovm: warning: net=vsock but nanovm-bridge binary not found.\n"
                "Build it with `make` (guest/nanovm-bridge) or `make install` copies it\n"
                "next to nanovm. The VM will boot, but guest internet via proxy won't work.\n");
        free(sharebin);
        return;
    }
    int need_status = !debugfs_exists(rootfs_path, "/var/lib/dpkg/status");
    char svcpath[1024], svc2path[1024], aptpath[1024], profpath[1024], emptypath[1024], cmdpath[1024];
    snprintf(svcpath, sizeof(svcpath), "%s/.bridge.service", vmdir);
    snprintf(svc2path, sizeof(svc2path), "%s/.share.service", vmdir);
    snprintf(aptpath, sizeof(aptpath), "%s/.aptproxy", vmdir);
    snprintf(profpath, sizeof(profpath), "%s/.profileproxy", vmdir);
    snprintf(emptypath, sizeof(emptypath), "%s/.empty", vmdir);
    snprintf(cmdpath, sizeof(cmdpath), "%s/.debugfs-cmds", vmdir);

    char svc[1024];
    snprintf(svc, sizeof(svc),
             "[Unit]\n"
             "Description=NanoVM guest proxy bridge (guest TCP loopback to host vsock proxy)\n"
             "After=network.target\n"
             "\n"
             "[Service]\n"
             "ExecStart=/usr/local/bin/nanovm-bridge %d %d\n"
             "Restart=always\n"
             "\n"
             "[Install]\n"
             "WantedBy=multi-user.target\n", proxy_port, proxy_port);
    char aptc[512];
    snprintf(aptc, sizeof(aptc),
             "Acquire::http::Proxy \"http://127.0.0.1:%d\";\n"
             "Acquire::https::Proxy \"http://127.0.0.1:%d\";\n", proxy_port, proxy_port);
    char prof[1024];
    snprintf(prof, sizeof(prof),
             "# NanoVM proxy (guest loopback -> vsock -> host MicroVM Proxy)\n"
             "export http_proxy=http://127.0.0.1:%d\n"
             "export https_proxy=http://127.0.0.1:%d\n"
             "export HTTP_PROXY=http://127.0.0.1:%d\n"
             "export HTTPS_PROXY=http://127.0.0.1:%d\n"
             "export no_proxy=127.0.0.1,localhost,::1\n"
             "export NO_PROXY=127.0.0.1,localhost,::1\n",
             proxy_port, proxy_port, proxy_port, proxy_port);
    nv_write_file(svcpath, svc);
    nv_write_file(svc2path,
                  "[Unit]\n"
                  "Description=NanoVM guest folder-share agent (on-demand vsock file transfer)\n"
                  "After=network.target\n"
                  "\n"
                  "[Service]\n"
                  "ExecStart=/usr/local/bin/nanovm-share\n"
                  "Restart=always\n"
                  "\n"
                  "[Install]\n"
                  "WantedBy=multi-user.target\n");
    nv_write_file(aptpath, aptc);
    nv_write_file(profpath, prof);
    nv_write_file(emptypath, "");

    char cmds[8192];
    snprintf(cmds, sizeof(cmds),
             "write %s /usr/local/bin/nanovm-bridge\n"
             "sif /usr/local/bin/nanovm-bridge mode 0100755\n"
             "write %s /etc/systemd/system/nanovm-bridge.service\n"
             "symlink /etc/systemd/system/multi-user.target.wants/nanovm-bridge.service /etc/systemd/system/nanovm-bridge.service\n"
             "mkdir /etc/profile.d\n"
             "write %s /etc/profile.d/nanovm-proxy.sh\n"
             "write %s /etc/apt/apt.conf.d/95-nanovm-proxy\n"
             "%s"
             "write %s /var/lib/dpkg/status\n",
             bridge, svcpath, profpath, aptpath,
             need_status ? "" : "# dpkg status already present, left alone\n"
                             "# (the following write is skipped by a flag file check below)\n",
             emptypath);
    /* Simpler and safe: only include the status write when it is missing. */
    if (!need_status) {
        /* Strip the trailing status write line we just appended. */
        char *cut = strstr(cmds, emptypath);
        if (cut) {
            /* Find start of that line. */
            char *line = cut;
            while (line > cmds && line[-1] != '\n') line--;
            *line = '\0';
        }
    }
    if (sharebin) {
        char extra[2048];
        snprintf(extra, sizeof(extra),
                 "write %s /usr/local/bin/nanovm-share\n"
                 "sif /usr/local/bin/nanovm-share mode 0100755\n"
                 "write %s /etc/systemd/system/nanovm-share.service\n"
                 "symlink /etc/systemd/system/multi-user.target.wants/nanovm-share.service /etc/systemd/system/nanovm-share.service\n",
                 sharebin, svc2path);
        strncat(cmds, extra, sizeof(cmds) - strlen(cmds) - 1);
    }
    nv_write_file(cmdpath, cmds);

    char *out = NULL;
    char *argv[] = { "debugfs", "-w", "-f", cmdpath, (char *)rootfs_path, NULL };
    int rc = run_capture(argv, &out);
    unlink(svcpath); unlink(svc2path); unlink(aptpath); unlink(profpath); unlink(emptypath); unlink(cmdpath);
    int ok = rc == 0 && debugfs_exists(rootfs_path, "/usr/local/bin/nanovm-bridge") &&
             debugfs_exists(rootfs_path, "/etc/systemd/system/multi-user.target.wants/nanovm-bridge.service");
    if (sharebin && ok)
        ok = debugfs_exists(rootfs_path, "/etc/systemd/system/multi-user.target.wants/nanovm-share.service");
    int had_share = sharebin != NULL;
    free(bridge);
    free(sharebin);
    if (ok) {
        printf("nanovm: guest vsock proxy bridge injected (guest 127.0.0.1:%d -> host proxy)\n",
               proxy_port);
        if (had_share) printf("nanovm: guest share agent injected (use `nanovm share push|pull|ls <vm> ...` on demand)\n");
        if (need_status)
            printf("nanovm: created missing /var/lib/dpkg/status (minimized image fix for apt)\n");
    } else {
        fprintf(stderr, "nanovm: warning: guest bridge injection failed:\n%s\n", out ? out : "(no output)");
    }
    free(out);
}

/* Grow a VM rootfs (sparse truncate + offline resize2fs) so agent CLI
 * binaries actually fit: the stock ubuntu-fc image is 300MB total and
 * Claude Code alone is a ~310MB binary — injecting/installing it there
 * truncates the binary and it segfaults on launch. */
static void grow_rootfs_for_agents(const char *rootfs_path, long long fetched_bytes) {
    struct stat st;
    if (stat(rootfs_path, &st) != 0) return;
    long long want = (long long)st.st_size + fetched_bytes + (512LL * 1024 * 1024);
    want = (want + 1048575) & ~1048575LL; /* round up to 1MiB */
    if (want <= (long long)st.st_size) return;
    printf("nanovm: growing guest rootfs %lld -> %lld bytes for agent CLIs...\n",
           (long long)st.st_size, want);
    if (truncate(rootfs_path, (off_t)want) != 0) {
        fprintf(stderr, "nanovm: warning: could not extend %s (%s); agent binaries may not fit\n",
                rootfs_path, strerror(errno));
        return;
    }
    char *argv[] = { "resize2fs", (char *)rootfs_path, NULL };
    char *out = NULL;
    int rc = run_capture(argv, &out);
    if (rc != 0)
        fprintf(stderr,
                "nanovm: warning: resize2fs failed (install e2fsprogs):\n%s\n",
                out ? out : "(no output)");
    free(out);
}

/* Locate scripts/fetch-agent-cli.sh (host-side binary fetcher):
 * $NANOVM_FETCH_AGENT_SCRIPT, then next to the executable in repo
 * layout (<root>/scripts/...) and installed layout
 * (<prefix>/share/nanovm/scripts/...), then ./scripts from cwd. */
static char *find_fetch_script(void) {
    const char *env = getenv("NANOVM_FETCH_AGENT_SCRIPT");
    if (env && *env && access(env, X_OK) == 0) return nv_xstrdup(env);
    char exepath[1024];
    ssize_t n = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
    if (n > 0) {
        exepath[n] = '\0';
        char *slash = strrchr(exepath, '/');
        if (slash) {
            *slash = '\0';
            const char *rel[] = { "scripts/fetch-agent-cli.sh",
                                   "../share/nanovm/scripts/fetch-agent-cli.sh", NULL };
            for (int i = 0; rel[i]; i++) {
                char *cand = nv_path_join(exepath, rel[i]);
                if (access(cand, X_OK) == 0) return cand;
                free(cand);
            }
        }
    }
    if (access("scripts/fetch-agent-cli.sh", X_OK) == 0)
        return nv_xstrdup("./scripts/fetch-agent-cli.sh");
    return NULL;
}

/* Inject agent-preset guest config into a VM rootfs copy (debugfs, no
 * mounting): /etc/profile.d/nanovm-agent.sh with FAKE token env vars
 * (+ MITM CA trust vars when an MITM CA is available), the CA cert
 * itself, and the CA appended to the system bundle when present.
 * Best-effort: warns only, like guest_prep_vsock. */
static void guest_prep_agent(const char *vmdir, const char *rootfs_path, const char *agent_list,
                             const char *net, int proxy_port, const char *host_ip,
                             const char *arch) {
    const char *ca_host = nv_proxy_ensure_ca(); /* NULL without OpenSSL build */
    const char *ca_guest = ca_host ? "/etc/ssl/nanovm-ca.crt" : NULL;
    char *script = nv_agent_profile_script(agent_list, ca_guest);
    char *install_script = nv_agent_install_script(agent_list);
    /* systemd unit that runs the installer at first boot. The guest
     * reaches the proxy via the vsock bridge (loopback) or tap host IP;
     * give the service the same proxy env the profile script exports. */
    char proxy_url[160] = "";
    if (net && strcmp(net, "vsock") == 0) {
        snprintf(proxy_url, sizeof(proxy_url), "http://127.0.0.1:%d", proxy_port);
    } else if (net && (strcmp(net, "tap") == 0 || strcmp(net, "proxy") == 0) &&
               host_ip && *host_ip) {
        char hip[64];
        snprintf(hip, sizeof(hip), "%s", host_ip);
        char *slash = strchr(hip, '/');
        if (slash) *slash = '\0';
        snprintf(proxy_url, sizeof(proxy_url), "http://%s:%d", hip, proxy_port);
    }
    char *unit = NULL;
    size_t ulen = 0;
    FILE *ums = open_memstream(&unit, &ulen);
    if (ums) {
        int is_vsock = net && strcmp(net, "vsock") == 0;
        fprintf(ums,
                "[Unit]\n"
                "Description=NanoVM agent CLI auto-installer (first boot)\n"
                "After=network.target%s\n"
                "Before=getty.target\n"
                "%s"
                "[Service]\n"
                "Type=oneshot\n"
                "RemainAfterExit=yes\n"
                "TimeoutStartSec=900\n",
                is_vsock ? " nanovm-bridge.service" : "",
                is_vsock ? "Wants=nanovm-bridge.service\n" : "");
        if (*proxy_url)
            fprintf(ums,
                    "Environment=http_proxy=%s\n"
                    "Environment=https_proxy=%s\n"
                    "Environment=HTTP_PROXY=%s\n"
                    "Environment=HTTPS_PROXY=%s\n",
                    proxy_url, proxy_url, proxy_url, proxy_url);
        /* Systemd system services get no $HOME by default, and curl/npm
         * need the MITM CA: the minimized image may have no system bundle
         * to append to, so point tools at the injected CA file explicitly. */
        fprintf(ums, "Environment=HOME=/root\n");
        if (ca_host)
            fprintf(ums,
                    "Environment=SSL_CERT_FILE=%s\n"
                    "Environment=NODE_EXTRA_CA_CERTS=%s\n"
                    "Environment=REQUESTS_CA_BUNDLE=%s\n"
                    "Environment=CURL_CA_BUNDLE=%s\n",
                    ca_guest, ca_guest, ca_guest, ca_guest);
        fprintf(ums,
                "ExecStart=/bin/bash /usr/local/lib/nanovm/install-agents.sh\n"
                "[Install]\n"
                "WantedBy=multi-user.target\n");
        fclose(ums);
    }
    char scriptpath[1024], capath_tmp[1024], bundlepath[1024], cmdpath[1024];
    char installpath[1024], unitpath[1024];
    snprintf(scriptpath, sizeof(scriptpath), "%s/.agent-profile", vmdir);
    snprintf(capath_tmp, sizeof(capath_tmp), "%s/.agent-ca", vmdir);
    snprintf(bundlepath, sizeof(bundlepath), "%s/.agent-bundle", vmdir);
    snprintf(cmdpath, sizeof(cmdpath), "%s/.debugfs-agent-cmds", vmdir);
    snprintf(installpath, sizeof(installpath), "%s/.agent-install", vmdir);
    snprintf(unitpath, sizeof(unitpath), "%s/.agent-unit", vmdir);
    nv_write_file(scriptpath, script);
    nv_write_file(installpath, install_script);
    nv_write_file(unitpath, unit ? unit : "");
    /* Append the MITM CA to a copy of the guest system bundle, if the
     * image has one (Go/system-pool tools read it directly). Minimized
     * images may have NO bundle file at all — then create one containing
     * just our CA, or curl/OpenSSL fail with "error setting certificate
     * file: /etc/ssl/certs/ca-certificates.crt" (curl error 77). */
    int have_bundle = 0;
    if (ca_host) {
        int bundle_exists = debugfs_exists(rootfs_path, "/etc/ssl/certs/ca-certificates.crt");
        char cmd[1400];
        snprintf(cmd, sizeof(cmd), "dump /etc/ssl/certs/ca-certificates.crt %s", bundlepath);
        char *argv[] = { "debugfs", "-R", cmd, (char *)rootfs_path, NULL };
        char *out = NULL;
        if (bundle_exists) (void)run_capture(argv, &out);
        free(out);
        if (!bundle_exists) {
            if (nv_copy_file(ca_host, bundlepath) == 0) have_bundle = 1;
        } else if (nv_file_size(bundlepath) > 0) {
            char *cert = NULL;
            char *bundle = NULL;
            if (nv_read_file(ca_host, &cert, NULL) == 0 &&
                nv_read_file(bundlepath, &bundle, NULL) == 0 &&
                strstr(bundle, cert) != NULL) {
                /* CA already in the guest bundle (re-running prep):
                 * don't append a duplicate copy. */
                have_bundle = 0;
            } else if (cert) {
                FILE *bf = fopen(bundlepath, "ab");
                if (bf) {
                    fputc('\n', bf);
                    fputs(cert, bf);
                    fclose(bf);
                    have_bundle = 1;
                }
            }
            free(cert);
            free(bundle);
        }
        if (nv_copy_file(ca_host, capath_tmp) != 0) ca_host = NULL;
    }

    /* Host-side fetch for binary-distributed agents (claude-code, codex,
     * opencode): download ON THE HOST now (cache in
     * ~/.config/nanovm/agent-cache/<agent>/) and inject the binary, so
     * the guest never downloads it through the proxy/CA at boot. The
     * in-guest installer service stays as fallback (it skips CLIs
     * already present). Skipped under NANOVM_SKIP_AGENT_FETCH (tests). */
    char fetched_clis[8][64];
    char fetched_paths[8][1024];
    int nfetched = 0;
    long long fetched_total = 0;
    if (!getenv("NANOVM_SKIP_AGENT_FETCH")) {
        char *acopy = nv_xstrdup(agent_list);
        char *asave = NULL;
        for (char *tok = strtok_r(acopy, ",", &asave); tok && nfetched < 8; tok = strtok_r(NULL, ",", &asave)) {
            tok = nv_trim(tok);
            const NvAgentPreset *a = nv_agent_lookup(tok);
            if (!a || !a->fetch_url) continue;
            char *helper = find_fetch_script();
            if (!helper) {
                fprintf(stderr, "nanovm: warning: fetch-agent-cli.sh not found; %s will install in-guest on first boot\n",
                        a->cli);
                break;
            }
            char cachedir[1024];
            snprintf(cachedir, sizeof(cachedir), "%s/agent-cache/%s", nv_config_dir(), a->name);
            nv_mkdir_p(cachedir);
            char *fargv[6];
            int fai = 0;
            fargv[fai++] = "sh";
            fargv[fai++] = helper;
            fargv[fai++] = (char *)a->name;
            fargv[fai++] = cachedir;
            if (arch && *arch) fargv[fai++] = (char *)arch;
            fargv[fai] = NULL;
            fprintf(stderr, "nanovm: fetching %s on the host (cached in %s)...\n", a->cli, cachedir);
            char *out = NULL;
            int frc = run_capture(fargv, &out);
            char binpath[1200];
            snprintf(binpath, sizeof(binpath), "%s/%s", cachedir, a->cli);
            free(helper);
            if (frc == 0 && access(binpath, X_OK) == 0) {
                struct stat bst;
                if (stat(binpath, &bst) == 0) fetched_total += (long long)bst.st_size;
                snprintf(fetched_clis[nfetched], sizeof(fetched_clis[0]), "%s", a->cli);
                snprintf(fetched_paths[nfetched], sizeof(fetched_paths[0]), "%s", binpath);
                nfetched++;
            } else {
                fprintf(stderr,
                        "nanovm: warning: host fetch of %s failed (falling back to in-guest install on first boot):\n%s\n",
                        a->cli, out ? out : "(no output)");
            }
            free(out);
        }
        free(acopy);
    }

    char cmds[8192];
    cmds[0] = '\0';
    strncat(cmds, "mkdir /etc/profile.d\n", sizeof(cmds) - strlen(cmds) - 1);
    {
        char line[1400];
        /* rm first so re-running prep (agent set) replaces, not fails. */
        strncat(cmds, "rm /etc/profile.d/nanovm-agent.sh\n", sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "write %s /etc/profile.d/nanovm-agent.sh\n", scriptpath);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "sif /etc/profile.d/nanovm-agent.sh mode 0100644\n", sizeof(cmds) - strlen(cmds) - 1);
    }
    {
        char line[1400];
        strncat(cmds, "mkdir /usr/local/lib/nanovm\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "rm /usr/local/lib/nanovm/install-agents.sh\n", sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "write %s /usr/local/lib/nanovm/install-agents.sh\n", installpath);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "sif /usr/local/lib/nanovm/install-agents.sh mode 0100755\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "rm /etc/systemd/system/nanovm-agent-install.service\n", sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "write %s /etc/systemd/system/nanovm-agent-install.service\n", unitpath);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "sif /etc/systemd/system/nanovm-agent-install.service mode 0100644\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "rm /etc/systemd/system/multi-user.target.wants/nanovm-agent-install.service\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "symlink /etc/systemd/system/multi-user.target.wants/nanovm-agent-install.service /etc/systemd/system/nanovm-agent-install.service\n", sizeof(cmds) - strlen(cmds) - 1);
    }
    for (int i = 0; i < nfetched; i++) {
        char line[1400];
        snprintf(line, sizeof(line), "rm /usr/local/bin/%s\n", fetched_clis[i]);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "write %s /usr/local/bin/%s\n", fetched_paths[i], fetched_clis[i]);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "sif /usr/local/bin/%s mode 0100755\n", fetched_clis[i]);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
    }
    if (ca_host) {
        char line[1400];
        /* Minimized images may lack /etc/ssl entirely (debugfs mkdir does
         * not create parents, and write fails without it). */
        strncat(cmds, "mkdir /etc/ssl\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "mkdir /usr/local/share/ca-certificates\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "rm /usr/local/share/ca-certificates/nanovm-ca.crt\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "rm /etc/ssl/nanovm-ca.crt\n", sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "write %s /usr/local/share/ca-certificates/nanovm-ca.crt\n", capath_tmp);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        snprintf(line, sizeof(line), "write %s /etc/ssl/nanovm-ca.crt\n", capath_tmp);
        strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
        /* Public certs: world-readable in the guest (host temp copy is 0600). */
        strncat(cmds, "sif /usr/local/share/ca-certificates/nanovm-ca.crt mode 0100644\n", sizeof(cmds) - strlen(cmds) - 1);
        strncat(cmds, "sif /etc/ssl/nanovm-ca.crt mode 0100644\n", sizeof(cmds) - strlen(cmds) - 1);
        if (have_bundle) {
            strncat(cmds, "mkdir /etc/ssl/certs\n", sizeof(cmds) - strlen(cmds) - 1);
            strncat(cmds, "rm /etc/ssl/certs/ca-certificates.crt\n", sizeof(cmds) - strlen(cmds) - 1);
            snprintf(line, sizeof(line), "write %s /etc/ssl/certs/ca-certificates.crt\n", bundlepath);
            strncat(cmds, line, sizeof(cmds) - strlen(cmds) - 1);
            strncat(cmds, "sif /etc/ssl/certs/ca-certificates.crt mode 0100644\n", sizeof(cmds) - strlen(cmds) - 1);
        }
    }
    grow_rootfs_for_agents(rootfs_path, fetched_total);
    nv_write_file(cmdpath, cmds);
    char *out = NULL;
    char *argv[] = { "debugfs", "-w", "-f", cmdpath, (char *)rootfs_path, NULL };
    int rc = run_capture(argv, &out);
    unlink(scriptpath); unlink(capath_tmp); unlink(bundlepath); unlink(cmdpath);
    unlink(installpath); unlink(unitpath);
    free(script);
    free(install_script);
    free(unit);
    int ok = rc == 0 && debugfs_exists(rootfs_path, "/etc/profile.d/nanovm-agent.sh") &&
             debugfs_exists(rootfs_path, "/usr/local/lib/nanovm/install-agents.sh");
    if (ok && ca_host) {
        /* The unit points curl/npm at this file via CURL_CA_BUNDLE etc.:
         * if the write silently failed, every guest HTTPS fetch dies
         * with curl error 77 — surface that HERE, not at boot. */
        char checkpath[1024], cmd[1400];
        snprintf(checkpath, sizeof(checkpath), "%s/.agent-ca-check", vmdir);
        snprintf(cmd, sizeof(cmd), "dump /etc/ssl/nanovm-ca.crt %s", checkpath);
        char *argv2[] = { "debugfs", "-R", cmd, (char *)rootfs_path, NULL };
        char *out2 = NULL;
        (void)run_capture(argv2, &out2);
        free(out2);
        ok = nv_file_size(checkpath) > 0;
        unlink(checkpath);
        if (!ok)
            fprintf(stderr, "nanovm: warning: MITM CA file did not land in the guest (/etc/ssl/nanovm-ca.crt)\n");
    }
    if (ok) {
        /* Injected binaries must be byte-complete: a truncated write
         * (rootfs full) segfaults on launch instead of failing loudly. */
        for (int i = 0; i < nfetched && ok; i++) {
            struct stat bst;
            if (stat(fetched_paths[i], &bst) != 0) continue;
            char cmd[1400], gpath[1400];
            snprintf(gpath, sizeof(gpath), "/usr/local/bin/%s", fetched_clis[i]);
            snprintf(cmd, sizeof(cmd), "stat %s", gpath);
            char *argv3[] = { "debugfs", "-R", cmd, (char *)rootfs_path, NULL };
            char *out3 = NULL;
            (void)run_capture(argv3, &out3);
            long long gsize = -1;
            if (out3) {
                char *sp = strstr(out3, " Size:");
                if (sp) gsize = strtoll(sp + 6, NULL, 10);
            }
            free(out3);
            if (gsize != (long long)bst.st_size) {
                fprintf(stderr,
                        "nanovm: warning: injected %s is truncated in the guest (%lld of %lld bytes) — rootfs too small?\n",
                        fetched_clis[i], gsize, (long long)bst.st_size);
                ok = 0;
            }
        }
    }
    if (ok) {
        printf("nanovm: agent preset(s) injected (%s): fake-token env in /etc/profile.d/nanovm-agent.sh\n",
               agent_list);
        printf("nanovm: agent CLIs auto-install on first boot (systemd nanovm-agent-install; "
               "logs: journalctl -u nanovm-agent-install) — needs guest network (vsock/tap)\n");
        if (nfetched) {
            printf("nanovm: agent CLI binary(s) fetched on host and injected:");
            for (int i = 0; i < nfetched; i++) printf(" %s", fetched_clis[i]);
            printf(" (cached in ~/.config/nanovm/agent-cache)\n");
        }
        if (ca_host)
            printf("nanovm: MITM CA injected into the guest (host proxy will swap tokens on HTTPS to allowlisted APIs)\n");
        else
            fprintf(stderr,
                    "nanovm: warning: no MITM CA available (build lacks OpenSSL): HTTPS agent APIs\n"
                    "cannot have their tokens swapped inside TLS — allowlist still applies via CONNECT.\n");
    } else {
        fprintf(stderr, "nanovm: warning: agent injection failed:\n%s\n", out ? out : "(no output)");
    }
    free(out);
}

int nv_vm_agent_set(const char *name, const char *agents) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (agents && *agents && !nv_agent_list_valid(agents)) {
        fprintf(stderr, "nanovm: unknown agent preset in '%s' (known: claude-code, codex, opencode, gemini, copilot)\n",
                agents);
        return 1;
    }
    if (nv_vm_running_pid(name)) {
        fprintf(stderr, "nanovm: stop '%s' first — agent injection edits its disk (debugfs), which needs the VM off\n", name);
        return 1;
    }
    char rootfs[1024];
    snprintf(rootfs, sizeof(rootfs), "%s/rootfs.ext4", vmdir);
    if (!nv_exists(rootfs)) {
        fprintf(stderr, "nanovm: VM '%s' has no disk (%s) to inject into\n", name, rootfs);
        return 1;
    }
    if (!agents || !*agents) {
        char cmdpath[1024];
        snprintf(cmdpath, sizeof(cmdpath), "%s/.debugfs-clear-cmds", vmdir);
        nv_write_file(cmdpath,
                      "rm /etc/profile.d/nanovm-agent.sh\n"
                      "rm /usr/local/lib/nanovm/install-agents.sh\n"
                      "rm /etc/systemd/system/nanovm-agent-install.service\n"
                      "rm /etc/systemd/system/multi-user.target.wants/nanovm-agent-install.service\n");
        char *argv[] = { "debugfs", "-w", "-f", cmdpath, rootfs, NULL };
        char *out = NULL;
        (void)run_capture(argv, &out);
        free(out);
        unlink(cmdpath);
        c.agent[0] = '\0';
        printf("Cleared agent presets on '%s' (guest env + auto-installer removed; CA certs left in place, harmless)\n", name);
    } else {
        guest_prep_agent(vmdir, rootfs, agents, c.net, c.proxy_port, c.host_ip, c.arch);
        if (!debugfs_exists(rootfs, "/etc/profile.d/nanovm-agent.sh")) {
            fprintf(stderr, "nanovm: agent injection did not land in '%s' — agent= left unchanged\n", name);
            return 1;
        }
        snprintf(c.agent, sizeof(c.agent), "%s", agents);
        printf("VM '%s' agents := %s\n", name, agents);
        if (c.memory_mb < 4096) {
            c.memory_mb = 4096;
            printf("note: bumped memory_mb to 4096 for agent runtime headroom (Bun/JSC)\n");
        }
    }
    char *conf = nv_path_join(vmdir, "vm.conf");
    int rc = nv_config_write_file(conf, &c);
    free(conf);
    (void)nv_fsync_dir(vmdir);
    if (rc != 0) {
        fprintf(stderr, "nanovm: failed to write vm.conf for '%s'\n", name);
        return 1;
    }
    return 0;
}

static int spawn_vsock_proxy(const char *vmdir, const NvConfig *c) {
    if (strcmp(c->net, "vsock") != 0) return 0;
    char udspath[1024];
    vsock_uds_path(vmdir, c->proxy_port, udspath, sizeof(udspath));
    unlink(udspath);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) dup2(devnull, STDIN_FILENO);
        char logpath[1024];
        snprintf(logpath, sizeof(logpath), "%s/proxy.log", vmdir);
        int logfd = open(logpath, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (logfd >= 0) { dup2(logfd, STDOUT_FILENO); dup2(logfd, STDERR_FILENO); }
        execl("/proc/self/exe", "nanovm", "proxy", "--uds", udspath, (char *)NULL);
        execlp("nanovm", "nanovm", "proxy", "--uds", udspath, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return -1;
    char pidpath[1024];
    snprintf(pidpath, sizeof(pidpath), "%s/proxy.pid", vmdir);
    char buf[64];
    snprintf(buf, sizeof(buf), "%d\n", (int)pid);
    nv_write_file(pidpath, buf);
    for (int i = 0; i < 30; i++) {
        if (nv_exists(udspath)) return 0;
        if (!nv_pid_alive(pid)) return -1;
        usleep(100000);
    }
    return nv_exists(udspath) ? 0 : -1;
}

static void kill_vsock_proxy(const char *vmdir, const NvConfig *c) {
    char pidpath[1024];
    snprintf(pidpath, sizeof(pidpath), "%s/proxy.pid", vmdir);
    char *data = NULL;
    if (nv_read_file(pidpath, &data, NULL) == 0) {
        pid_t pid = (pid_t)atoi(data);
        free(data);
        /* Only signal it if it really is our vsock proxy (stale pidfile
         * + recycled pid after a reboot must never kill a stranger). */
        if (pid > 0 && nv_pid_alive(pid) && nv_pid_cmdline_has(pid, "proxy", "--uds")) {
            kill(pid, SIGTERM);
            for (int i = 0; i < 20 && nv_pid_alive(pid); i++) usleep(100000);
            if (nv_pid_alive(pid)) kill(pid, SIGKILL);
        }
    }
    unlink(pidpath);
    if (c && strcmp(c->net, "vsock") == 0) {
        char udspath[1024];
        vsock_uds_path(vmdir, c->proxy_port, udspath, sizeof(udspath));
        unlink(udspath);
    }
}

int nv_vm_create(const char *name, const char *image, const NvRunOpts *opts) {
    if (!nv_valid_name(name)) {
        fprintf(stderr, "nanovm: invalid VM name '%s'\n", name ? name : "");
        return 1;
    }
    if (!nv_valid_name(image)) {
        fprintf(stderr, "nanovm: invalid image name '%s'\n", image ? image : "");
        return 1;
    }
    char *idir = nv_image_dir(image);
    char *iconf = nv_path_join(idir, "preset.conf");
    NvConfig c;
    if (nv_config_parse_file(iconf, &c) != 0) {
        char **avail = NULL;
        int navail = nv_preset_list_names(&avail);
        char list[512] = "";
        if (navail == 0) {
            snprintf(list, sizeof(list), "%s", "none yet — import one: nanovm import <folder>");
        } else {
            for (int i = 0; i < navail; i++) {
                if (i) strncat(list, ", ", sizeof(list) - strlen(list) - 1);
                strncat(list, avail[i], sizeof(list) - strlen(list) - 1);
                free(avail[i]);
            }
        }
        free(avail);
        fprintf(stderr, "nanovm: no such image '%s' (available: %s)\n", image, list);
        free(iconf); free(idir);
        return 1;
    }
    char err[512];
    if (nv_config_validate(&c, idir, 1, err, sizeof(err), NULL) != 0) {
        fprintf(stderr, "nanovm: image '%s': %s\n", image, err);
        free(iconf); free(idir);
        return 1;
    }
    if (opts) {
        if (opts->vcpu > 0) c.vcpu = opts->vcpu;
        if (opts->memory_mb > 0) c.memory_mb = opts->memory_mb;
        if (*opts->net) snprintf(c.net, sizeof(c.net), "%s", opts->net);
        if (*opts->tap) snprintf(c.tap, sizeof(c.tap), "%s", opts->tap);
        if (*opts->agent) snprintf(c.agent, sizeof(c.agent), "%s", opts->agent);
    }
    /* Re-validate AFTER CLI overrides: --cpus 9999 / --net bogus must
     * fail here, at create time, not silently boot wrong. */
    if (nv_config_validate(&c, idir, 1, err, sizeof(err), NULL) != 0) {
        fprintf(stderr, "nanovm: image '%s': %s\n", image, err);
        free(iconf); free(idir);
        return 1;
    }
    /* Per-VM copies of EVERYTHING (rootfs below, kernel/initrd below):
     * a VM is permanent and independent — deleting or updating its
     * source image afterwards can never break or change it. Copies
     * reflink when the filesystem supports it, so this is cheap. */
    char srcroot[1024], dstroot[1024];
    nv_config_resolve(idir, c.rootfs, srcroot, sizeof(srcroot));

    char *vmdir = nv_vm_dir(name);
    if (nv_exists(vmdir)) {
        fprintf(stderr, "nanovm: VM '%s' already exists (%s)\n", name, vmdir);
        free(iconf); free(idir); free(vmdir);
        return 1;
    }
    if (nv_mkdir_p(vmdir) != 0) { free(iconf); free(idir); free(vmdir); return 1; }
    snprintf(dstroot, sizeof(dstroot), "%s/rootfs.ext4", vmdir);
    if (nv_copy_file(srcroot, dstroot) != 0) {
        fprintf(stderr, "nanovm: failed to copy rootfs %s -> %s\n", srcroot, dstroot);
        nv_remove_tree(vmdir);
        free(iconf); free(idir); free(vmdir);
        return 1;
    }
    if (strcmp(c.net, "vsock") == 0)
        guest_prep_vsock(vmdir, dstroot, c.proxy_port);
    if (*c.agent)
        guest_prep_agent(vmdir, dstroot, c.agent, c.net, c.proxy_port, c.host_ip, c.arch);
    /* Rewrite paths to this VM's own copies where applicable. */
    snprintf(c.name, sizeof(c.name), "%s", name);
    snprintf(c.image, sizeof(c.image), "%s", image);
    { char now[40]; nv_now_iso(now, sizeof(now)); snprintf(c.created, sizeof(c.created), "%s", now); }
    snprintf(c.rootfs, sizeof(c.rootfs), "%s", dstroot);
    /* Kernel/initrd: copy into the VM dir and store the local basename.
     * vm.conf paths are then resolved against the VM dir at start time,
     * so the VM does not depend on the image store at all. */
    {
        char kresolved[1024], localname[1024];
        nv_config_resolve(idir, c.kernel, kresolved, sizeof(kresolved));
        if (copy_to_vm_file(kresolved, vmdir, localname, sizeof(localname)) != 0) {
            fprintf(stderr, "nanovm: failed to copy kernel %s into %s\n", kresolved, vmdir);
            nv_remove_tree(vmdir);
            free(iconf); free(idir); free(vmdir);
            return 1;
        }
        snprintf(c.kernel, sizeof(c.kernel), "%s", localname);
        if (*c.initrd) {
            char iresolved[1024];
            nv_config_resolve(idir, c.initrd, iresolved, sizeof(iresolved));
            if (copy_to_vm_file(iresolved, vmdir, localname, sizeof(localname)) != 0) {
                fprintf(stderr, "nanovm: failed to copy initrd %s into %s\n", iresolved, vmdir);
                nv_remove_tree(vmdir);
                free(iconf); free(idir); free(vmdir);
                return 1;
            }
            snprintf(c.initrd, sizeof(c.initrd), "%s", localname);
        }
    }
    char *vconf = nv_path_join(vmdir, "vm.conf");
    int rc = nv_config_write_file(vconf, &c);
    free(vconf);
    (void)nv_fsync_dir(vmdir);
    if (rc != 0) {
        fprintf(stderr, "nanovm: failed to write vm.conf\n");
        nv_remove_tree(vmdir);
        free(iconf); free(idir); free(vmdir);
        return 1;
    }
    printf("%s\n", name);
    free(iconf); free(idir); free(vmdir);
    return 0;
}

static void print_dry_run(const NvConfig *c, const char *vmdir) {
    char rootfs[1024];
    snprintf(rootfs, sizeof(rootfs), "%s/rootfs.ext4", vmdir);
    const char *fcbin = "firecracker";
    char *boot = fc_boot_source_json(c, vmdir);
    char *mach = fc_machine_config_json(c);
    char *drive = fc_drive_json(rootfs);
    printf("# NanoVM dry run (nothing started)\n");
    printf("# VM: %s  image: %s  vcpu=%d mem=%dMiB net=%s tap=%s\n",
           c->name, c->image, c->vcpu, c->memory_mb, c->net, *c->tap ? c->tap : "-");
    printf("$ %s --api-sock %s/fc.sock --id %s\n", fcbin, vmdir, c->name);
    printf("PUT /boot-source %s\n", boot);
    printf("PUT /machine-config %s\n", mach);
    printf("PUT /drives/rootfs %s\n", drive);
    if (strcmp(c->net, "vsock") == 0) {
        char *vs = fc_vsock_json(vmdir);
        printf("PUT /vsock %s\n", vs);
        printf("# host proxy listens on %s/vsock.sock_%d (guest bridge -> vsock -> proxy)\n",
               vmdir, c->proxy_port);
        free(vs);
    }
    if ((strcmp(c->net, "proxy") == 0 || strcmp(c->net, "tap") == 0) && *c->tap) {
        char *net = fc_network_json(c->tap);
        printf("PUT /network-interfaces/eth0 %s\n", net);
        free(net);
    }
    printf("PUT /actions {\"action_type\":\"InstanceStart\"}\n");
    free(boot); free(mach); free(drive);
}

/* Wait until the guest's agent CLIs actually appear in /usr/local/bin
 * (polling the share agent every 2s), draining the serial console to
 * the terminal meanwhile. Returns 1 = installed, 0 = interrupted by
 * the user, -1 = timed out (15 min), -2 = installer reported failure. */
static volatile sig_atomic_t g_wait_stop = 0;
static void wait_sigint_handler(int sig) { (void)sig; g_wait_stop = 1; }

static int wait_for_agent_clis(const char *vmdir, const char *agent_list, int pty_master) {
    char expected[16][64];
    int nexp = 0;
    char *copy = nv_xstrdup(agent_list);
    char *save = NULL;
    for (char *tok = strtok_r(copy, ",", &save); tok && nexp < 16; tok = strtok_r(NULL, ",", &save)) {
        tok = nv_trim(tok);
        const NvAgentPreset *a = nv_agent_lookup(tok);
        if (!a || !a->cli) continue;
        int dup = 0;
        for (int i = 0; i < nexp; i++)
            if (!strcmp(expected[i], a->cli)) dup = 1;
        if (!dup) snprintf(expected[nexp++], sizeof(expected[0]), "%s", a->cli);
    }
    free(copy);
    if (nexp == 0) return 1;

    struct termios orig;
    int have_term = pty_master >= 0 && isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &orig) == 0;
    if (have_term) {
        struct termios raw = orig;
        raw.c_lflag &= ~(unsigned)(ICANON | ECHO);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 1;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    struct sigaction sa, oldint, oldterm;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = wait_sigint_handler;
    sigaction(SIGINT, &sa, &oldint);
    sigaction(SIGTERM, &sa, &oldterm);
    g_wait_stop = 0;

    printf("\nnanovm: waiting for agent CLI(s) to install in the guest (%s)...\n", agent_list);
    fflush(stdout);
    time_t start = time(NULL);
    long last_check = -2, last_progress = -1;
    int progress_pending = 0; /* a progress line without trailing newline is on screen */
    char missing[256] = "";
    int have_missing = 0;
    int result = -1; /* -1 timeout, 0 interrupted, 1 installed */
    int done = 0;
    while (!g_wait_stop && !done) {
        long elapsed = (long)(time(NULL) - start);
        if (elapsed >= 900) break;
        if (pty_master >= 0) {
            struct pollfd pfd = { .fd = pty_master, .events = POLLIN, .revents = 0 };
            if (poll(&pfd, 1, 200) > 0 && (pfd.revents & POLLIN)) {
                char buf[4096];
                ssize_t n = read(pty_master, buf, sizeof(buf));
                if (n > 0) {
                    /* End any pending progress line before console output
                     * so the two don't garble into each other mid-line.
                     * (Do NOT reset last_progress: that re-armed the
                     * per-second repaint every 200ms loop while console
                     * output streamed, spamming the same second forever.) */
                    if (progress_pending) {
                        (void)!write(STDOUT_FILENO, "\n", 1);
                        progress_pending = 0;
                    }
                    ssize_t off = 0;
                    while (off < n) {
                        ssize_t w = write(STDOUT_FILENO, buf + off, (size_t)(n - off));
                        if (w <= 0) break;
                        off += w;
                    }
                }
            }
        } else {
            usleep(200000);
        }
        /* Repaint the progress line once per second (the guest itself is
         * only polled every 2s; the tick uses the last known missing set
         * so the counter never jumps in 15s clumps). */
        if (elapsed != last_progress) {
            printf("\rnanovm: still installing (%s) — %lds elapsed   ",
                   have_missing ? missing : "starting…", elapsed);
            fflush(stdout);
            last_progress = elapsed;
            progress_pending = 1;
        }
        if (elapsed - last_check < 2) continue;
        last_check = elapsed;
        ShareEntry *entries = NULL;
        int nent = 0;
        if (share_list_remote(vmdir, "/usr/local/bin", &entries, &nent, 1) != 0)
            continue; /* share agent not up yet */
        char missing_now[256] = "";
        int nmissing = 0;
        for (int i = 0; i < nexp; i++) {
            int found = 0;
            for (int j = 0; j < nent; j++)
                if (!strcmp(entries[j].name, expected[i])) found = 1;
            if (!found) {
                if (nmissing) strncat(missing_now, ", ", sizeof(missing_now) - strlen(missing_now) - 1);
                strncat(missing_now, expected[i], sizeof(missing_now) - strlen(missing_now) - 1);
                nmissing++;
            }
        }
        free(entries);
        snprintf(missing, sizeof(missing), "%s", missing_now);
        have_missing = 1;
        /* Fail fast: if the installer service already failed (marker
         * file), the CLIs will never appear — don't wait out the 15m. */
        {
            ShareEntry *fentries = NULL;
            int nfent = 0;
            if (share_list_remote(vmdir, "/run/nanovm", &fentries, &nfent, 1) == 0) {
                for (int j = 0; j < nfent; j++)
                    if (!strcmp(fentries[j].name, "agent-install.failed")) {
                        result = -2;
                        done = 1;
                    }
                free(fentries);
                if (done) break;
            }
        }
        if (nmissing == 0) {
            result = 1;
            done = 1;
            break;
        }
    }
    if (g_wait_stop) result = 0;
    sigaction(SIGINT, &oldint, NULL);
    sigaction(SIGTERM, &oldterm, NULL);
    if (have_term) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    if (result == 1)
        printf("\nnanovm: agent CLI(s) installed.\n");
    else if (result == -2)
        fprintf(stderr,
                "\nnanovm: agent auto-install FAILED inside the guest.\n"
                "Common cause: a download domain is not allowlisted yet, or no guest network.\n"
                "Fix on the host (e.g. nanovm proxy preset apply <agent>), restart the VM "
                "(installer reruns on boot), and check: journalctl -u nanovm-agent-install -e\n");
    else if (result == 0)
        printf("\nnanovm: interrupted while waiting for agent CLIs (they keep installing in the guest)\n");
    else
        fprintf(stderr,
                "\nnanovm: timed out after 15m waiting for agent CLIs (%s).\n"
                "Inside the guest: journalctl -u nanovm-agent-install -e\n"
                "Retry there: systemctl start nanovm-agent-install\n",
                agent_list);
    fflush(stdout);
    return result;
}

int nv_vm_start(const char *name, int interactive, int dry_run) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (dry_run) { print_dry_run(&c, vmdir); return 0; }
    if (nv_vm_running_pid(name)) {
        if (interactive) {
            fprintf(stderr, "nanovm: VM '%s' is already running (pid %d); use `nanovm console %s` to watch its log\n",
                    name, nv_vm_running_pid(name), name);
            return 1;
        }
        /* Docker-like idempotency: starting a running VM is a no-op. */
        printf("VM '%s' is already running (pid %d)\n", name, nv_vm_running_pid(name));
        return 0;
    }
    /* Permanence self-heal (VMs created before per-VM kernel copies):
     * localize kernel/initrd into the VM dir while the image still
     * exists, and clear any stale pid/socket files left by a crash or
     * host reboot. The VM's disk/config are never touched by this. */
    if (nv_vm_detach_from_image(name) == 0)
        (void)nv_vm_load(name, &c, vmdir, sizeof(vmdir));
    clear_pidfile(vmdir);
    /* Reap a stale per-VM vsock proxy left by a crashed/killed session
     * (cmdline-verified inside) so its UDS path is free for this boot. */
    kill_vsock_proxy(vmdir, &c);
    {
        char kpath[1024];
        nv_config_resolve(vmdir, c.kernel, kpath, sizeof(kpath));
        if (!nv_exists(kpath)) {
            fprintf(stderr,
                    "nanovm: VM '%s' cannot start: its kernel file is missing (%s).\n"
                    "The VM itself is NOT deleted — only that file is gone. Restore it\n"
                    "(e.g. re-import its image and copy the kernel into %s/,\n"
                    "or set kernel= in %s/vm.conf), then start it again.\n",
                    name, kpath, vmdir, vmdir);
            return 1;
        }
        char rpath[1024];
        snprintf(rpath, sizeof(rpath), "%s/rootfs.ext4", vmdir);
        if (!nv_exists(rpath)) {
            fprintf(stderr,
                    "nanovm: VM '%s' cannot start: its disk is missing (%s).\n"
                    "The VM config is intact; restore the disk file or remove the VM\n"
                    "with `nanovm rm %s`.\n", name, rpath, name);
            return 1;
        }
    }
    char *fcbin = nv_firecracker_path();
    if (!nv_is_exec(fcbin)) {
        fprintf(stderr, "nanovm: firecracker binary not found (looked for: %s)\n", fcbin);
        fprintf(stderr,
                "NanoVM drives Firecracker, which is a separate binary (not bundled).\n"
                "Install it with one command:\n"
                "    scripts/install-firecracker.sh\n"
                "…or download it yourself from\n"
                "    https://github.com/firecracker-microvm/firecracker/releases\n"
                "put it on PATH (or ~/.local/bin, next to ./nanovm), or set:\n"
                "    export NANOVM_FIRECRACKER=/path/to/firecracker\n"
                "Then verify with: nanovm doctor\n");
        free(fcbin);
        return 1;
    }
    if (access("/dev/kvm", R_OK | W_OK) != 0) {
        fprintf(stderr, "nanovm: /dev/kvm not accessible (%s). Firecracker needs KVM.\n",
                strerror(errno));
        free(fcbin);
        return 1;
    }
    free(fcbin);

    char sockpath[1024];
    snprintf(sockpath, sizeof(sockpath), "%s/fc.sock", vmdir);
    pid_t fcpid = -1;
    int pty_master = -1;
    if (fc_launch(name, vmdir, sockpath, interactive, &fcpid, &pty_master) != 0) {
        fprintf(stderr, "nanovm: failed to launch firecracker for '%s'\n", name);
        return 1;
    }
    /* Reap-guard: detached firecracker must not linger as our zombie when
     * this process exits; we set SIGCHLD to SIG_IGN only briefly here. */
    if (fc_wait_socket(sockpath, fcpid, 5) != 0) {
        if (interactive)
            fprintf(stderr, "nanovm: firecracker for '%s' died before API socket appeared (its output went to the console above)\n", name);
        else
            fprintf(stderr, "nanovm: firecracker for '%s' died before API socket appeared; see %s/serial.log\n",
                    name, vmdir);
        kill(fcpid, SIGKILL);
        reap_or_kill(fcpid);
        if (pty_master >= 0) close(pty_master);
        return 1;
    }
    write_pidfile(vmdir, fcpid);

    char rootfs[1024];
    snprintf(rootfs, sizeof(rootfs), "%s/rootfs.ext4", vmdir);
    /* vm.conf already stores absolute kernel/rootfs paths; bundle dir is
     * vmdir but absolute fields resolve as-is. */
    if (fc_configure_and_start(sockpath, &c, vmdir, rootfs) != 0) {
        fprintf(stderr, "nanovm: failed to configure/start VM '%s'\n", name);
        kill(fcpid, SIGTERM);
        reap_or_kill(fcpid); /* don't clear pidfile while it may still hold the disk/vsock */
        clear_pidfile(vmdir);
        if (pty_master >= 0) close(pty_master);
        return 1;
    }
    if (strcmp(c.net, "vsock") == 0 && spawn_vsock_proxy(vmdir, &c) != 0)
        fprintf(stderr, "nanovm: warning: host vsock proxy listener failed to start (see %s/proxy.log); guest internet via proxy will not work\n", vmdir);
    if (interactive) {
        printf("nanovm: VM '%s' running. Ctrl-C stops it (no detach in interactive mode).\n", name);
        if (*c.agent && strcmp(c.net, "vsock") == 0) {
            int wr = wait_for_agent_clis(vmdir, c.agent, pty_master);
            if (wr == 0) {
                /* Interrupted during the wait: same as Ctrl-C at the pump. */
                close(pty_master);
                nv_vm_stop(name, 0);
                return 0;
            }
        }
        int rc = nv_vm_pump_console(pty_master, fcpid);
        close(pty_master);
        /* Guest/host asked us to exit: stop the VM cleanly. */
        nv_vm_stop(name, 0);
        return rc;
    }
    printf("Started '%s' (firecracker pid %d)\n", name, (int)fcpid);
    if (*c.agent)
        printf("  agents  : %s installing on first boot inside the guest (logs: journalctl -u nanovm-agent-install)\n", c.agent);
    printf("  console : nanovm console %s\n", name);
    printf("  logs    : nanovm logs -f %s\n", name);
    printf("  stop    : nanovm stop %s\n", name);
    return 0;
}

static volatile sig_atomic_t g_got_sigint = 0;
static void on_sigint(int sig) { (void)sig; g_got_sigint = 1; }

int nv_vm_pump_console(int pty_master, pid_t fcpid) {
    struct termios orig;
    int have_term = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &orig) == 0;
    if (have_term) {
        struct termios raw = orig;
        raw.c_lflag &= ~(unsigned)(ICANON | ECHO);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 1;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    g_got_sigint = 0;

    char buf[8192];
    int rc = 0;
    char stdinbuf[4096];
    size_t inlen = 0;
    for (;;) {
        struct pollfd pfds[2];
        pfds[0].fd = STDIN_FILENO; pfds[0].events = POLLIN;
        pfds[1].fd = pty_master; pfds[1].events = POLLIN;
        int pr = poll(pfds, 2, 200);
        if (pr < 0 && errno == EINTR) {
            if (g_got_sigint) break;
            continue;
        }
        if (g_got_sigint) break;
        if (pfds[1].revents & POLLIN) {
            ssize_t n = read(pty_master, buf, sizeof(buf));
            if (n > 0) {
                ssize_t off = 0;
                while (off < n) {
                    ssize_t w = write(STDOUT_FILENO, buf + off, (size_t)(n - off));
                    if (w <= 0) break;
                    off += w;
                }
            } else if (n == 0) {
                break;
            } else if (errno != EIO && errno != EINTR) {
                break;
            }
        }
        if (pfds[0].revents & POLLIN) {
            ssize_t n = read(STDIN_FILENO, stdinbuf + inlen, sizeof(stdinbuf) - inlen);
            if (n > 0) {
                inlen += (size_t)n;
                ssize_t off = 0;
                while (off < (ssize_t)inlen) {
                    ssize_t w = write(pty_master, stdinbuf + off, inlen - (size_t)off);
                    if (w <= 0) break;
                    off += w;
                }
                memmove(stdinbuf, stdinbuf + off, inlen - (size_t)off);
                inlen -= (size_t)off;
            }
        }
        if (fcpid > 0 && !nv_pid_alive(fcpid)) break;
    }
    if (have_term) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    return rc;
}

int nv_vm_stop(const char *name, int force) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    kill_vsock_proxy(vmdir, &c);
    int pid = nv_vm_running_pid(name);
    if (!pid) {
        clear_pidfile(vmdir);
        printf("'%s' is not running\n", name);
        return 0;
    }
    kill((pid_t)pid, force ? SIGKILL : SIGTERM);
    for (int i = 0; i < 50 && nv_pid_alive((pid_t)pid); i++) usleep(100000);
    if (nv_pid_alive((pid_t)pid)) kill((pid_t)pid, SIGKILL);
    clear_pidfile(vmdir);
    printf("Stopped '%s'\n", name);
    return 0;
}

int nv_vm_kill(const char *name) { return nv_vm_stop(name, 1); }

int nv_vm_restart(const char *name) {
    nv_vm_stop(name, 0);
    return nv_vm_start(name, 0, 0);
}

int nv_vm_remove(const char *name, int force) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (nv_vm_running_pid(name)) {
        if (!force) {
            fprintf(stderr, "nanovm: '%s' is running; stop it first or use --force/-f\n", name);
            return 1;
        }
        nv_vm_stop(name, 1);
    }
    /* Kill the per-VM vsock proxy even if Firecracker already died:
     * otherwise its setsid child is orphaned and its pidfile is about
     * to be deleted with the VM dir. */
    kill_vsock_proxy(vmdir, &c);
    int rc = nv_remove_tree(vmdir);
    if (rc == 0) printf("Removed '%s'\n", name);
    else fprintf(stderr, "nanovm: failed to remove %s\n", vmdir);
    return rc ? 1 : 0;
}

int nv_vm_wipe(const char *name, int force) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (nv_vm_running_pid(name)) {
        if (!force) {
            fprintf(stderr, "nanovm: '%s' is running; stop it first or use --force/-f to wipe it\n", name);
            return 1;
        }
        nv_vm_stop(name, 1);
    }
    kill_vsock_proxy(vmdir, &c);
    /* Overwrite-then-remove: disk, snapshot state+memory, logs. Plain
     * `rm` only unlinks; this is the "make the data's gone" command. */
    int rc = nv_wipe_tree(vmdir);
    if (rc == 0) {
        printf("Erased VM '%s' (%s wiped)\n", name, vmdir);
        printf("Note: clones made from '%s' are separate copies and were NOT erased.\n", name);
        return 0;
    }
    fprintf(stderr, "nanovm: failed to fully erase %s (some files may remain)\n", vmdir);
    return 1;
}

int nv_vm_wipe_all_vms(void) {
    char **names = NULL;
    int n = nv_vm_list_names(&names);
    int fails = 0;
    for (int i = 0; i < n; i++) {
        if (nv_vm_wipe(names[i], 1) != 0) fails++;
        free(names[i]);
    }
    free(names);
    if (n == 0) printf("No VMs to erase.\n");
    return fails ? 1 : 0;
}

int nv_vm_clone(const char *src, const char *dst) {
    if (!nv_valid_name(dst)) { fprintf(stderr, "nanovm: invalid name '%s'\n", dst); return 1; }
    NvConfig c;
    char srcdir[1024];
    if (nv_vm_load(src, &c, srcdir, sizeof(srcdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", src);
        return 1;
    }
    if (nv_vm_running_pid(src)) {
        fprintf(stderr, "nanovm: stop '%s' before cloning (disk would be inconsistent)\n", src);
        return 1;
    }
    char *dstdir = nv_vm_dir(dst);
    if (nv_exists(dstdir)) {
        fprintf(stderr, "nanovm: VM '%s' already exists\n", dst);
        free(dstdir);
        return 1;
    }
    if (nv_mkdir_p(dstdir) != 0) { free(dstdir); return 1; }
    char sroot[1024], droot[1024];
    snprintf(sroot, sizeof(sroot), "%s/rootfs.ext4", srcdir);
    snprintf(droot, sizeof(droot), "%s/rootfs.ext4", dstdir);
    if (nv_copy_file(sroot, droot) != 0) {
        fprintf(stderr, "nanovm: clone copy failed\n");
        nv_remove_tree(dstdir);
        free(dstdir);
        return 1;
    }
    /* The clone gets its own kernel/initrd copies too (permanent and
     * independent of both the source VM and the source image). */
    {
        char kresolved[1024], localname[1024];
        nv_config_resolve(srcdir, c.kernel, kresolved, sizeof(kresolved));
        if (copy_to_vm_file(kresolved, dstdir, localname, sizeof(localname)) != 0) {
            fprintf(stderr, "nanovm: clone: failed to copy kernel %s\n", kresolved);
            nv_remove_tree(dstdir);
            free(dstdir);
            return 1;
        }
        snprintf(c.kernel, sizeof(c.kernel), "%s", localname);
        if (*c.initrd) {
            char iresolved[1024];
            nv_config_resolve(srcdir, c.initrd, iresolved, sizeof(iresolved));
            if (copy_to_vm_file(iresolved, dstdir, localname, sizeof(localname)) != 0) {
                fprintf(stderr, "nanovm: clone: failed to copy initrd %s\n", iresolved);
                nv_remove_tree(dstdir);
                free(dstdir);
                return 1;
            }
            snprintf(c.initrd, sizeof(c.initrd), "%s", localname);
        }
    }
    snprintf(c.name, sizeof(c.name), "%s", dst);
    snprintf(c.rootfs, sizeof(c.rootfs), "%s", droot);
    { char now[40]; nv_now_iso(now, sizeof(now)); snprintf(c.created, sizeof(c.created), "%s", now); }
    char *conf = nv_path_join(dstdir, "vm.conf");
    int rc = nv_config_write_file(conf, &c);
    free(conf);
    (void)nv_fsync_dir(dstdir);
    free(dstdir);
    if (rc == 0) printf("Cloned '%s' -> '%s'\n", src, dst);
    return rc ? 1 : 0;
}

static void free_names(char **names, int n) {
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);
}

int nv_vm_ps(int show_all, int format) {
    char **names = NULL;
    int n = nv_vm_list_names(&names);
    if (n <= 0) {
        if (format == 2) printf("[]\n");
        else if (format == 0) printf("No VMs yet. Create one: nanovm run --name demo <image>\n");
        free_names(names, n);
        return 0;
    }
    if (format == 0)
        printf("%-28s %-20s %-10s %-8s %s\n", "NAME", "IMAGE", "STATE", "PID", "CMDLINE/CPU");
    else if (format == 2)
        printf("[\n");
    int first_row = 1;
    for (int i = 0; i < n; i++) {
        int running = nv_vm_running_pid(names[i]);
        if (!show_all && !running) {
            /* Docker ps hides stopped; docker ps -a shows all. Keep name for -a below. */
        }
        NvConfig c;
        char vmdir[1024];
        if (nv_vm_load(names[i], &c, vmdir, sizeof(vmdir)) != 0) continue;
        if (!show_all && !running) continue;
        if (format == 1) {
            printf("%s\n", names[i]);
            continue;
        }
        if (format == 2) {
            char *en = fc_json_escape(names[i]);
            char *ei = fc_json_escape(c.image);
            printf("%s  {\"name\":\"%s\",\"image\":\"%s\",\"state\":\"%s\",\"pid\":%d}",
                   first_row ? "" : ",\n", en, ei, running ? "running" : "stopped", running);
            free(en); free(ei);
            first_row = 0;
            continue;
        }
        char cpuinfo[128] = "";
        if (running) {
            char statpath[128];
            snprintf(statpath, sizeof(statpath), "/proc/%d/stat", running);
            char *data = NULL;
            if (nv_read_file(statpath, &data, NULL) == 0) {
                /* utime+stime are fields 14,15 — crude parse past last ')' */
                char *rp = strrchr(data, ')');
                if (rp) {
                    long long ut = 0, st = 0;
                    char *save = NULL;
                    int field = 3;
                    for (char *tok = strtok_r(rp + 2, " ", &save); tok; tok = strtok_r(NULL, " ", &save)) {
                        if (field == 14) ut = atoll(tok);
                        if (field == 15) st = atoll(tok);
                        field++;
                    }
                    snprintf(cpuinfo, sizeof(cpuinfo), "cpu_ticks=%lld", ut + st);
                }
                free(data);
            }
        }
        printf("%-28s %-20s %-10s %-8d %s\n", names[i], c.image,
               running ? "running" : "stopped", running, cpuinfo);
    }
    if (format == 2) printf(first_row ? "]\n" : "\n]\n");
    free_names(names, n);
    return 0;
}

int nv_vm_inspect(const char *name) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        /* Maybe it's an image name. */
        return nv_preset_show(name);
    }
    char *conf = nv_path_join(vmdir, "vm.conf");
    char *data = NULL;
    if (nv_read_file(conf, &data, NULL) == 0) {
        printf("%s", data);
        if (data[0] && data[strlen(data) - 1] != '\n') printf("\n");
        free(data);
    }
    int pid = nv_vm_running_pid(name);
    printf("state=%s\n", pid ? "running" : "stopped");
    printf("pid=%d\n", pid);
    printf("dir=%s\n", vmdir);
    char rootfs[1024];
    snprintf(rootfs, sizeof(rootfs), "%s/rootfs.ext4", vmdir);
    printf("rootfs=%s (%lld bytes)\n", rootfs, nv_file_size(rootfs));
    free(conf);
    return 0;
}

int nv_vm_logs(const char *name, int follow, int tail_lines) {
    char vmdir[1024];
    NvConfig c;
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/serial.log", vmdir);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("(no serial log yet for '%s' — start the VM first)\n", name);
        return 0;
    }
    char buf[8192];
    ssize_t n;
    struct stat st;
    off_t pos = 0;
    if (tail_lines > 0 && fstat(fd, &st) == 0 && st.st_size > 0) {
        /* Find the offset where the last tail_lines lines begin by
         * scanning backwards and counting newlines (a trailing newline
         * at EOF does not count as an extra empty line). */
        char lastch = 0;
        if (pread(fd, &lastch, 1, st.st_size - 1) == 1) {
            int trailing_nl = (lastch == '\n');
            long counted = 0;
            off_t remaining = st.st_size;
            off_t start = 0;
            while (remaining > 0 && start == 0) {
                size_t want = remaining > (off_t)sizeof(buf) ? sizeof(buf) : (size_t)remaining;
                off_t chunk_start = remaining - (off_t)want;
                ssize_t got = pread(fd, buf, want, chunk_start);
                if (got <= 0) break;
                for (ssize_t i = got - 1; i >= 0; i--) {
                    if (buf[i] != '\n') continue;
                    if (trailing_nl) { trailing_nl = 0; continue; }
                    if (++counted >= tail_lines) { start = chunk_start + i + 1; break; }
                }
                remaining = chunk_start;
            }
            pos = start;
            lseek(fd, pos, SEEK_SET);
        }
    }
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        (void)!write(STDOUT_FILENO, buf, (size_t)n);
        pos += n;
    }
    if (!follow) { close(fd); return 0; }
    printf("--- following %s (Ctrl-C to stop) ---\n", path);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    g_got_sigint = 0;
    while (!g_got_sigint) {
        struct stat cur;
        int have_cur = (stat(path, &cur) == 0);
        if (have_cur && cur.st_size > pos) {
            lseek(fd, pos, SEEK_SET);
            while ((n = read(fd, buf, sizeof(buf))) > 0) {
                (void)!write(STDOUT_FILENO, buf, (size_t)n);
                pos += n;
            }
        }
        usleep(100000);
        cur.st_size = 0;
        if (!nv_vm_running_pid(name) && stat(path, &cur) == 0 && pos >= cur.st_size)
            break; /* VM stopped and log fully drained */
    }
    close(fd);
    return 0;
}

int nv_vm_console(const char *name) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (!nv_vm_running_pid(name)) {
        fprintf(stderr, "nanovm: '%s' is not running.\n"
                        "Start THIS VM detached, then follow its log:  nanovm start %s\n"
                        "Or start it with a writable console:        nanovm start -i %s  (Ctrl-C stops it)\n",
                name, name, name);
        return 1;
    }
    fprintf(stderr,
            "nanovm: attached to '%s' serial log (read-only; detached VMs log here).\n"
            "For a writable console, start with: nanovm run --interactive ...\n"
            "Press q or Ctrl-C to leave.\n", name);
    char path[1024];
    snprintf(path, sizeof(path), "%s/serial.log", vmdir);
    int fd = open(path, O_RDONLY);
    struct stat st;
    off_t pos = 0;
    if (fd >= 0 && fstat(fd, &st) == 0) pos = st.st_size;
    struct termios orig;
    int have_term = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &orig) == 0;
    if (have_term) {
        struct termios raw = orig;
        raw.c_lflag &= ~(unsigned)(ICANON | ECHO);
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    g_got_sigint = 0;
    char buf[8192];
    while (!g_got_sigint) {
        struct pollfd pfds[2];
        pfds[0].fd = STDIN_FILENO; pfds[0].events = POLLIN;
        pfds[1].fd = fd; pfds[1].events = POLLIN;
        int pr = poll(pfds, 2, 200);
        if (pr < 0 && errno == EINTR) continue;
        if (pfds[0].revents & POLLIN) {
            char ch;
            if (read(STDIN_FILENO, &ch, 1) == 1 && (ch == 'q' || ch == 27)) break;
        }
        if (fd >= 0) {
            struct stat cur;
            if (stat(path, &cur) == 0 && cur.st_size > pos) {
                lseek(fd, pos, SEEK_SET);
                ssize_t n;
                while ((n = read(fd, buf, sizeof(buf))) > 0) {
                    (void)!write(STDOUT_FILENO, buf, (size_t)n);
                    pos += n;
                }
            }
        }
    }
    if (have_term) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    if (fd >= 0) close(fd);
    return 0;
}

int nv_vm_ssh(const char *name, const char *remote_cmd) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (!*c.guest_ip) {
        fprintf(stderr, "nanovm: VM '%s' has no guest_ip= in its config; SSH needs net=tap|proxy + guest_ip.\n", name);
        return 1;
    }
    /* A crafted preset could set guest_ip=-oProxyCommand=<cmd>: ssh
     * would parse it as an option and run <cmd> on the host. */
    if (c.guest_ip[0] == '-') {
        fprintf(stderr, "nanovm: VM '%s' has an invalid guest_ip '%s' (must be an IP literal)\n", name, c.guest_ip);
        return 1;
    }
    const char *user = *c.ssh_user ? c.ssh_user : "root";
    char portbuf[32];
    snprintf(portbuf, sizeof(portbuf), "%d", c.ssh_port > 0 ? c.ssh_port : 22);
    printf("nanovm: ssh %s@%s -p %s\n", user, c.guest_ip, portbuf);
    pid_t pid = fork();
    if (pid == 0) {
        if (remote_cmd && *remote_cmd) {
            execlp("ssh", "ssh", "-p", portbuf, "-o", "StrictHostKeyChecking=accept-new",
                   "-l", user, c.guest_ip, remote_cmd, (char *)NULL);
        } else {
            execlp("ssh", "ssh", "-p", portbuf, "-o", "StrictHostKeyChecking=accept-new",
                   "-l", user, c.guest_ip, (char *)NULL);
        }
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

/* ---- folder sharing (on-demand, vsock; nothing shared by default) ---- */

#define NV_SHARE_PORT 4096

static int fd_write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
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

static int share_connect_fd(const char *vmdir, int quiet) {
    char path[1024];
    snprintf(path, sizeof(path), "%s/vsock.sock", vmdir);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv; tv.tv_sec = 30; tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) { close(fd); return -1; }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        if (!quiet)
            fprintf(stderr, "nanovm share: cannot connect to %s (is the VM running with net=vsock?)\n", path);
        close(fd);
        return -1;
    }
    FILE *f = fdopen(fd, "r+");
    if (!f) { close(fd); return -1; }
    fprintf(f, "CONNECT %d\n", NV_SHARE_PORT);
    fflush(f);
    char line[256];
    if (!fgets(line, sizeof(line), f) || strncmp(line, "OK", 2) != 0) {
        if (!quiet)
            fprintf(stderr,
                    "nanovm share: guest share agent not reachable.\n"
                    "The VM must be running with net=vsock and have nanovm-share injected\n"
                    "(VMs created before this feature: recreate with --net vsock).\n");
        fclose(f);
        return -1;
    }
    /* Detach a dup'd fd from the stdio stream (handshake line consumed;
     * nothing beyond "OK" is buffered by the guest yet). */
    int outfd = dup(fd);
    fclose(f);
    return outfd;
}

static FILE *share_connect(const char *vmdir) {
    int fd = share_connect_fd(vmdir, 0);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "r+");
    if (!f) close(fd);
    return f;
}

static int share_copy_exact(FILE *out, FILE *in, long long size) {
    char buf[65536];
    long long left = size;
    while (left > 0) {
        size_t want = left > (long long)sizeof(buf) ? sizeof(buf) : (size_t)left;
        size_t n = fread(buf, 1, want, in);
        if (n == 0) return -1;
        if (fwrite(buf, 1, n, out) != n) return -1;
        left -= (long long)n;
    }
    return fflush(out) == 0 ? 0 : -1;
}

static const char *path_basename(const char *p) {
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static void join_guest(char *out, size_t outsz, const char *dir, const char *name) {
    size_t dl = strlen(dir);
    if (dl && dir[dl - 1] == '/') snprintf(out, outsz, "%s%s", dir, name);
    else snprintf(out, outsz, "%s/%s", dir, name);
}

static int share_put_file(const char *vmdir, const char *localpath, const char *guestpath) {
    struct stat st;
    if (stat(localpath, &st) != 0 || !S_ISREG(st.st_mode)) {
        fprintf(stderr, "nanovm share: not a regular file: %s\n", localpath);
        return 1;
    }
    FILE *in = fopen(localpath, "rb");
    if (!in) { fprintf(stderr, "nanovm share: cannot open %s: %s\n", localpath, strerror(errno)); return 1; }
    FILE *f = share_connect(vmdir);
    if (!f) { fclose(in); return 1; }
    fprintf(f, "PUT %s %lld\n", guestpath, (long long)st.st_size);
    int rc = share_copy_exact(f, in, (long long)st.st_size);
    fclose(in);
    if (rc != 0) { fprintf(stderr, "nanovm share: transfer failed for %s\n", localpath); fclose(f); return 1; }
    char line[256];
    line[0] = '\0';
    if (!fgets(line, sizeof(line), f) || strncmp(line, "OK", 2) != 0) {
        fprintf(stderr, "nanovm share: guest rejected %s: %s\n", guestpath, line[0] ? line : "(no reply)");
        fclose(f);
        return 1;
    }
    fclose(f);
    printf("push %s -> %s (%lld bytes)\n", localpath, guestpath, (long long)st.st_size);
    return 0;
}

static int share_mkdir_remote(const char *vmdir, const char *guestdir) {
    FILE *f = share_connect(vmdir);
    if (!f) return 1;
    fprintf(f, "MKDIR %s\n", guestdir);
    char line[256];
    line[0] = '\0';
    int ok = fgets(line, sizeof(line), f) && strncmp(line, "OK", 2) == 0;
    if (!ok) fprintf(stderr, "nanovm share: guest mkdir %s failed: %s\n", guestdir, line[0] ? line : "?");
    fclose(f);
    return ok ? 0 : 1;
}

static int share_push_rec(const char *vmdir, const char *localpath, const char *guestdir);

static int share_push_rec(const char *vmdir, const char *localpath, const char *guestdir) {
    struct stat st;
    if (stat(localpath, &st) != 0) {
        fprintf(stderr, "nanovm share: cannot stat %s: %s\n", localpath, strerror(errno));
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        char gp[2048];
        join_guest(gp, sizeof(gp), guestdir, path_basename(localpath));
        return share_put_file(vmdir, localpath, gp);
    }
    if (!S_ISDIR(st.st_mode)) {
        fprintf(stderr, "nanovm share: skipping non-file/non-dir: %s\n", localpath);
        return 1;
    }
    const char *base = path_basename(localpath);
    char gdir[2048];
    if (!*base || !strcmp(base, ".") || !strcmp(base, ".."))
        snprintf(gdir, sizeof(gdir), "%s", guestdir);
    else
        join_guest(gdir, sizeof(gdir), guestdir, base);
    if (share_mkdir_remote(vmdir, gdir) != 0) return 1;
    DIR *d = opendir(localpath);
    if (!d) { fprintf(stderr, "nanovm share: cannot open dir %s\n", localpath); return 1; }
    int rc = 0, pushed = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[2048];
        snprintf(child, sizeof(child), "%s/%s", localpath, e->d_name);
        if (share_push_rec(vmdir, child, gdir) == 0) pushed++;
        else rc = 1;
    }
    closedir(d);
    printf("push dir %s -> %s (%d entries)\n", localpath, gdir, pushed);
    return rc;
}

/* The guest is untrusted: a LIST entry name must be ONE path component.
 * Anything with '/', '.', '..' or control chars would let a hostile
 * guest make `share pull` write outside the destination the user chose
 * (e.g. overwriting ~/.local/bin/nanovm). Reject the whole listing. */
static int share_name_ok(const char *name) {
    if (!name || !*name) return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p == '/' || *p < 0x20 || *p == 0x7f) return 0;
    return 1;
}

static int share_list_remote(const char *vmdir, const char *guestpath,
                             ShareEntry **out, int *count_out, int quiet) {
    int fd = share_connect_fd(vmdir, quiet);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "r+");
    if (!f) { close(fd); return -1; }
    if (!f) return -1;
    fprintf(f, "LIST %s\n", guestpath);
    char line[1024];
    if (!fgets(line, sizeof(line), f) || strncmp(line, "OK", 2) != 0) {
        fclose(f);
        return -1;
    }
    ShareEntry *arr = NULL;
    int n = 0, cap = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "END", 3) == 0) break;
        char ty = 0;
        long long sz = 0;
        char name[512];
        int used = 0;
        if (sscanf(line, "%c %lld %511[^\n]", &ty, &sz, name) < 3) {
            if (!quiet) fprintf(stderr, "nanovm share: malformed LIST entry from guest, refusing pull\n");
            free(arr); fclose(f); return -1;
        }
        (void)used;
        if ((ty != 'D' && ty != 'F') || sz < 0 || !share_name_ok(name) || n >= 8192) {
            if (!quiet)
                fprintf(stderr,
                        "nanovm share: hostile/invalid LIST entry from guest (type=%c size=%lld name='%s'), refusing pull\n",
                        ty ? ty : '?', sz, name);
            free(arr); fclose(f); return -1;
        }
        if (n == cap) { cap = cap ? cap * 2 : 32; arr = nv_xrealloc(arr, (size_t)cap * sizeof(*arr)); }
        arr[n].type = ty; arr[n].size = sz;
        snprintf(arr[n].name, sizeof(arr[n].name), "%s", name);
        n++;
    }
    fclose(f);
    *out = arr; *count_out = n;
    return 0;
}

static int share_get_file(const char *vmdir, const char *guestpath, const char *localpath) {
    FILE *f = share_connect(vmdir);
    if (!f) return 1;
    fprintf(f, "GET %s\n", guestpath);
    char line[256];
    if (!fgets(line, sizeof(line), f)) { fclose(f); return 1; }
    if (strncmp(line, "OK", 2) != 0) {
        fprintf(stderr, "nanovm share: guest GET %s failed: %s\n", guestpath, line);
        fclose(f);
        return 1;
    }
    char *endp = NULL;
    long long size = strtoll(line + 2, &endp, 10);
    if (endp == line + 2 || size < 0) {
        fprintf(stderr, "nanovm share: guest announced an invalid size for %s, refusing pull\n", guestpath);
        fclose(f); return 1;
    }
    /* Ensure local parent exists, then refuse a size the destination
     * filesystem cannot hold (hostile guest disk-fill guard). */
    char parent[1024] = ".";
    {
        snprintf(parent, sizeof(parent), "%s", localpath);
        char *slash = strrchr(parent, '/');
        if (slash && slash != parent) { *slash = '\0'; nv_mkdir_p(parent); }
        else if (slash == parent) snprintf(parent, sizeof(parent), "/");
        struct statvfs sv;
        if (statvfs(parent, &sv) == 0 && sv.f_frsize > 0) {
            unsigned __int128 avail = (unsigned __int128)sv.f_bavail * sv.f_frsize;
            if ((unsigned __int128)(unsigned long long)size > avail) {
                fprintf(stderr, "nanovm share: guest file %s is %lld bytes but %s has only %llu available, refusing pull\n",
                        guestpath, size, parent, (unsigned long long)avail);
                fclose(f); return 1;
            }
        }
    }
    /* O_NOFOLLOW: never write through a pre-existing symlink at the
     * target. Entry names were validated to a single component in
     * share_list_remote, so this path cannot escape the destination. */
    int outfd = open(localpath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (outfd < 0) { fprintf(stderr, "nanovm share: cannot create %s: %s\n", localpath, strerror(errno)); fclose(f); return 1; }
    FILE *out = fdopen(outfd, "wb");
    if (!out) { fprintf(stderr, "nanovm share: cannot create %s: %s\n", localpath, strerror(errno)); close(outfd); fclose(f); return 1; }
    int rc = share_copy_exact(out, f, size);
    fclose(out); fclose(f);
    if (rc != 0) {
        unlink(localpath); /* do not leave a partial hostile file behind */
        fprintf(stderr, "nanovm share: transfer failed for %s\n", guestpath); return 1;
    }
    printf("pull %s -> %s (%lld bytes)\n", guestpath, localpath, size);
    return 0;
}

static int share_pull_rec(const char *vmdir, const char *guestpath, const char *localexact, int depth) {
    if (depth > 32) {
        fprintf(stderr, "nanovm share: guest directory nesting too deep at %s, refusing pull\n", guestpath);
        return 1;
    }
    ShareEntry *entries = NULL;
    int n = 0;
    if (share_list_remote(vmdir, guestpath, &entries, &n, 0) != 0)
        return share_get_file(vmdir, guestpath, localexact); /* not a dir: treat as file */
    nv_mkdir_p(localexact);
    int rc = 0;
    for (int i = 0; i < n; i++) {
        char gp[2048], lp[2048];
        join_guest(gp, sizeof(gp), guestpath, entries[i].name);
        snprintf(lp, sizeof(lp), "%s/%s", localexact, entries[i].name);
        if (entries[i].type == 'D') {
            if (share_pull_rec(vmdir, gp, lp, depth + 1) != 0) rc = 1;
        } else {
            if (share_get_file(vmdir, gp, lp) != 0) rc = 1;
        }
    }
    free(entries);
    return rc;
}

int nv_vm_share_push(const char *vm, const char *localpath, const char *guestdir) {
    NvConfig c; char vmdir[1024];
    if (nv_vm_load(vm, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm share: no such VM '%s'\n", vm); return 1;
    }
    if (!nv_vm_running_pid(vm)) {
        fprintf(stderr, "nanovm share: VM '%s' is not running (start it first)\n", vm); return 1;
    }
    return share_push_rec(vmdir, localpath, guestdir);
}

int nv_vm_share_pull(const char *vm, const char *guestpath, const char *localpath) {
    NvConfig c; char vmdir[1024];
    if (nv_vm_load(vm, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm share: no such VM '%s'\n", vm); return 1;
    }
    if (!nv_vm_running_pid(vm)) {
        fprintf(stderr, "nanovm share: VM '%s' is not running (start it first)\n", vm); return 1;
    }
    /* If localpath is an existing directory or ends with '/', place the
     * guest basename inside it; otherwise treat it as the exact target. */
    char target[2048];
    struct stat st;
    size_t ll = strlen(localpath);
    int isdir_hint = (ll && localpath[ll - 1] == '/') ||
                     (stat(localpath, &st) == 0 && S_ISDIR(st.st_mode));
    if (isdir_hint) {
        join_guest(target, sizeof(target), localpath, path_basename(guestpath));
    } else {
        snprintf(target, sizeof(target), "%s", localpath);
    }
    return share_pull_rec(vmdir, guestpath, target, 0);
}

int nv_vm_share_ls(const char *vm, const char *guestdir) {
    NvConfig c; char vmdir[1024];
    if (nv_vm_load(vm, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm share: no such VM '%s'\n", vm); return 1;
    }
    if (!nv_vm_running_pid(vm)) {
        fprintf(stderr, "nanovm share: VM '%s' is not running (start it first)\n", vm); return 1;
    }
    ShareEntry *entries = NULL;
    int n = 0;
    if (share_list_remote(vmdir, guestdir, &entries, &n, 0) != 0) {
        fprintf(stderr, "nanovm share: cannot list guest path '%s'\n", guestdir);
        return 1;
    }
    for (int i = 0; i < n; i++)
        printf("%s %12lld %s%s\n", entries[i].type == 'D' ? "d" : "-", entries[i].size,
               entries[i].name, entries[i].type == 'D' ? "/" : "");
    free(entries);
    return 0;
}

/* ---- exec (Docker-style, via the share agent's EXEC verb) ------------ */

int nv_vm_exec(const char *name, char *const cmdargv[], int cmdargc) {
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(name, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", name);
        return 1;
    }
    if (!nv_vm_running_pid(name)) {
        fprintf(stderr, "nanovm: VM '%s' is not running (start it first)\n", name);
        return 1;
    }
    if (strcmp(c.net, "vsock") != 0) {
        fprintf(stderr,
                "nanovm: exec needs a vsock-mode VM (share agent channel).\n"
                "Recreate with --net vsock: nanovm rm %s, then nanovm create --net vsock ...\n", name);
        return 1;
    }
    if (cmdargc < 1) {
        fprintf(stderr, "usage: nanovm exec <vm> [--] <command> [args...]\n");
        return 2;
    }
    for (int i = 0; i < cmdargc; i++) {
        if (strlen(cmdargv[i]) >= 2048 || strchr(cmdargv[i], '\n')) {
            fprintf(stderr, "nanovm: exec: argument too long or contains a newline (unsupported)\n");
            return 2;
        }
    }
    int fd = share_connect_fd(vmdir, 0);
    if (fd < 0) return 125;
    char hdr[64];
    int hn = snprintf(hdr, sizeof(hdr), "EXEC %d\n", cmdargc);
    if (fd_write_all(fd, hdr, (size_t)hn) != 0) { close(fd); return 125; }
    for (int i = 0; i < cmdargc; i++) {
        if (fd_write_all(fd, cmdargv[i], strlen(cmdargv[i])) != 0 ||
            fd_write_all(fd, "\n", 1) != 0) { close(fd); return 125; }
    }

    struct termios orig;
    int have_term = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &orig) == 0;
    if (have_term) {
        struct termios raw = orig;
        raw.c_lflag &= ~(unsigned)(ICANON | ECHO);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 1;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    struct sigaction sa, oldint, oldterm;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigaction(SIGINT, &sa, &oldint);
    sigaction(SIGTERM, &sa, &oldterm);
    g_got_sigint = 0;

    char *pend = NULL;
    size_t plen = 0, pcap = 0;
    int stdin_open = 1, sock_open = 1, interrupted = 0;
    char buf[8192];
    while (sock_open) {
        if (g_got_sigint) { interrupted = 1; break; }
        struct pollfd pfd[2];
        pfd[0].fd = stdin_open ? STDIN_FILENO : -1;
        pfd[0].events = POLLIN; pfd[0].revents = 0;
        pfd[1].fd = fd;
        pfd[1].events = POLLIN; pfd[1].revents = 0;
        int pr = poll(pfd, 2, 200);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (g_got_sigint) { interrupted = 1; break; }
        if (stdin_open && (pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                if (fd_write_all(fd, buf, (size_t)n) != 0) break;
            } else {
                stdin_open = 0;
                shutdown(fd, SHUT_WR);
            }
        }
        if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                buf_append(&pend, &plen, &pcap, buf, (size_t)n);
                /* Hold back the last 64 bytes so the trailing EXIT line
                 * is never printed; everything older streams live. */
                if (plen > 64) {
                    size_t emit = plen - 64;
                    ssize_t off = 0;
                    while (off < (ssize_t)emit) {
                        ssize_t w = write(STDOUT_FILENO, pend + off, emit - (size_t)off);
                        if (w <= 0) break;
                        off += w;
                    }
                    memmove(pend, pend + emit, plen - emit);
                    plen -= emit;
                    pend[plen] = '\0';
                }
            } else {
                sock_open = 0;
            }
        }
    }

    /* Parse "EXIT <code>" out of the held-back tail. */
    int code = 125;
    const char *exit_at = NULL;
    size_t exit_prefix = 0; /* bytes before the EXIT line to still print */
    if (plen >= 5 && !strncmp(pend, "EXIT ", 5)) {
        exit_at = pend;
        exit_prefix = 0;
    } else if (pend) {
        const char *hit = NULL, *p = pend;
        while (p < pend + plen) {
            const char *m = memmem(p, plen - (size_t)(p - pend), "\nEXIT ", 6);
            if (!m) break;
            hit = m + 1; /* points at 'E' */
            exit_prefix = (size_t)(hit - pend);
            p = hit + 1;
        }
        exit_at = hit;
    }
    if (exit_at) {
        code = atoi(exit_at + 5);
        if (exit_prefix > 0) {
            ssize_t off = 0;
            while (off < (ssize_t)exit_prefix) {
                ssize_t w = write(STDOUT_FILENO, pend + off, exit_prefix - (size_t)off);
                if (w <= 0) break;
                off += w;
            }
        }
    } else if (!interrupted && pend) {
        ssize_t off = 0;
        while (off < (ssize_t)plen) {
            ssize_t w = write(STDOUT_FILENO, pend + off, plen - (size_t)off);
            if (w <= 0) break;
            off += w;
        }
    }
    free(pend);
    sigaction(SIGINT, &oldint, NULL);
    sigaction(SIGTERM, &oldterm, NULL);
    if (have_term) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    close(fd);
    if (interrupted) {
        fprintf(stderr, "\nnanovm exec: interrupted (guest command terminated)\n");
        return 125;
    }
    if (code < 0 || code > 255) code = 125;
    return code;
}

/* ---- snapshots ------------------------------------------------------- */

static int snap_dir_path(const char *vm, const char *snap, char *out, size_t outsz) {
    /* Central guard: every snapshot path goes through here, so a name
     * like "../.." can never escape snapshots/ into a recursive delete
     * of the whole VM. */
    if (!nv_valid_name(snap)) return -1;
    char vmdir[1024];
    NvConfig c;
    if (nv_vm_load(vm, &c, vmdir, sizeof(vmdir)) != 0) return -1;
    snprintf(out, outsz, "%s/snapshots/%s", vmdir, snap);
    return 0;
}

int nv_vm_snapshot_create(const char *vm, const char *snap) {
    if (!nv_valid_name(snap)) { fprintf(stderr, "nanovm: invalid snapshot name '%s'\n", snap); return 1; }
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(vm, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", vm);
        return 1;
    }
    int pid = nv_vm_running_pid(vm);
    if (!pid) {
        fprintf(stderr, "nanovm: Firecracker snapshots need a running VM (pause+snapshot API).\n"
                        "Start '%s' first, then: nanovm snapshot create %s %s\n", vm, vm, snap);
        return 1;
    }
    char sdir[1024];
    if (snap_dir_path(vm, snap, sdir, sizeof(sdir)) != 0) return 1;
    if (nv_exists(sdir)) { fprintf(stderr, "nanovm: snapshot '%s' already exists\n", snap); return 1; }
    nv_mkdir_p(sdir);
    char sockpath[1024];
    snprintf(sockpath, sizeof(sockpath), "%s/fc.sock", vmdir);
    char *resp = NULL; int status = 0;
    /* Firecracker >=1.10: pause/resume is PATCH /vm {"state":...},
     * not PUT /actions InstancePause (removed). */
    const char *methods[2] = { "PATCH", "PUT" };
    const char *steps[2] = { "/vm", "/snapshot/create" };
    char snapjson[2048];
    char *esdir = fc_json_escape(sdir);
    snprintf(snapjson, sizeof(snapjson),
             "{\"snapshot_type\":\"Full\",\"snapshot_path\":\"%s/snapshot\",\"mem_file_path\":\"%s/mem\"}",
             esdir, esdir);
    free(esdir);
    const char *bodies[2] = { "{\"state\":\"Paused\"}", snapjson };
    for (int i = 0; i < 2; i++) {
        if (fc_api(sockpath, methods[i], steps[i], bodies[i], &resp, &status) != 0 || status < 200 || status >= 300) {
            fprintf(stderr, "nanovm: snapshot step %s %s failed (HTTP %d): %s\n", methods[i], steps[i], status, resp ? resp : "");
            free(resp);
            /* Try to resume so the VM is not left paused, drop partial snapshot. */
            fc_api(sockpath, "PATCH", "/vm", "{\"state\":\"Resumed\"}", NULL, NULL);
            nv_remove_tree(sdir);
            return 1;
        }
        free(resp); resp = NULL;
    }
    /* Copy the disk while paused for a consistent snapshot. */
    char sroot[1024], droot[1024];
    snprintf(sroot, sizeof(sroot), "%s/rootfs.ext4", vmdir);
    snprintf(droot, sizeof(droot), "%s/rootfs.ext4", sdir);
    int copyrc = nv_copy_file(sroot, droot);
    char *sconf = nv_path_join(sdir, "vm.conf");
    nv_config_write_file(sconf, &c);
    free(sconf);
    fc_api(sockpath, "PATCH", "/vm", "{\"state\":\"Resumed\"}", NULL, NULL);
    if (copyrc != 0) { fprintf(stderr, "nanovm: snapshot disk copy failed\n"); nv_remove_tree(sdir); return 1; }
    printf("Snapshot '%s' of '%s' created at %s\n", snap, vm, sdir);
    return 0;
}

int nv_vm_snapshot_list(const char *vm) {
    char vmdir[1024];
    NvConfig c;
    if (nv_vm_load(vm, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", vm);
        return 1;
    }
    char sdir[1024];
    snprintf(sdir, sizeof(sdir), "%s/snapshots", vmdir);
    DIR *d = opendir(sdir);
    if (!d) { printf("No snapshots for '%s'\n", vm); return 0; }
    struct dirent *e;
    int any = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char *full = nv_path_join(sdir, e->d_name);
        if (nv_is_dir(full)) { printf("%s\n", e->d_name); any = 1; }
        free(full);
    }
    closedir(d);
    if (!any) printf("No snapshots for '%s'\n", vm);
    return 0;
}

int nv_vm_snapshot_delete(const char *vm, const char *snap) {
    char sdir[1024];
    if (snap_dir_path(vm, snap, sdir, sizeof(sdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", vm);
        return 1;
    }
    if (!nv_exists(sdir)) { fprintf(stderr, "nanovm: no snapshot '%s' for '%s'\n", snap, vm); return 1; }
    /* Wipe (not plain unlink): a snapshot's mem file is a full RAM dump
     * and may contain secrets typed into the guest. */
    if (nv_wipe_tree(sdir) == 0) { printf("Erased snapshot '%s' of '%s'\n", snap, vm); return 0; }
    fprintf(stderr, "nanovm: failed to fully erase snapshot '%s'\n", snap);
    return 1;
}

int nv_vm_snapshot_fork(const char *vm, const char *snap, const char *new_name) {
    if (!nv_valid_name(vm) || !nv_valid_name(snap) || !nv_valid_name(new_name)) {
        fprintf(stderr, "nanovm: invalid VM/snapshot name\n");
        return 1;
    }
    char sdir[1024];
    if (snap_dir_path(vm, snap, sdir, sizeof(sdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", vm);
        return 1;
    }
    char sroot[1024], sconfpath[1024];
    snprintf(sroot, sizeof(sroot), "%s/rootfs.ext4", sdir);
    snprintf(sconfpath, sizeof(sconfpath), "%s/vm.conf", sdir);
    NvConfig sc;
    if (!nv_exists(sroot) || nv_config_parse_file(sconfpath, &sc) != 0) {
        fprintf(stderr, "nanovm: snapshot '%s' of '%s' is incomplete (missing its disk or vm.conf)\n", snap, vm);
        return 1;
    }
    char *dstdir = nv_vm_dir(new_name);
    if (nv_exists(dstdir)) {
        fprintf(stderr, "nanovm: VM '%s' already exists\n", new_name);
        free(dstdir);
        return 1;
    }
    if (nv_mkdir_p(dstdir) != 0) { free(dstdir); return 1; }
    char droot[1024];
    snprintf(droot, sizeof(droot), "%s/rootfs.ext4", dstdir);
    int fail = nv_copy_file(sroot, droot) != 0;
    /* Kernel/initrd: the snapshot-time config's files, resolved against
     * the source VM dir (where per-VM copies live), copied in like clone. */
    char vmdir[1024];
    NvConfig vc;
    if (!fail && nv_vm_load(vm, &vc, vmdir, sizeof(vmdir)) == 0) {
        char kresolved[1024], localname[1024];
        nv_config_resolve(vmdir, sc.kernel, kresolved, sizeof(kresolved));
        if (copy_to_vm_file(kresolved, dstdir, localname, sizeof(localname)) != 0) fail = 1;
        else {
            snprintf(sc.kernel, sizeof(sc.kernel), "%s", localname);
            if (*sc.initrd) {
                char iresolved[1024];
                nv_config_resolve(vmdir, sc.initrd, iresolved, sizeof(iresolved));
                if (copy_to_vm_file(iresolved, dstdir, localname, sizeof(localname)) != 0) fail = 1;
                else snprintf(sc.initrd, sizeof(sc.initrd), "%s", localname);
            }
        }
        snprintf(sc.image, sizeof(sc.image), "%s", vc.image);
    }
    if (fail) {
        fprintf(stderr, "nanovm: snapshot fork copy failed\n");
        nv_remove_tree(dstdir);
        free(dstdir);
        return 1;
    }
    snprintf(sc.name, sizeof(sc.name), "%s", new_name);
    snprintf(sc.rootfs, sizeof(sc.rootfs), "%s", droot);
    { char now[40]; nv_now_iso(now, sizeof(now)); snprintf(sc.created, sizeof(sc.created), "%s", now); }
    char *dconf = nv_path_join(dstdir, "vm.conf");
    int rc = nv_config_write_file(dconf, &sc);
    free(dconf);
    (void)nv_fsync_dir(dstdir);
    free(dstdir);
    if (rc != 0) return 1;
    if (*sc.agent) (void)nv_proxy_setup_for_agents(sc.agent);
    printf("Created VM '%s' from snapshot '%s' of '%s' (disk only, stopped; start it with: nanovm start %s)\n",
           new_name, snap, vm, new_name);
    return 0;
}

int nv_vm_snapshot_restore(const char *vm, const char *snap, const char *as_name) {
    if (!nv_valid_name(vm) || !nv_valid_name(snap)) return 1;
    const char *target = (as_name && *as_name) ? as_name : vm;
    if (!nv_valid_name(target)) { fprintf(stderr, "nanovm: invalid target name '%s'\n", target); return 1; }
    if (strcmp(target, vm) != 0) {
        /* Firecracker snapshots record the absolute rootfs path inside the
         * CRC64-protected state file, and FC 1.12's snapshot-editor cannot
         * rewrite it. Restoring under a different disk path is therefore
         * not safely possible. In-place restore (same VM, stopped) works:
         * we replace its disk with the snapshot's copy at the same path. */
        fprintf(stderr,
                "nanovm snapshot restore: --as '%s' is not supported.\n"
                "Firecracker snapshots bind to the original VM's disk path (CRC-protected state).\n"
                "Use in-place restore:  nanovm snapshot restore %s %s\n"
                "Or get a fresh, stopped VM from the snapshot-time disk:  nanovm snapshot fork %s %s %s\n"
                "(Note: `clone` copies the VM's CURRENT disk, not the snapshot's.)\n",
                target, vm, snap, vm, snap, target);
        return 1;
    }
    char sdir[1024];
    if (snap_dir_path(vm, snap, sdir, sizeof(sdir)) != 0) {
        fprintf(stderr, "nanovm: no such VM '%s'\n", vm);
        return 1;
    }
    char spath[1024], mpath[1024], sroot[1024], sconfpath[1024];
    snprintf(spath, sizeof(spath), "%s/snapshot", sdir);
    snprintf(mpath, sizeof(mpath), "%s/mem", sdir);
    snprintf(sroot, sizeof(sroot), "%s/rootfs.ext4", sdir);
    snprintf(sconfpath, sizeof(sconfpath), "%s/vm.conf", sdir);
    if (!nv_exists(spath) || !nv_exists(mpath)) {
        fprintf(stderr, "nanovm: snapshot '%s' incomplete (missing snapshot/mem files)\n", snap);
        return 1;
    }
    NvConfig c;
    if (nv_config_parse_file(sconfpath, &c) != 0) {
        fprintf(stderr, "nanovm: snapshot '%s' has no vm.conf\n", snap);
        return 1;
    }
    char *dstdir = nv_vm_dir(target);
    int existed = nv_exists(dstdir);
    if (existed && strcmp(target, vm) == 0 && nv_vm_running_pid(target)) {
        fprintf(stderr, "nanovm: stop '%s' before restoring in place\n", target);
        free(dstdir);
        return 1;
    }
    if (!existed) nv_mkdir_p(dstdir);
    char droot[1024];
    snprintf(droot, sizeof(droot), "%s/rootfs.ext4", dstdir);
    /* Safety backup of the live disk: restore overwrites it in place.
     * If the Firecracker load then fails, the backup is copied back so
     * a failed restore does not destroy the VM's current state. */
    char backup[1024];
    snprintf(backup, sizeof(backup), "%s/rootfs.pre-restore.ext4", dstdir);
    int have_backup = 0;
    if (nv_exists(droot) && nv_copy_file(droot, backup) == 0) have_backup = 1;
    if (nv_copy_file(sroot, droot) != 0) {
        fprintf(stderr, "nanovm: restore disk copy failed\n");
        free(dstdir);
        return 1;
    }
    snprintf(c.name, sizeof(c.name), "%s", target);
    snprintf(c.rootfs, sizeof(c.rootfs), "%s", droot);
    { char now[40]; nv_now_iso(now, sizeof(now)); snprintf(c.created, sizeof(c.created), "%s", now); }
    char *dconf = nv_path_join(dstdir, "vm.conf");
    nv_config_write_file(dconf, &c);
    free(dconf);

    /* Launch Firecracker and load the snapshot in place of InstanceStart. */
    if (nv_vm_running_pid(target)) nv_vm_stop(target, 0);
    char sockpath[1024];
    snprintf(sockpath, sizeof(sockpath), "%s/fc.sock", dstdir);
    pid_t fcpid = -1;
    if (fc_launch(target, dstdir, sockpath, 0, &fcpid, NULL) != 0 ||
        fc_wait_socket(sockpath, fcpid, 5) != 0) {
        fprintf(stderr, "nanovm: firecracker launch failed during restore\n");
        free(dstdir);
        return 1;
    }
    write_pidfile(dstdir, fcpid);
    /* In-place restore: /snapshot/load is the ONLY configuration step.
     * Boot-source, machine-config and the drive (whose path_on_host is the
     * very file we just replaced with the snapshot's disk copy) all come
     * from the snapshot state. resume_vm resumes the guest immediately. */
    char *resp = NULL; int status = 0;
    int ok = 1;
    char loadjson[2048];
    char *espath = fc_json_escape(spath);
    char *empath = fc_json_escape(mpath);
    snprintf(loadjson, sizeof(loadjson),
             "{\"snapshot_path\":\"%s\",\"mem_file_path\":\"%s\",\"enable_diff_snapshots\":false,\"resume_vm\":true}",
             espath, empath);
    free(espath); free(empath);
    if (fc_api(sockpath, "PUT", "/snapshot/load", loadjson, &resp, &status) != 0 ||
        status < 200 || status >= 300) {
        fprintf(stderr, "nanovm: restore step PUT /snapshot/load failed (HTTP %d): %s\n",
                status, resp ? resp : "");
        ok = 0;
    }
    free(resp);
    if (!ok) {
        kill(fcpid, SIGKILL);
        reap_or_kill(fcpid);
        clear_pidfile(dstdir);
        if (have_backup && nv_copy_file(backup, droot) == 0) {
            fprintf(stderr, "nanovm: restore failed; the VM's previous disk was put back\n");
            unlink(backup);
        }
        free(dstdir);
        return 1;
    }
    if (have_backup) unlink(backup);
    if (strcmp(c.net, "vsock") == 0)
        spawn_vsock_proxy(dstdir, &c);
    printf("Restored snapshot '%s' of '%s' as '%s' (resumed)\n", snap, vm, target);
    free(dstdir);
    return 0;
}

int nv_vm_snapshot_image(const char *vm) {
    (void)vm;
    return 1;
}
