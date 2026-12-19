#define _GNU_SOURCE 1
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __linux__
#include <linux/fs.h>
#endif

void *nv_xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) { fputs("nanovm: out of memory\n", stderr); exit(1); }
    return p;
}
void *nv_xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) { fputs("nanovm: out of memory\n", stderr); exit(1); }
    return q;
}
char *nv_xstrdup(const char *s) {
    if (!s) s = "";
    size_t n = strlen(s) + 1;
    char *p = nv_xmalloc(n);
    memcpy(p, s, n);
    return p;
}
char *nv_xstrndup(const char *s, size_t n) {
    char *p = nv_xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void compute_home(char *buf, size_t bufsz, int is_config) {
    const char *env = is_config ? getenv("NANOVM_CONFIG") : getenv("NANOVM_HOME");
    if (env && *env) { snprintf(buf, bufsz, "%s", env); return; }
    if (!is_config) {
        env = getenv("XDG_DATA_HOME");
        if (env && *env) { snprintf(buf, bufsz, "%s/nanovm", env); return; }
    } else {
        env = getenv("XDG_CONFIG_HOME");
        if (env && *env) { snprintf(buf, bufsz, "%s/nanovm", env); return; }
    }
    const char *home = getenv("HOME");
    if (!home || !*home) home = "/tmp";
    if (is_config) snprintf(buf, bufsz, "%s/.config/nanovm", home);
    else snprintf(buf, bufsz, "%s/.local/share/nanovm", home);
}

const char *nv_home(void) {
    static char buf[PATH_MAX];
    static int done = 0;
    if (!done) { compute_home(buf, sizeof(buf), 0); done = 1; }
    return buf;
}
const char *nv_config_dir(void) {
    static char buf[PATH_MAX];
    static int done = 0;
    if (!done) { compute_home(buf, sizeof(buf), 1); done = 1; }
    return buf;
}

char *nv_path_join(const char *a, const char *b) {
    if (!a || !*a) return nv_xstrdup(b ? b : "");
    if (!b || !*b) return nv_xstrdup(a);
    if (b[0] == '/') return nv_xstrdup(b);
    size_t na = strlen(a), nb = strlen(b);
    int slash = (na > 0 && a[na - 1] != '/') ? 1 : 0;
    char *p = nv_xmalloc(na + (size_t)slash + nb + 1);
    memcpy(p, a, na);
    if (slash) p[na++] = '/';
    memcpy(p + na, b, nb + 1);
    return p;
}

char *nv_images_dir(void) {
    char *r = nv_path_join(nv_home(), "images");
    return r;
}
char *nv_vms_dir(void) { return nv_path_join(nv_home(), "vms"); }
char *nv_image_dir(const char *name) {
    char *base = nv_images_dir();
    char *r = nv_path_join(base, name);
    free(base);
    return r;
}
char *nv_vm_dir(const char *name) {
    char *base = nv_vms_dir();
    char *r = nv_path_join(base, name);
    free(base);
    return r;
}

char *nv_firecracker_path(void) {
    const char *env = getenv("NANOVM_FIRECRACKER");
    if (env && *env) return nv_xstrdup(env);
    const char *path = getenv("PATH");
    if (path) {
        char *copy = nv_xstrdup(path);
        char *save = NULL;
        for (char *tok = strtok_r(copy, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
            const char *dir = *tok ? tok : ".";
            char *cand = nv_path_join(dir, "firecracker");
            if (access(cand, X_OK) == 0) { free(copy); return cand; }
            free(cand);
        }
        free(copy);
    }
    /* Not on PATH (or ~/.local/bin not on PATH): look next to this
     * executable, ./firecracker, and ~/.local/bin/firecracker. */
    {
        char exepath[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
        if (n > 0) {
            exepath[n] = '\0';
            char *slash = strrchr(exepath, '/');
            if (slash) {
                *slash = '\0';
                char *cand = nv_path_join(exepath, "firecracker");
                if (access(cand, X_OK) == 0) return cand;
                free(cand);
            }
        }
    }
    if (access("firecracker", X_OK) == 0) return nv_xstrdup("./firecracker");
    {
        const char *home = getenv("HOME");
        if (home && *home) {
            char *dir = nv_path_join(home, ".local/bin");
            char *cand = nv_path_join(dir, "firecracker");
            free(dir);
            if (access(cand, X_OK) == 0) return cand;
            free(cand);
        }
    }
    return nv_xstrdup("firecracker");
}

int nv_mkdir_p(const char *path) {
    if (!path || !*path) return -1;
    char buf[PATH_MAX];
    snprintf(buf, sizeof(buf), "%s", path);
    size_t len = strlen(buf);
    if (len > 1 && buf[len - 1] == '/') buf[len - 1] = '\0';
    /* 0700: NanoVM state (VM disks, snapshot RAM dumps, logs) is
     * private by default, not world-readable. Pre-existing dirs keep
     * their mode; mkdir only applies to newly created components. */
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(buf, 0700);
            *p = '/';
        }
    }
    if (mkdir(buf, 0700) != 0 && errno != EEXIST) return -1;
    struct stat st;
    return (stat(buf, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}

int nv_exists(const char *path) { struct stat st; return path && stat(path, &st) == 0; }
int nv_is_dir(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
int nv_is_exec(const char *path) { return path && access(path, X_OK) == 0; }

int nv_read_file(const char *path, char **out, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t cap = 8192, len = 0;
    char *buf = nv_xmalloc(cap + 1);
    for (;;) {
        if (len == cap) { cap *= 2; buf = nv_xrealloc(buf, cap + 1); }
        size_t n = fread(buf + len, 1, cap - len, f);
        len += n;
        if (n == 0) break;
    }
    fclose(f);
    buf[len] = '\0';
    *out = buf;
    if (len_out) *len_out = len;
    return 0;
}

int nv_write_file(const char *path, const char *data) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    size_t n = strlen(data);
    int ok = (fwrite(data, 1, n, f) == n);
    if (fflush(f) != 0) ok = 0;
    /* Durability: a VM's vm.conf must survive a host power loss, or the
     * (permanent) VM would be unstartable afterwards. Best effort. */
    if (ok && fsync(fileno(f)) != 0 && errno != EINVAL) ok = 0;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

int nv_fsync_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return -1;
    int rc = fsync(fd);
    close(fd);
    return rc;
}

int nv_copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    struct stat st;
    if (fstat(in, &st) != 0) { close(in); return -1; }
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0) { close(in); return -1; }
#ifdef __linux__
#ifdef FICLONE
    /* Try a reflink clone first (near-instant on btrfs/xfs). */
    if (ioctl(out, FICLONE, in) == 0) {
        fchmod(out, 0600);
        (void)fsync(out); /* a copied VM disk must survive power loss */
        close(in); close(out);
        return 0;
    }
#endif
    /* copy_file_range may or may not be a reflink depending on fs. */
    {
        off_t total = st.st_size;
        off_t done_off = 0;
        int ok = 1;
        while (done_off < total) {
            ssize_t n = copy_file_range(in, NULL, out, NULL, (size_t)(total - done_off), 0);
            if (n <= 0) { ok = 0; break; }
            done_off += n;
        }
        if (ok && total == 0) ok = 1;
        if (ok) { fchmod(out, 0600); (void)fsync(out); close(in); close(out); return 0; }
        /* Fall through to manual copy from the start. */
        if (lseek(in, 0, SEEK_SET) < 0 || ftruncate(out, 0) < 0) { /* best effort */ }
        if (lseek(out, 0, SEEK_SET) < 0) { close(in); close(out); return -1; }
    }
#endif
    char buf[65536];
    ssize_t n;
    int ok = 1;
    while ((n = read(in, buf, sizeof(buf))) > 0) {
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out, buf + off, (size_t)(n - off));
            if (w <= 0) { ok = 0; break; }
            off += w;
        }
        if (!ok) break;
    }
    if (n < 0) ok = 0;
    fchmod(out, 0600);
    if (ok) (void)fsync(out);
    close(in);
    if (close(out) != 0) ok = 0;
    if (!ok) unlink(dst);
    return ok ? 0 : -1;
}

static int skip_name(const char *name) {
    static const char *const skip[] = {
        "fc.sock", "fc.pid", "proxy.pid", "serial.log", "fc.log",
        "secrets.conf", "proxy.conf", NULL
    };
    for (int i = 0; skip[i]; i++)
        if (strcmp(name, skip[i]) == 0) return 1;
    return 0;
}

int nv_copy_tree(const char *src, const char *dst) {
    if (nv_mkdir_p(dst) != 0) return -1;
    DIR *d = opendir(src);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        if (skip_name(e->d_name)) continue;
        char *s = nv_path_join(src, e->d_name);
        char *t = nv_path_join(dst, e->d_name);
        struct stat st;
        if (stat(s, &st) != 0) { free(s); free(t); continue; }
        if (S_ISDIR(st.st_mode)) {
            if (nv_copy_tree(s, t) != 0) rc = -1;
        } else if (S_ISREG(st.st_mode)) {
            if (nv_copy_file(s, t) != 0) rc = -1;
            if ((st.st_mode & 0111) && strncmp(e->d_name, "vmlinux", 7) == 0) chmod(t, 0600);
        }
        free(s); free(t);
    }
    closedir(d);
    return rc;
}

int nv_remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char *p = nv_path_join(path, e->d_name);
        if (nv_remove_tree(p) != 0) rc = -1;
        free(p);
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

int nv_wipe_file(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0; /* already gone */
    if (!S_ISREG(st.st_mode)) return unlink(path); /* socket/fifo/symlink/dir handled by caller */
    int fd = open(path, O_WRONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    static const char zeros[65536];
    off_t size = st.st_size;
    int rc = 0;
    /* Overwrite allocated extents only (SEEK_DATA/SEEK_HOLE), so sparse
     * rootfs holes stay holes. Falls back to a full overwrite. */
    off_t pos = 0;
    int use_extents = 1;
    while (pos < size) {
        off_t data = lseek(fd, pos, SEEK_DATA);
        if (data < 0) {
            if (errno == ENXIO) break; /* rest is a hole: nothing allocated */
            use_extents = 0;
            break;
        }
        off_t hole = lseek(fd, data, SEEK_HOLE);
        if (hole < 0) { use_extents = 0; break; }
        if (lseek(fd, data, SEEK_SET) < 0) { rc = -1; break; }
        off_t left = hole - data;
        while (left > 0 && rc == 0) {
            size_t want = left > (off_t)sizeof(zeros) ? sizeof(zeros) : (size_t)left;
            ssize_t w = write(fd, zeros, want);
            if (w <= 0) { rc = -1; break; }
            left -= w;
        }
        if (rc != 0) break;
        pos = hole;
    }
    if (rc == 0 && !use_extents) {
        if (lseek(fd, 0, SEEK_SET) < 0) rc = -1;
        off_t left = size;
        while (left > 0 && rc == 0) {
            size_t want = left > (off_t)sizeof(zeros) ? sizeof(zeros) : (size_t)left;
            ssize_t w = write(fd, zeros, want);
            if (w <= 0) { rc = -1; break; }
            left -= w;
        }
    }
    if (rc == 0 && fsync(fd) != 0 && errno != EINVAL) rc = -1;
    close(fd);
    if (unlink(path) != 0 && rc == 0) rc = -1;
    return rc;
}

static int wipe_tree_inner(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return 0;
    if (!S_ISDIR(st.st_mode)) return nv_wipe_file(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    int rc = 0;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        char *p = nv_path_join(path, e->d_name);
        if (wipe_tree_inner(p) != 0) rc = -1;
        free(p);
    }
    closedir(d);
    if (rmdir(path) != 0) rc = -1;
    return rc;
}

int nv_wipe_tree(const char *path) {
    if (!path || !*path || strcmp(path, "/") == 0) return -1;
    int rc = wipe_tree_inner(path);
    /* Make the removal itself durable. */
    char *copy = nv_xstrdup(path);
    char *slash = strrchr(copy, '/');
    const char *parent = ".";
    if (slash && slash != copy) { *slash = '\0'; parent = copy; }
    else if (slash == copy) parent = "/";
    (void)nv_fsync_dir(parent);
    free(copy);
    return rc;
}

int nv_pid_alive(pid_t pid) {
    if (pid <= 0) return 0;
    if (kill(pid, 0) == 0) return 1;
    return errno == EPERM;
}

int nv_pid_cmdline_has(pid_t pid, const char *needle_a, const char *needle_b) {
    if (pid <= 0) return 0;
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
    char *data = NULL;
    size_t len = 0;
    if (nv_read_file(path, &data, &len) != 0) return 0;
    for (size_t i = 0; i < len; i++)
        if (data[i] == '\0') data[i] = ' ';
    int ok = 1;
    if (needle_a && !strstr(data, needle_a)) ok = 0;
    if (needle_b && !strstr(data, needle_b)) ok = 0;
    free(data);
    return ok;
}

int nv_valid_name(const char *s) {
    if (!s || !*s) return 0;
    size_t n = strlen(s);
    if (n > 64) return 0;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

char *nv_trim(char *s) {
    if (!s) return s;
    while (*s && isspace((unsigned char)*s)) s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

void nv_lower(char *s) {
    for (; s && *s; s++) *s = (char)tolower((unsigned char)*s);
}

long long nv_file_size(const char *path) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return -1;
    return (long long)st.st_size;
}

const char *nv_now_iso(char *buf, size_t bufsz) {
    time_t t = time(NULL);
    struct tm tmv;
    localtime_r(&t, &tmv);
    strftime(buf, bufsz, "%Y-%m-%dT%H:%M:%S", &tmv);
    return buf;
}
