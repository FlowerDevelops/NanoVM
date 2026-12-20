#define _GNU_SOURCE 1
#include "preset.h"
#include "agents.h"
#include "util.h"
#include "vm.h" /* nv_vm_detach_from_image / nv_vm_list_names (preset rm) */

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void set_str(char *dst, size_t cap, const char *src) {
    snprintf(dst, cap, "%s", src ? src : "");
}

void nv_config_defaults(NvConfig *c) {
    memset(c, 0, sizeof(*c));
    set_str(c->arch, sizeof(c->arch), "x86_64");
    set_str(c->kernel, sizeof(c->kernel), "vmlinux");
    set_str(c->rootfs, sizeof(c->rootfs), "rootfs.ext4");
    c->vcpu = 1;
    c->memory_mb = 512;
    set_str(c->cmdline, sizeof(c->cmdline),
            "console=ttyS0 reboot=k panic=1 pci=off root=/dev/vda ro init=/sbin/init");
    set_str(c->net, sizeof(c->net), "none");
    c->proxy_port = 3128;
    c->ssh_port = 22;
}

static void apply_kv(NvConfig *c, char *key, char *val) {
    key = nv_trim(key);
    val = nv_trim(val);
    if (!*key) return;
    if (strcmp(key, "name") == 0) set_str(c->name, sizeof(c->name), val);
    else if (strcmp(key, "image") == 0) set_str(c->image, sizeof(c->image), val);
    else if (strcmp(key, "created") == 0) set_str(c->created, sizeof(c->created), val);
    else if (strcmp(key, "description") == 0) set_str(c->description, sizeof(c->description), val);
    else if (strcmp(key, "arch") == 0) set_str(c->arch, sizeof(c->arch), val);
    else if (strcmp(key, "kernel") == 0) set_str(c->kernel, sizeof(c->kernel), val);
    else if (strcmp(key, "initrd") == 0) set_str(c->initrd, sizeof(c->initrd), val);
    else if (strcmp(key, "rootfs") == 0) set_str(c->rootfs, sizeof(c->rootfs), val);
    else if (strcmp(key, "vcpu") == 0) c->vcpu = atoi(val);
    else if (strcmp(key, "memory_mb") == 0) c->memory_mb = atoi(val);
    else if (strcmp(key, "cmdline") == 0) set_str(c->cmdline, sizeof(c->cmdline), val);
    else if (strcmp(key, "net") == 0) set_str(c->net, sizeof(c->net), val);
    else if (strcmp(key, "tap") == 0) set_str(c->tap, sizeof(c->tap), val);
    else if (strcmp(key, "host_ip") == 0) set_str(c->host_ip, sizeof(c->host_ip), val);
    else if (strcmp(key, "guest_ip") == 0) set_str(c->guest_ip, sizeof(c->guest_ip), val);
    else if (strcmp(key, "proxy_port") == 0) c->proxy_port = atoi(val);
    else if (strcmp(key, "ssh_port") == 0) c->ssh_port = atoi(val);
    else if (strcmp(key, "ssh_user") == 0) set_str(c->ssh_user, sizeof(c->ssh_user), val);
    else if (strcmp(key, "agent") == 0) set_str(c->agent, sizeof(c->agent), val);
}

int nv_config_parse_file(const char *path, NvConfig *c) {
    nv_config_defaults(c);
    char *data = NULL;
    if (nv_read_file(path, &data, NULL) != 0) return -1;
    char *save = NULL;
    for (char *line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *t = nv_trim(line);
        if (!*t || *t == '#') continue;
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = '\0';
        apply_kv(c, t, eq + 1);
    }
    free(data);
    return 0;
}

int nv_config_write_file(const char *path, const NvConfig *c) {
    char buf[4096];
    snprintf(buf, sizeof(buf),
             "# NanoVM config (preset.conf / vm.conf) — key=value, '#' comments\n"
             "name=%s\n"
             "image=%s\n"
             "created=%s\n"
             "description=%s\n"
             "arch=%s\n"
             "kernel=%s\n"
             "initrd=%s\n"
             "rootfs=%s\n"
             "vcpu=%d\n"
             "memory_mb=%d\n"
             "cmdline=%s\n"
             "net=%s\n"
             "tap=%s\n"
             "host_ip=%s\n"
             "guest_ip=%s\n"
             "proxy_port=%d\n"
             "ssh_port=%d\n"
             "ssh_user=%s\n"
             "agent=%s\n",
             c->name, c->image, c->created, c->description, c->arch,
             c->kernel, c->initrd, c->rootfs, c->vcpu, c->memory_mb,
             c->cmdline, c->net, c->tap, c->host_ip, c->guest_ip,
             c->proxy_port, c->ssh_port, c->ssh_user, c->agent);
    return nv_write_file(path, buf);
}

void nv_config_resolve(const char *bundle_dir, const char *field, char *out, size_t outsz) {
    if (!field || !*field) { snprintf(out, outsz, "%s", ""); return; }
    if (field[0] == '/') { snprintf(out, outsz, "%s", field); return; }
    if (!bundle_dir || !*bundle_dir) { snprintf(out, outsz, "%s", field); return; }
    snprintf(out, outsz, "%s/%s", bundle_dir, field);
}

/* tap/host_ip/guest_ip/ssh_user end up as argv to sudo ip / ssh on the
 * host, so a crafted preset must not be able to smuggle options
 * (leading '-') or arbitrary strings into them. */
static int valid_tap_name(const char *s) {
    size_t n = strlen(s);
    if (n == 0 || n > 15 || s[0] == '-' || s[0] == '.') return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char ch = (unsigned char)s[i];
        if (!(isalnum(ch) || ch == '_' || ch == '.' || ch == '-')) return 0;
    }
    return 1;
}

static int valid_ip_literal(const char *s) {
    if (!s || !*s || s[0] == '-') return 0;
    if (strchr(s, ':')) { /* IPv6-ish [addr][/prefix][%zone] */
        for (const char *p = s; *p; p++) {
            unsigned char ch = (unsigned char)*p;
            if (!(isxdigit(ch) || ch == ':' || ch == '.' || ch == '/' || ch == '%')) return 0;
        }
        return 1;
    }
    /* IPv4 dotted quad, optional /prefix (0..32). */
    char buf[64];
    if (strlen(s) >= sizeof(buf)) return 0;
    snprintf(buf, sizeof(buf), "%s", s);
    char *slash = strchr(buf, '/');
    if (slash) {
        char *pstr = slash + 1;
        *slash = '\0';
        char *end = NULL;
        long pfx = strtol(pstr, &end, 10);
        if (end == pstr || *end || pfx < 0 || pfx > 32) return 0;
    }
    int parts = 0;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ".", &save); tok; tok = strtok_r(NULL, ".", &save)) {
        char *end = NULL;
        long v = strtol(tok, &end, 10);
        if (end == tok || *end || v < 0 || v > 255) return 0;
        parts++;
    }
    return parts == 4;
}

static int valid_ssh_user(const char *s) {
    if (!s || !*s) return 0;
    unsigned char first = (unsigned char)s[0];
    if (!(isalpha(first) || first == '_')) return 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (!(isalnum(*p) || *p == '_' || *p == '-')) return 0;
    return 1;
}

int nv_config_validate(const NvConfig *c, const char *bundle_dir, int require_files,
                       char *err, size_t errsz, int *warnings) {
    int w = 0;
    if (warnings) *warnings = 0;
    if (!nv_valid_name(c->name)) {
        snprintf(err, errsz, "invalid or missing name '%s' (letters, digits, . _ - only)", c->name);
        return -1;
    }
    if (c->vcpu < 1 || c->vcpu > 64) { snprintf(err, errsz, "vcpu must be 1..64"); return -1; }
    if (c->memory_mb < 64 || c->memory_mb > 1048576) {
        snprintf(err, errsz, "memory_mb must be 64..1048576"); return -1;
    }
    if (c->memory_mb < 128) {
        fprintf(stderr, "nanovm: warning: memory_mb=%d is very small for most guests\n", c->memory_mb);
        w++;
    }
    if (strcmp(c->net, "none") != 0 && strcmp(c->net, "proxy") != 0 &&
        strcmp(c->net, "tap") != 0 && strcmp(c->net, "vsock") != 0) {
        snprintf(err, errsz, "net must be none|proxy|tap|vsock, got '%s'", c->net); return -1;
    }
    if (strcmp(c->net, "vsock") == 0 && (c->proxy_port <= 0 || c->proxy_port > 65535)) {
        snprintf(err, errsz, "net=vsock requires a valid proxy_port"); return -1;
    }
    if (strcmp(c->net, "proxy") == 0 && !*c->tap) {
        snprintf(err, errsz, "net=proxy requires tap= (host side of host<->guest link)"); return -1;
    }
    if (strcmp(c->net, "tap") == 0 && !*c->tap) {
        snprintf(err, errsz, "net=tap requires tap= (host side of host<->guest link)"); return -1;
    }
    if (*c->tap && !valid_tap_name(c->tap)) {
        snprintf(err, errsz, "invalid tap= '%s' (interface name: letters/digits/_ . - , max 15 chars, no leading '-')", c->tap);
        return -1;
    }
    if (*c->host_ip && !valid_ip_literal(c->host_ip)) {
        snprintf(err, errsz, "invalid host_ip= '%s' (expected an IP literal, optionally CIDR like 172.31.0.1/24)", c->host_ip);
        return -1;
    }
    if (*c->guest_ip && !valid_ip_literal(c->guest_ip)) {
        snprintf(err, errsz, "invalid guest_ip= '%s' (expected an IP literal, optionally CIDR)", c->guest_ip);
        return -1;
    }
    if (*c->ssh_user && !valid_ssh_user(c->ssh_user)) {
        snprintf(err, errsz, "invalid ssh_user= '%s'", c->ssh_user);
        return -1;
    }
    if (*c->agent && !nv_agent_list_valid(c->agent)) {
        snprintf(err, errsz, "invalid agent= '%s' (known: claude-code, codex, opencode, gemini, copilot; comma-separated)",
                 c->agent);
        return -1;
    }
    if (require_files) {
        char p[1024];
        nv_config_resolve(bundle_dir, c->kernel, p, sizeof(p));
        if (!nv_exists(p)) { snprintf(err, errsz, "kernel file not found: %s", p); return -1; }
        nv_config_resolve(bundle_dir, c->rootfs, p, sizeof(p));
        if (!nv_exists(p)) { snprintf(err, errsz, "rootfs file not found: %s", p); return -1; }
        if (*c->initrd) {
            nv_config_resolve(bundle_dir, c->initrd, p, sizeof(p));
            if (!nv_exists(p)) { snprintf(err, errsz, "initrd file not found: %s", p); return -1; }
        }
        if (nv_file_size(p) == 0 && !*c->initrd) {
            /* rootfs checked above was initrd if set; ignore */
        }
    }
    if (warnings) *warnings = w;
    return 0;
}

static const char *base_name_of(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

int nv_preset_init(const char *folder, const char *name) {
    NvConfig c;
    nv_config_defaults(&c);
    char nm[65] = "";
    if (name && *name) snprintf(nm, sizeof(nm), "%s", name);
    else snprintf(nm, sizeof(nm), "%s", base_name_of(folder));
    snprintf(c.name, sizeof(c.name), "%s", nm);
    snprintf(c.description, sizeof(c.description), "My own NanoVM preset (edit me)");
    char err[256];
    if (nv_config_validate(&c, NULL, 0, err, sizeof(err), NULL) != 0) {
        fprintf(stderr, "nanovm: %s\n", err);
        return 1;
    }
    if (nv_mkdir_p(folder) != 0) {
        fprintf(stderr, "nanovm: cannot create folder %s\n", folder);
        return 1;
    }
    char *conf = nv_path_join(folder, "preset.conf");
    /* Don't clobber an existing preset. */
    if (nv_exists(conf)) {
        fprintf(stderr, "nanovm: %s already exists, refusing to overwrite\n", conf);
        free(conf);
        return 1;
    }
    if (nv_config_write_file(conf, &c) != 0) {
        fprintf(stderr, "nanovm: cannot write %s\n", conf);
        free(conf);
        return 1;
    }
    free(conf);
    char *readme = nv_path_join(folder, "README-NANOVM.txt");
    nv_write_file(readme,
        "Make it yours:\n"
        "  1. Put a Firecracker-compatible kernel at ./vmlinux\n"
        "     (CONFIG_SERIAL_8250_CONSOLE=y, virtio PCI/blk/console enabled)\n"
        "  2. Put your root filesystem disk image at ./rootfs.ext4\n"
        "     (ext4 with /sbin/init, root device /dev/vda)\n"
        "  3. Optional: initrd= file, edit vcpu/memory_mb/cmdline in preset.conf\n"
        "  4. nanovm import <this-folder>\n"
        "  5. nanovm run --name demo <preset-name>\n"
        "See presets/ examples and scripts/make-ubuntu-fc.sh (verified bootable pair)\n"
        "in the NanoVM repo. Note: the kernel must be an ELF vmlinux with\n"
        "ext4+virtio built in, and the rootfs needs a real /sbin/init.\n");
    free(readme);
    printf("Preset scaffold created in %s\n", folder);
    printf("Next: add vmlinux + rootfs.ext4 there, then: nanovm import %s\n", folder);
    return 0;
}

/* Copy one referenced file (relative to srcdir, or absolute) into dst bundle. */
static int copy_ref(const char *srcdir, const char *field, const char *destdir,
                    char *new_field, size_t newsz, int allow_missing) {
    if (!field || !*field) { new_field[0] = '\0'; return 0; }
    char src[1024];
    nv_config_resolve(srcdir, field, src, sizeof(src));
    if (!nv_exists(src)) {
        if (allow_missing) {
            fprintf(stderr, "nanovm: warning: referenced file missing (skipped): %s\n", src);
            snprintf(new_field, newsz, "%s", field);
            return 0;
        }
        fprintf(stderr, "nanovm: referenced file not found: %s\n", src);
        return -1;
    }
    /* Security: the destination is ALWAYS destdir/<basename>. A field
     * like rootfs=../../../.bashrc previously wrote the copy outside
     * the image store, and an absolute field could vacuum any readable
     * host file into the image. Relative-with-.. and absolute fields
     * in an imported preset.conf are rejected outright. */
    if (field[0] == '/' || strcmp(field, "..") == 0 ||
        strncmp(field, "../", 3) == 0 || strstr(field, "/../") != NULL ||
        (strlen(field) >= 3 && strcmp(field + strlen(field) - 3, "/..") == 0)) {
        fprintf(stderr,
                "nanovm: preset.conf references '%s' outside its own folder; refusing to import.\n"
                "kernel=/initrd=/rootfs= must be plain relative paths inside the preset folder.\n", field);
        return -1;
    }
    const char *base = base_name_of(field);
    char dst[1024];
    snprintf(new_field, newsz, "%s", base);
    snprintf(dst, sizeof(dst), "%s/%s", destdir, base);
    if (nv_copy_file(src, dst) != 0) {
        fprintf(stderr, "nanovm: failed to copy %s -> %s\n", src, dst);
        return -1;
    }
    return 0;
}

int nv_preset_import(const char *srcdir, const char *name_override, int allow_missing) {
    char confpath[1024];
    snprintf(confpath, sizeof(confpath), "%s/preset.conf", srcdir);
    /* Also accept being handed the preset.conf path directly. */
    const char *use_dir = srcdir;
    char dirbuf[1024] = "";
    size_t sl = strlen(srcdir);
    if (sl > 12 && strcmp(srcdir + sl - 12, "/preset.conf") == 0) {
        snprintf(confpath, sizeof(confpath), "%s", srcdir);
        snprintf(dirbuf, sizeof(dirbuf), "%.*s", (int)(sl - 12), srcdir);
        use_dir = dirbuf;
    }
    NvConfig c;
    if (nv_config_parse_file(confpath, &c) != 0) {
        fprintf(stderr, "nanovm: no preset.conf in '%s' (use `nanovm preset init <folder>` to scaffold one)\n", srcdir);
        return 1;
    }
    if (name_override && *name_override) snprintf(c.name, sizeof(c.name), "%s", name_override);
    if (!*c.name) snprintf(c.name, sizeof(c.name), "%s", base_name_of(use_dir));

    char err[512];
    if (nv_config_validate(&c, use_dir, 0, err, sizeof(err), NULL) != 0) {
        fprintf(stderr, "nanovm: %s\n", err);
        return 1;
    }
    char *destdir = nv_image_dir(c.name);
    if (nv_exists(destdir)) {
        fprintf(stderr, "nanovm: image '%s' already exists at %s (rm it first: nanovm preset rm %s)\n",
                c.name, destdir, c.name);
        free(destdir);
        return 1;
    }
    if (nv_mkdir_p(destdir) != 0) { free(destdir); return 1; }

    char nk[512] = "", ni[512] = "", nr[512] = "";
    int fail = 0;
    if (copy_ref(use_dir, c.kernel, destdir, nk, sizeof(nk), allow_missing) != 0) fail = 1;
    if (!fail && copy_ref(use_dir, c.initrd, destdir, ni, sizeof(ni), allow_missing) != 0) fail = 1;
    if (!fail && copy_ref(use_dir, c.rootfs, destdir, nr, sizeof(nr), allow_missing) != 0) fail = 1;
    if (fail) {
        nv_remove_tree(destdir);
        free(destdir);
        return 1;
    }
    snprintf(c.kernel, sizeof(c.kernel), "%s", nk);
    snprintf(c.initrd, sizeof(c.initrd), "%s", ni);
    snprintf(c.rootfs, sizeof(c.rootfs), "%s", nr);
    if (!*c.created) { char now[40]; nv_now_iso(now, sizeof(now)); snprintf(c.created, sizeof(c.created), "%s", now); }

    /* Copy any other small text files (README etc.), skipping secrets/runtime. */
    DIR *d = opendir(use_dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            const char *n = e->d_name;
            if (!strcmp(n, ".") || !strcmp(n, "..") || !strcmp(n, "preset.conf")) continue;
            if (!strcmp(n, "secrets.conf") || !strcmp(n, "proxy.conf")) continue;
            char *s = nv_path_join(use_dir, n);
            char *t = nv_path_join(destdir, n);
            struct stat lst;
            /* lstat: a symlinked extra file (e.g. -> ~/.ssh/id_rsa) is
             * skipped, never followed into the image. */
            if (lstat(s, &lst) == 0 && S_ISREG(lst.st_mode)) {
                /* Skip files already copied as kernel/initrd/rootfs. */
                const char *b = base_name_of(n);
                int already = (!strcmp(b, base_name_of(nk)) && *nk) ||
                              (!strcmp(b, base_name_of(nr)) && *nr) ||
                              (*ni && !strcmp(b, base_name_of(ni)));
                if (!already) nv_copy_file(s, t);
            }
            free(s); free(t);
        }
        closedir(d);
    }

    char *destconf = nv_path_join(destdir, "preset.conf");
    int rc = nv_config_write_file(destconf, &c);
    free(destconf);
    if (rc != 0) { nv_remove_tree(destdir); free(destdir); return 1; }
    printf("Imported image '%s' -> %s\n", c.name, destdir);
    printf("Run it with: nanovm run --name myvm %s\n", c.name);
    free(destdir);
    return 0;
}

int nv_preset_export(const char *name, const char *destdir) {
    if (!nv_valid_name(name)) { fprintf(stderr, "nanovm: invalid name '%s'\n", name); return 1; }
    char *src = nv_image_dir(name);
    if (!nv_is_dir(src)) {
        fprintf(stderr, "nanovm: no such image '%s'\n", name);
        free(src);
        return 1;
    }
    if (nv_copy_tree(src, destdir) != 0) {
        fprintf(stderr, "nanovm: export failed\n");
        free(src);
        return 1;
    }
    printf("Exported image '%s' -> %s\n", name, destdir);
    printf("Share that folder: others run `nanovm import %s`\n", destdir);
    free(src);
    return 0;
}

int nv_preset_list_names(char ***names_out) {
    *names_out = NULL;
    char *dir = nv_images_dir();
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
    *names_out = names;
    return (int)n;
}

int nv_preset_remove(const char *name, int wipe) {
    if (!nv_valid_name(name)) { fprintf(stderr, "nanovm: invalid name '%s'\n", name); return 1; }
    char *dir = nv_image_dir(name);
    if (!nv_is_dir(dir)) {
        fprintf(stderr, "nanovm: no such image '%s'\n", name);
        free(dir);
        return 1;
    }
    /* Permanence: VMs created from this image must keep working after
     * it is gone. Localize their kernel/initrd copies first (older VMs
     * may still reference the image), then tell the user they remain. */
    {
        char **vms = NULL;
        int nv2 = nv_vm_list_names(&vms);
        int using = 0;
        for (int i = 0; i < nv2; i++) {
            NvConfig vc;
            char vdir[1024];
            if (nv_vm_load(vms[i], &vc, vdir, sizeof(vdir)) == 0 &&
                strcmp(vc.image, name) == 0) {
                using++;
                if (nv_vm_detach_from_image(vms[i]) != 0)
                    fprintf(stderr,
                            "nanovm: warning: VM '%s' still references files in image '%s' "
                            "that could not be copied; it may not start after this removal.\n",
                            vms[i], name);
            }
            free(vms[i]);
        }
        free(vms);
        if (using > 0)
            printf("Note: %d VM(s) created from '%s' keep their own disk+kernel copies and remain runnable.\n",
                   using, name);
    }
    int rc = wipe ? nv_wipe_tree(dir) : nv_remove_tree(dir);
    if (rc == 0) printf("%s image '%s'\n", wipe ? "Erased" : "Removed", name);
    else fprintf(stderr, "nanovm: failed to remove %s\n", dir);
    free(dir);
    return rc ? 1 : 0;
}

static int cmp_str(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int nv_preset_list(void) {
    char *dir = nv_images_dir();
    nv_mkdir_p(dir);
    DIR *d = opendir(dir);
    if (!d) { free(dir); printf("No images yet. Make one: nanovm preset init <folder>\n"); return 0; }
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
    if (n == 0) {
        printf("No images yet. Make one:  nanovm preset init <folder>  (then add vmlinux + rootfs.ext4)\n");
        printf("Or import a folder:      nanovm import <folder>\n");
        free(names);
        return 0;
    }
    qsort(names, n, sizeof(*names), cmp_str);
    printf("%-28s %-8s %-12s %-28s %s\n", "NAME", "ARCH", "MEM", "KERNEL/ROOTFS", "DESCRIPTION");
    for (size_t i = 0; i < n; i++) {
        char *idir = nv_image_dir(names[i]);
        char *conf = nv_path_join(idir, "preset.conf");
        NvConfig c;
        if (nv_config_parse_file(conf, &c) == 0) {
            printf("%-28s %-8s %-12d %-28s %s\n", names[i], c.arch, c.memory_mb,
                   c.kernel, c.description);
        } else {
            printf("%-28s (no preset.conf)\n", names[i]);
        }
        free(conf); free(idir); free(names[i]);
    }
    free(names);
    return 0;
}

int nv_preset_show(const char *name) {
    if (!nv_valid_name(name)) { fprintf(stderr, "nanovm: invalid name '%s'\n", name); return 1; }
    char *dir = nv_image_dir(name);
    char *conf = nv_path_join(dir, "preset.conf");
    char *data = NULL;
    if (nv_read_file(conf, &data, NULL) != 0) {
        fprintf(stderr, "nanovm: no such image '%s' (%s missing)\n", name, conf);
        free(conf); free(dir);
        return 1;
    }
    printf("%s", data);
    if (data[0] && data[strlen(data) - 1] != '\n') printf("\n");
    printf("# bundle: %s\n", dir);
    free(data); free(conf); free(dir);
    return 0;
}
