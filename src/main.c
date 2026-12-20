#define _GNU_SOURCE 1
#include "agents.h"
#include "fc.h"
#include "preset.h"
#include "proxy.h"
#include "tui.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define NANOVM_VERSION "0.1.0"

static void usage(FILE *out) {
    fputs(
"NanoVM " NANOVM_VERSION " — Docker-like MicroVMs on Firecracker. Local only.\n"
"\n"
"Usage: nanovm <command> [options]\n"
"\n"
"Images / presets  (a preset is a folder: preset.conf + vmlinux + rootfs.ext4)\n"
"  preset init <folder> [--name NAME]   scaffold your own preset folder\n"
"  preset import <folder> [--allow-missing]\n"
"  preset ls | preset list              list images\n"
"  preset show <name>                   show image preset.conf\n"
"  preset export <name> <folder>        copy an image out to share it\n"
"  preset rm <name> [--wipe]  (alias: rmi)  delete an image (--wipe = secure-erase its files)\n"
"  images                               alias for `preset ls`\n"
"  import <folder>                      alias for `preset import`\n"
"  pull <name>                          FUTURE: download other's presets (your API later).\n"
"                                       For now: `nanovm import <folder-that-you-downloaded>`\n"
"\n"
"VMs  (Docker words, MicroVM meaning)\n"
"  run [--name NAME] [--cpus N] [--memory MB] [--net none|proxy|tap|vsock] [--tap IF]\n"
"      [--agent claude-code,codex,...] [--dry-run] [-d|--detach] [-i|--interactive] <image>\n"
"                                       create + start. Default: detached (interactive on a terminal).\n"
"                                       -i attaches a writable serial console (Ctrl-C stops).\n"
"                                       <image> may also be an agent name (claude, codex, ...):\n"
"                                       shorthand for ubuntu-fc (or your only image) + that --agent.\n"
"  create [--name NAME] ... <image>     create without starting (prints the name)\n"
"  start [-i] <vm> | stop <vm> | restart <vm> | kill <vm>\n"
"  ps [-a|--all] [-q|--format table|json]   list VMs (running only, or all with -a)\n"
"  rm [-f|--force] [--wipe] <vm>        delete a VM + its disk copy (--wipe = overwrite-then-delete)\n"
"  wipe [-f] <vm> | wipe --vms | wipe --all [--yes]\n"
"                                       secure-erase a VM / all VMs / ALL NanoVM data\n"
"                                       (disks, snapshots, logs, images, proxy secrets)\n"
"  uninstall [--purge] [--yes]          stop VMs+proxy, remove installed binaries next to\n"
"                                       this executable; --purge also erases all data.\n"
"                                       (Repo build: `make uninstall` / scripts/uninstall.sh.)\n"
"  clone <vm> <new-name>                copy a stopped VM (disk included)\n"
"  inspect <vm|image>                   show config + state\n"
"  logs [-f|--follow] [--tail N] <vm>   serial log (last N lines with --tail)\n"
"  console <vm>                         follow serial log of a running VM (READ-ONLY; q leaves)\n"
"  ssh <vm> [-- <cmd>...]               ssh to guest_ip (needs net + guest_ip in preset);\n"
"                                       with --, run <cmd> in the guest and return its exit code\n"
"  exec <vm> [--] <command> [args...]   run a command in a running vsock VM (Docker-style;\n"
"                                       stdin/out streamed, guest exit code propagated)\n"
"  share push <vm> <local-or-dir> <guest-dir>\n"
"  share pull <vm> <guest-path> <local-or-dir>\n"
"  share ls <vm> [guest-dir]            on-demand file sharing (vsock VMs only;\n"
"                                       nothing is shared by default)\n"
"  agent set <vm> <agents> | agent show <vm>\n"
"                                       per-VM agent presets (comma list, e.g. claude-code,codex;\n"
"                                       set needs the VM stopped, rewrites its guest env in place;\n"
"                                       empty list via agent set <vm> \"\" clears)\n"
"  snapshot create <vm> <snap>          Firecracker full snapshot (VM must be running)\n"
"  snapshot ls <vm> | snapshot rm <vm> <snap>   (rm secure-erases the RAM dump)\n"
"  snapshot restore <vm> <snap>         in-place restore, VM RESUMES (VM must be stopped)\n"
"  snapshot fork <vm> <snap> <new-vm>   fresh stopped VM from the snapshot-time disk\n"
"\n"
"Proxy  (Internet <- Proxy [real tokens] <- MicroVM [fake tokens])\n"
"  proxy                                run proxy in foreground (config: ~/.config/nanovm/)\n"
"  proxy start|stop|restart|status|test <host>  manage daemon / check allowlist verdict\n"
"  proxy preset ls|apply <name>         agent presets (claude-code, codex, opencode,\n"
"                                       gemini, copilot, dev): merge allowlist rules +\n"
"                                       fake->real secret placeholders into proxy config\n"
"  net up <vm> [--nat]                  create tap + host/guest IPs (sudo ip)\n"
"  net down <vm>                        remove that setup\n"
"\n"
"Other\n"
"  tui                                  raw-terminal dashboard (j/k/s/x/c/p/q)\n"
"  doctor                               check firecracker, /dev/kvm, tun, dirs, perms\n"
"  completion bash                      print a bash completion script\n"
"  --version | -v | version\n"
"  --help | -h | help [command]\n"
"\n"
"Storage (local only, no daemon, no cloud):\n"
"  $NANOVM_HOME (default ~/.local/share/nanovm): images/, vms/, proxy.pid/log\n"
"  Config: $NANOVM_CONFIG (default ~/.config/nanovm): proxy.conf, secrets.conf (0600!)\n"
"  Firecracker: $NANOVM_FIRECRACKER or `firecracker` on PATH. See README.md.\n"
"  Permanence: a VM's disk+kernel+config live in vms/<name>/ until you\n"
"  `rm`/`wipe` it — stop, restart and host reboots never delete a VM\n"
"  (after a reboot it is simply stopped; `nanovm start <vm>` resumes it).\n", out);
}

static int arg_is(const char *a, const char *b) { return a && b && strcmp(a, b) == 0; }

static const char *find_flag_value(int argc, char **argv, const char *flag) {
    for (int i = 0; i + 1 < argc; i++)
        if (arg_is(argv[i], flag)) return argv[i + 1];
    return NULL;
}
static int has_flag(int argc, char **argv, const char *a, const char *b) {
    for (int i = 0; i < argc; i++)
        if (arg_is(argv[i], a) || (b && arg_is(argv[i], b))) return 1;
    return 0;
}
/* First positional (non-flag) argument after index `from`, skipping flag
 * values for known value-flags. */
static const char *first_positional(int argc, char **argv, int from) {
    for (int i = from; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] != '\0') {
            if (strcmp(a, "--name") == 0 || strcmp(a, "--cpus") == 0 ||
                strcmp(a, "--memory") == 0 || strcmp(a, "--net") == 0 ||
                strcmp(a, "--format") == 0 || strcmp(a, "--tail") == 0 ||
                strcmp(a, "--agent") == 0 ||
                strcmp(a, "--tap") == 0 || strncmp(a, "--memory=", 9) == 0 ||
                strncmp(a, "--cpus=", 7) == 0 || strncmp(a, "--name=", 7) == 0 ||
                strncmp(a, "--net=", 6) == 0 || strncmp(a, "--tap=", 6) == 0) {
                if (!strchr(a, '=')) i++;
            }
            continue;
        }
        return a;
    }
    return NULL;
}
/* Positional AFTER the first one: single-operand commands use this to
 * reject `stop a b` instead of silently acting only on `a` (Docker
 * power users script multi-operand forms; failing loudly beats
 * half-doing the command). */
static const char *second_positional(int argc, char **argv, int from) {
    const char *first = first_positional(argc, argv, from);
    if (!first) return NULL;
    int idx = from;
    while (idx < argc && argv[idx] != first) idx++;
    return first_positional(argc, argv, idx + 1);
}

static int reject_extra(const char *cmd, const char *extra) {
    if (!extra) return 0;
    fprintf(stderr, "nanovm: %s: unexpected argument '%s' (this command takes a single <vm>)\n",
            cmd, extra);
    return 1;
}

static void flag_value(int argc, char **argv, const char *flag, char *out, size_t outsz) {
    /* --flag value */
    const char *v = find_flag_value(argc, argv, flag);
    if (v) { snprintf(out, outsz, "%s", v); return; }
    /* --flag=value */
    char prefix[128];
    snprintf(prefix, sizeof(prefix), "%s=", flag);
    size_t pl = strlen(prefix);
    for (int i = 0; i < argc; i++)
        if (strncmp(argv[i], prefix, pl) == 0) { snprintf(out, outsz, "%s", argv[i] + pl); return; }
    out[0] = '\0';
}

static int agent_found(const char *fname) {
    char exepath[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
    if (n > 0) {
        exepath[n] = '\0';
        char *slash = strrchr(exepath, '/');
        if (slash) {
            *slash = '\0';
            char *cand = nv_path_join(exepath, fname);
            int ok = access(cand, X_OK) == 0;
            free(cand);
            if (ok) return 1;
            char *sub = nv_path_join(exepath, "guest");
            cand = nv_path_join(sub, fname);
            free(sub);
            ok = access(cand, X_OK) == 0;
            free(cand);
            if (ok) return 1;
        }
    }
    return access(fname, X_OK) == 0;
}

static int cmd_doctor(void) {
    int failures = 0; /* required checks only: firecracker + /dev/kvm */
    printf("NanoVM %s doctor\n", NANOVM_VERSION);
    struct utsname un;
    if (uname(&un) == 0)
        printf("  host: %s %s %s\n", un.sysname, un.machine, un.release);

    char *fc = nv_firecracker_path();
    int fc_ok = nv_is_exec(fc) || (strchr(fc, '/') == NULL && nv_is_exec(fc));
    /* PATH search already resolved a full path when found. */
    printf("  firecracker: %s [%s]\n", fc, nv_is_exec(fc) ? "OK" : "NOT FOUND");
    if (!nv_is_exec(fc)) {
        failures++;
        printf("    -> scripts/install-firecracker.sh, or put firecracker on PATH, or set NANOVM_FIRECRACKER\n");
    }
    free(fc);
    (void)fc_ok;

    int kvmfd = open("/dev/kvm", O_RDWR);
    printf("  /dev/kvm: %s\n", kvmfd >= 0 ? "OK (read/write)" : strerror(errno));
    if (kvmfd >= 0) close(kvmfd);
    else {
        failures++;
        printf("    -> Firecracker needs KVM: sudo usermod -aG kvm $USER, then log out/in;\n"
               "       also check virtualization is enabled in BIOS/firmware (VT-x/AMD-V)\n");
    }

    printf("  /dev/tun: %s\n", nv_exists("/dev/tun") ? "present" :
           "absent (tap networking unavailable; console-only still works)");

    printf("  NANOVM_HOME=%s [%s]\n", nv_home(), nv_is_dir(nv_home()) ? "exists" : "will be created");
    printf("  config dir=%s\n", nv_config_dir());

    char secpath[1024];
    snprintf(secpath, sizeof(secpath), "%s/secrets.conf", nv_config_dir());
    struct stat st;
    if (stat(secpath, &st) == 0) {
        printf("  secrets.conf: mode %03o %s\n", (unsigned)(st.st_mode & 0777),
               (st.st_mode & 0077) ? "[TOO OPEN — chmod 600 it!]" : "[OK]");
    } else {
        printf("  secrets.conf: absent (proxy runs with no token substitution)\n");
    }
    char proxpath[1024];
    snprintf(proxpath, sizeof(proxpath), "%s/proxy.conf", nv_config_dir());
    printf("  proxy.conf: %s\n", nv_exists(proxpath) ? "present" : "absent (defaults: loopback listen, deny all)");
    {
        char mb[512];
        nv_proxy_mitm_info(mb, sizeof(mb));
        printf("  proxy %s\n", mb);
    }

    char *img = nv_images_dir();
    printf("  images dir: %s\n", img);
    free(img);

    /* Optional-tool checks (warn only: only net=vsock / net=tap|proxy
     * modes need them). */
    {
        int have_debugfs = 0;
        const char *path = getenv("PATH");
        if (path) {
            char *copy = nv_xstrdup(path);
            char *save = NULL;
            for (char *tok = strtok_r(copy, ":", &save); tok && !have_debugfs; tok = strtok_r(NULL, ":", &save)) {
                char *cand = nv_path_join(*tok ? tok : ".", "debugfs");
                have_debugfs = access(cand, X_OK) == 0;
                free(cand);
            }
            free(copy);
        }
        printf("  debugfs: %s %s\n", have_debugfs ? "present" : "NOT FOUND",
               have_debugfs ? "[OK]" : "[needed for net=vsock injection + apt fix: sudo apt install e2fsprogs]");
        printf("  guest nanovm-bridge: %s %s\n", agent_found("nanovm-bridge") ? "found" : "NOT FOUND",
               agent_found("nanovm-bridge") ? "[OK]" : "[needed for net=vsock: run `make` in the repo root, or `make install`]");
        printf("  guest nanovm-share: %s\n", agent_found("nanovm-share") ? "found [OK]" : "NOT FOUND [needed for `share`]");
    }

    /* State inventory: exactly what uninstall/erase would remove. */
    {
        char exepath[PATH_MAX];
        ssize_t n = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
        if (n > 0) {
            exepath[n] = '\0';
            printf("  this executable: %s\n", exepath);
        }
        char **vms = NULL, **imgs = NULL;
        int nvm = nv_vm_list_names(&vms);
        int nimg = nv_preset_list_names(&imgs);
        printf("  stored: %d VM(s), %d image(s)\n", nvm, nimg);
        int broken = 0;
        for (int i = 0; i < nvm; i++) {
            NvConfig vc;
            char vdir[1024], kpath[1024], rpath[1024];
            if (nv_vm_load(vms[i], &vc, vdir, sizeof(vdir)) != 0) continue;
            nv_config_resolve(vdir, vc.kernel, kpath, sizeof(kpath));
            snprintf(rpath, sizeof(rpath), "%s/rootfs.ext4", vdir);
            if (!nv_exists(kpath) || !nv_exists(rpath)) {
                printf("  WARNING: VM '%s' is permanent on disk but %s — it will not start until restored\n",
                       vms[i], !nv_exists(kpath) ? "its kernel file is missing" : "its disk is missing");
                broken++;
            }
            free(vms[i]);
        }
        free(vms);
        for (int i = 0; i < nimg; i++) free(imgs[i]);
        free(imgs);
        (void)broken;
        printf("  uninstall: `make uninstall` (binaries only, data kept) or `nanovm uninstall [--purge]`;\n"
               "  erase a VM's data: `nanovm wipe <vm>`; erase everything: `nanovm wipe --all --yes`\n");
    }

    if (failures) {
        printf("doctor: %d required check(s) FAILED (see above) — exit 1\n", failures);
        return 1;
    }
    printf("doctor: all required checks OK\n");
    return 0;
}

static int run_exec(char *const argv[]) {
    pid_t pid = fork();
    if (pid == 0) {
        execvp(argv[0], argv);
        _exit(127);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int cmd_net(int argc, char **argv) {
    /* argv: net up|down <vm> */
    if (argc < 3 || (strcmp(argv[2], "up") != 0 && strcmp(argv[2], "down") != 0)) {
        fprintf(stderr, "usage: nanovm net up <vm> [--nat] | nanovm net down <vm>\n");
        return 2;
    }
    int up = strcmp(argv[2], "up") == 0;
    const char *vmname = first_positional(argc, argv, 3);
    if (!vmname) { fprintf(stderr, "nanovm net: missing <vm>\n"); return 2; }
    NvConfig c;
    char vmdir[1024];
    if (nv_vm_load(vmname, &c, vmdir, sizeof(vmdir)) != 0) {
        fprintf(stderr, "nanovm net: no such VM '%s'\n", vmname);
        return 1;
    }
    if (!*c.tap || !*c.host_ip) {
        fprintf(stderr, "nanovm net: VM '%s' needs tap= and host_ip= in its config\n"
                        "(edit the source preset, or recreate the VM)\n", vmname);
        return 1;
    }
    {
        /* tap/host_ip are handed to `sudo ip`: re-validate them here so
         * a hand-edited vm.conf cannot smuggle options to ip(8). */
        char verr[512];
        if (nv_config_validate(&c, vmdir, 0, verr, sizeof(verr), NULL) != 0) {
            fprintf(stderr, "nanovm: VM '%s' config: %s\n", vmname, verr);
            return 1;
        }
    }
    /* All commands go through execvp("sudo", "ip", ...) — no shell, so
     * config values cannot inject commands. `ip` must be installed. */
    if (up) {
        char *a1[] = { "sudo", "ip", "tuntap", "add", "dev", c.tap, "mode", "tap", NULL };
        char *a2[] = { "sudo", "ip", "addr", "add", c.host_ip, "dev", c.tap, NULL };
        /* host_ip in preset is like 172.31.0.1/24; `ip addr add` wants that form. */
        char *a3[] = { "sudo", "ip", "link", "set", c.tap, "up", NULL };
        if (run_exec(a1) != 0) { /* device may already exist */ }
        if (run_exec(a2) != 0) fprintf(stderr, "nanovm net: addr add may have failed (already set?)\n");
        if (run_exec(a3) != 0) { fprintf(stderr, "nanovm net: link up failed\n"); return 1; }
        if (has_flag(argc, argv, "--nat", NULL)) {
            fprintf(stderr, "nanovm net: --nat adds iptables MASQUERADE so guests can reach\n"
                            "the internet via the host. Prefer leaving this off and using\n"
                            "the proxy (guests then only talk to the host). Continue? [y/N] ");
            int ch = getchar();
            if (ch == 'y' || ch == 'Y') {
                char *nat[] = { "sudo", "iptables", "-t", "nat", "-A", "POSTROUTING",
                                "-s", "172.31.0.0/24", "-o", "eth0", "-j", "MASQUERADE", NULL };
                run_exec(nat);
            }
        }
        printf("tap '%s' up for '%s' (host %s)\n", c.tap, vmname, c.host_ip);
        if (*c.guest_ip) printf("guest should use: ip %s gw %s\n", c.guest_ip,
                                c.host_ip);
        printf("guest proxy env (inside VM): http_proxy=http://%s http_proxy, https via CONNECT\n",
               c.host_ip);
        return 0;
    }
    char *d1[] = { "sudo", "ip", "link", "set", c.tap, "down", NULL };
    char *d2[] = { "sudo", "ip", "tuntap", "del", "dev", c.tap, "mode", "tap", NULL };
    run_exec(d1);
    run_exec(d2);
    printf("tap '%s' removed\n", c.tap);
    return 0;
}

/* Bulk-erase confirmation: --yes, or (interactive only) type "yes".
 * Non-interactive without --yes always refuses, so a scripted
 * `wipe --all` can never fire by accident. */
static int confirm_bulk(int argc, char **argv, const char *what) {
    if (has_flag(argc, argv, "--yes", "-y")) return 1;
    if (!isatty(STDIN_FILENO)) {
        fprintf(stderr, "nanovm: refusing to erase %s without confirmation.\n"
                        "Re-run with --yes (scripts) to confirm.\n", what);
        return 0;
    }
    fprintf(stderr, "Erase %s? This cannot be undone. Type 'yes' to confirm: ", what);
    fflush(stderr);
    char line[64];
    if (!fgets(line, sizeof(line), stdin)) return 0;
    line[strcspn(line, "\r\n")] = '\0';
    nv_trim(line);
    return strcmp(line, "yes") == 0;
}

/* Refuse absurd wipe targets (defense against a hostile/broken
 * NANOVM_HOME): absolute, at least two components, not "/", not ~. */
static int path_safe_to_wipe(const char *p) {
    if (!p || p[0] != '/' || strcmp(p, "/") == 0) return 0;
    const char *home = getenv("HOME");
    if (home && *home && strcmp(p, home) == 0) return 0;
    if (strstr(p, "/../") || (strlen(p) >= 3 && strcmp(p + strlen(p) - 3, "/..") == 0))
        return 0;
    int slashes = 0;
    for (const char *q = p; *q; q++) if (*q == '/') slashes++;
    return slashes >= 2;
}

/* Erase ALL NanoVM data (running things stopped first): every VM
 * (secure-wiped), every image (secure-wiped), then the data + config
 * roots themselves (proxy pid/log, proxy.conf, secrets.conf).
 * Binaries stay installed. Caller must have confirmed. */
static int wipe_all_data(int argc, char **argv) {
    if (!confirm_bulk(argc, argv, "ALL NanoVM data (every VM disk/snapshot/log, every image, proxy config and secrets)"))
        return 1;
    nv_proxy_stop();
    int rc = nv_vm_wipe_all_vms();
    char **imgs = NULL;
    int nimg = nv_preset_list_names(&imgs);
    for (int i = 0; i < nimg; i++) {
        if (nv_preset_remove(imgs[i], 1) != 0) rc = 1;
        free(imgs[i]);
    }
    free(imgs);
    const char *roots[2] = { nv_home(), nv_config_dir() };
    for (int i = 0; i < 2; i++) {
        if (!path_safe_to_wipe(roots[i])) {
            fprintf(stderr, "nanovm: refusing to erase suspicious path '%s'\n", roots[i]);
            rc = 1;
            continue;
        }
        printf("Erasing %s ...\n", roots[i]);
        if (nv_wipe_tree(roots[i]) != 0) rc = 1;
    }
    if (rc == 0) {
        printf("All NanoVM data erased. The binaries are still installed;\n"
               "remove them with `nanovm uninstall` or `make uninstall`.\n"
               "Fresh data/config dirs are recreated on next use.\n");
    }
    return rc;
}

static int cmd_wipe(int argc, char **argv) {
    if (has_flag(argc, argv, "--all", NULL)) return wipe_all_data(argc, argv);
    if (has_flag(argc, argv, "--vms", "--all-vms")) {
        if (!confirm_bulk(argc, argv, "every VM (disks, snapshots and logs; images are kept)"))
            return 1;
        return nv_vm_wipe_all_vms();
    }
    const char *vm = first_positional(argc, argv, 2);
    if (!vm) {
        fprintf(stderr, "usage: nanovm wipe <vm> [-f] | nanovm wipe --vms [--yes] | nanovm wipe --all [--yes]\n");
        return 2;
    }
    if (reject_extra("wipe", second_positional(argc, argv, 2))) return 2;
    return nv_vm_wipe(vm, has_flag(argc, argv, "-f", "--force"));
}

static int cmd_uninstall(int argc, char **argv) {
    int purge = has_flag(argc, argv, "--purge", "--with-data");
    if (purge) {
        if (wipe_all_data(argc, argv) != 0) return 1;
    } else {
        /* Stop (never delete) running VMs + the proxy first, so no
         * Firecracker/proxy is orphaned by removing the binaries.
         * All data stays put: reinstalling NanoVM resumes the VMs. */
        nv_proxy_stop();
        char **names = NULL;
        int n = nv_vm_list_names(&names);
        for (int i = 0; i < n; i++) {
            if (nv_vm_running_pid(names[i])) nv_vm_stop(names[i], 0);
            free(names[i]);
        }
        free(names);
    }

    char exepath[PATH_MAX];
    ssize_t en = readlink("/proc/self/exe", exepath, sizeof(exepath) - 1);
    if (en <= 0) {
        fprintf(stderr, "nanovm: cannot locate this executable to remove it\n");
        return 1;
    }
    exepath[en] = '\0';
    char *slash = strrchr(exepath, '/');
    const char *dirbase = slash ? slash + 1 : exepath;
    /* Only self-remove from an installed layout (<prefix>/bin/nanovm).
     * A repo build (./nanovm) is removed with `make uninstall` /
     * `make clean`, and we must not surprise-delete the dev binary. */
    if (!slash || strcmp(dirbase, "nanovm") != 0) {
        printf("This nanovm is not in an installed <prefix>/bin layout, so no binaries were removed.\n"
               "From the repo:  make uninstall        (removes $(PREFIX)/bin binaries; data kept)\n"
               "                make purge            (binaries + all data erased)\n"
               "Or remove by hand: %s (+ nanovm-bridge/nanovm-share next to it)\n", exepath);
        return 0;
    }
    *slash = '\0'; /* exepath is now the bin dir */
    char sibling[PATH_MAX];
    snprintf(sibling, sizeof(sibling), "%s/nanovm-bridge", exepath);
    if (unlink(sibling) == 0) printf("Removed %s\n", sibling);
    snprintf(sibling, sizeof(sibling), "%s/nanovm-share", exepath);
    if (unlink(sibling) == 0) printf("Removed %s\n", sibling);
    snprintf(sibling, sizeof(sibling), "%s/nanovm", exepath);
    if (unlink(sibling) != 0) {
        fprintf(stderr, "nanovm: failed to remove %s: %s\n", sibling, strerror(errno));
        return 1;
    }
    printf("Removed %s (and guest agents next to it)\n", sibling);
    if (!purge)
        printf("VMs/images/config kept at:\n  %s\n  %s\n"
               "Erase them any time with a NanoVM build: `nanovm wipe --all --yes`,\n"
               "or delete those two directories by hand.\n",
               nv_home(), nv_config_dir());
    printf("Firecracker is a separate binary and was NOT removed (see `nanovm doctor`).\n");
    return 0;
}

/* Collect repeatable --agent a --agent b / --agent=a,b into a
 * comma-separated list (validated later against the preset table). */
static void collect_agent_values(int argc, char **argv, char *out, size_t outsz) {
    out[0] = '\0';
    for (int i = 2; i < argc; i++) {
        const char *val = NULL;
        if (strcmp(argv[i], "--agent") == 0 && i + 1 < argc) val = argv[++i];
        else if (strncmp(argv[i], "--agent=", 8) == 0) val = argv[i] + 8;
        else continue;
        if (!val || !*val) continue;
        if (*out) strncat(out, ",", outsz - strlen(out) - 1);
        strncat(out, val, outsz - strlen(out) - 1);
    }
}

static int cmd_run_create(int argc, char **argv, int is_create) {
    NvRunOpts opts;
    memset(&opts, 0, sizeof(opts));
    opts.dry_run = has_flag(argc, argv, "--dry-run", NULL);
    int interactive = has_flag(argc, argv, "-i", "--interactive") ||
                      has_flag(argc, argv, "-it", NULL) || has_flag(argc, argv, "--attach", NULL);
    int detach = has_flag(argc, argv, "-d", "--detach");
    char val[128];
    flag_value(argc, argv, "--cpus", val, sizeof(val));
    if (*val) opts.vcpu = atoi(val);
    flag_value(argc, argv, "--memory", val, sizeof(val));
    if (*val) opts.memory_mb = atoi(val);
    flag_value(argc, argv, "--net", opts.net, sizeof(opts.net));
    flag_value(argc, argv, "--tap", opts.tap, sizeof(opts.tap));
    collect_agent_values(argc, argv, opts.agent, sizeof(opts.agent));
    char namebuf[128] = "";
    char imagebuf[128] = "";
    flag_value(argc, argv, "--name", namebuf, sizeof(namebuf));

    const char *image = first_positional(argc, argv, 2);
    if (!image) {
        fprintf(stderr, "usage: nanovm %s [--name NAME] [--cpus N] [--memory MB] <image>\n",
                is_create ? "create" : "run");
        return 2;
    }
    {
        const char *extra = second_positional(argc, argv, 2);
        if (extra) {
            fprintf(stderr,
                    "nanovm: %s: unexpected argument '%s'. NanoVM takes only <image> —\n"
                    "there is no guest-command argument (no `exec` yet). To run a guest\n"
                    "command: use `nanovm run -i` interactively, or on tap-mode VMs\n"
                    "`nanovm ssh <vm>` with a raw ssh command.\n",
                    is_create ? "create" : "run", extra);
            return 2;
        }
    }
    if (interactive && detach) {
        fprintf(stderr, "nanovm run: -i and -d conflict\n");
        return 2;
    }
    /* On a real terminal `run` attaches like Docker does; in pipes/CI it
     * stays detached (scriptable, stdin EOF can't hang the pump). */
    if (!is_create && !interactive && !detach && !opts.dry_run &&
        isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))
        interactive = 1;
    char name[128] = "";
    if (*namebuf) {
        snprintf(name, sizeof(name), "%s", namebuf);
    } else if (opts.dry_run) {
        snprintf(name, sizeof(name), "dry-%s", image);
    } else {
        /* Docker-style auto name: <image>-1, -2, ... */
        for (int i = 1; i < 10000; i++) {
            snprintf(name, sizeof(name), "%s-%d", image, i);
            char *d = nv_vm_dir(name);
            int ex = nv_exists(d);
            free(d);
            if (!ex) break;
        }
    }
    /* Agent-name shorthand: `nanovm create --name claudecode claude` means
     * "the ubuntu-fc image (or your only image) with --agent claude-code".
     * An agent name is a preset, not a bootable image — say so plainly
     * instead of a bare "no such image" when no candidate image exists. */
    {
        const NvAgentPreset *ag = nv_agent_lookup(image);
        if (ag) {
            char *idir0 = nv_image_dir(image);
            char *iconf0 = nv_path_join(idir0, "preset.conf");
            int have_image = nv_exists(iconf0);
            free(iconf0); free(idir0);
            if (!have_image) {
                char cand[128] = "";
                char *ufc_dir = nv_image_dir("ubuntu-fc");
                char *ufc_conf = nv_path_join(ufc_dir, "preset.conf");
                if (nv_exists(ufc_conf)) snprintf(cand, sizeof(cand), "%s", "ubuntu-fc");
                free(ufc_conf); free(ufc_dir);
                if (!*cand) {
                    char **inames = NULL;
                    int ni = nv_preset_list_names(&inames);
                    if (ni == 1) snprintf(cand, sizeof(cand), "%s", inames[0]);
                    for (int i = 0; i < ni; i++) free(inames[i]);
                    free(inames);
                }
                if (*cand) {
                    fprintf(stderr,
                            "nanovm: '%s' is an agent preset, not an image — using image '%s' "
                            "with --agent %s (name an image explicitly to override).\n",
                            image, cand, ag->name);
                    snprintf(imagebuf, sizeof(imagebuf), "%s", cand);
                    image = imagebuf;
                    if (!*opts.agent) {
                        snprintf(opts.agent, sizeof(opts.agent), "%s", ag->name);
                    } else if (!strstr(opts.agent, ag->name)) {
                        strncat(opts.agent, ",", sizeof(opts.agent) - strlen(opts.agent) - 1);
                        strncat(opts.agent, ag->name, sizeof(opts.agent) - strlen(opts.agent) - 1);
                    }
                } else {
                    fprintf(stderr,
                            "nanovm: '%s' is an agent preset (%s), not an image, and no suitable image was found.\n"
                            "Import an image first (see `nanovm images`), then:\n"
                            "  nanovm proxy preset apply %s\n"
                            "  nanovm run -i --net vsock --agent %s --name %s <image>\n",
                            image, ag->name, ag->name, ag->name, *namebuf ? namebuf : "myvm");
                    return 1;
                }
            }
        }
    }
    /* Agents need network: --agent with no explicit --net defaults to
     * vsock instead of silently booting an offline net=none VM. */
    if (*opts.agent && !*opts.net && !has_flag(argc, argv, "--net", NULL)) {
        snprintf(opts.net, sizeof(opts.net), "%s", "vsock");
        fprintf(stderr, "nanovm: --agent given without --net: defaulting to net=vsock\n");
    }
    /* Agent runtimes (Bun/JSC) reserve multi-GB virtual space and can
     * fault at startup in a 1GiB guest; default agent VMs to 4GiB. */
    if (*opts.agent && !opts.memory_mb) {
        opts.memory_mb = 4096;
        fprintf(stderr, "nanovm: --agent given without --memory: defaulting to 4096MiB\n");
    }
    /* Agent VMs get their host proxy set up automatically (allowlist +
     * secret placeholders + mitm=on); dry-run stays side-effect free. */
    if (*opts.agent && !opts.dry_run)
        (void)nv_proxy_setup_for_agents(opts.agent);
    if (opts.dry_run) {
        /* Dry run: validate against the image without enabling the VM. */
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
        if (opts.vcpu) c.vcpu = opts.vcpu;
        if (opts.memory_mb) c.memory_mb = opts.memory_mb;
        if (*opts.net) snprintf(c.net, sizeof(c.net), "%s", opts.net);
        if (*opts.tap) snprintf(c.tap, sizeof(c.tap), "%s", opts.tap);
        if (*opts.agent) snprintf(c.agent, sizeof(c.agent), "%s", opts.agent);
        snprintf(c.name, sizeof(c.name), "%s", name);
        snprintf(c.image, sizeof(c.image), "%s", image);
        {
            char verr[512];
            if (nv_config_validate(&c, idir, 1, verr, sizeof(verr), NULL) != 0) {
                fprintf(stderr, "nanovm: image '%s': %s\n", image, verr);
                free(iconf); free(idir);
                return 1;
            }
        }
        /* Print the exact Firecracker plan. */
        {
            char *idir2 = idir;
            char rootfs[1024];
            nv_config_resolve(idir2, c.rootfs, rootfs, sizeof(rootfs));
            printf("# NanoVM dry run (nothing created or started)\n");
            printf("# image=%s name=%s vcpu=%d mem=%dMiB net=%s tap=%s agent=%s\n",
                   image, name, c.vcpu, c.memory_mb, c.net, *c.tap ? c.tap : "-",
                   *c.agent ? c.agent : "-");
            printf("# firecracker --api-sock <vm>/fc.sock --id %s\n", name);
            char *b = fc_boot_source_json(&c, idir2);
            char *m = fc_machine_config_json(&c);
            char *dr = fc_drive_json(rootfs);
            printf("PUT /boot-source %s\n", b);
            printf("PUT /machine-config %s\n", m);
            printf("PUT /drives/rootfs %s\n", dr);
            if (strcmp(c.net, "vsock") == 0) {
                char *vs = fc_vsock_json(idir2);
                printf("PUT /vsock %s\n", vs);
                printf("# guest bridge 127.0.0.1:%d -> vsock(CID=2:%d) -> host proxy UDS\n",
                       c.proxy_port, c.proxy_port);
                free(vs);
            }
            if ((strcmp(c.net, "proxy") == 0 || strcmp(c.net, "tap") == 0) && *c.tap) {
                char *nt = fc_network_json(c.tap);
                printf("PUT /network-interfaces/eth0 %s\n", nt);
                free(nt);
            }
            printf("PUT /actions {\"action_type\":\"InstanceStart\"}\n");
            free(b); free(m); free(dr);
        }
        free(iconf); free(idir);
        return 0;
    }
    if (nv_vm_create(name, image, &opts) != 0) return 1;
    if (is_create) return 0;
    {
        int src = nv_vm_start(name, interactive, 0);
        if (src != 0)
            fprintf(stderr,
                    "nanovm: VM '%s' was created but not started — it remains on disk, stopped.\n"
                    "Fix the problem above, then start the SAME VM with: nanovm start %s\n"
                    "(Re-running `nanovm run --name %s ...` will fail: that name now exists.)\n",
                    name, name, name);
        return src;
    }
}

static int cmd_preset(int argc, char **argv) {
    /* argv[1] is "preset"/"presets"; subcommand at argv[2] */
    if (argc < 3) {
        fprintf(stderr, "usage: nanovm preset init|import|ls|show|export|rm ...\n");
        return 2;
    }
    const char *sub = argv[2];
    if (arg_is(sub, "init")) {
        const char *folder = first_positional(argc, argv, 3);
        if (!folder) { fprintf(stderr, "usage: nanovm preset init <folder> [--name NAME]\n"); return 2; }
        char nm[128];
        flag_value(argc, argv, "--name", nm, sizeof(nm));
        return nv_preset_init(folder, *nm ? nm : NULL);
    }
    if (arg_is(sub, "import")) {
        const char *folder = first_positional(argc, argv, 3);
        if (!folder) { fprintf(stderr, "usage: nanovm preset import <folder>\n"); return 2; }
        char nm[128];
        flag_value(argc, argv, "--name", nm, sizeof(nm));
        int allow_missing = has_flag(argc, argv, "--allow-missing", NULL);
        return nv_preset_import(folder, *nm ? nm : NULL, allow_missing);
    }
    if (arg_is(sub, "ls") || arg_is(sub, "list")) return nv_preset_list();
    if (arg_is(sub, "show")) {
        const char *n = argc > 3 ? argv[3] : NULL;
        if (!n) { fprintf(stderr, "usage: nanovm preset show <name>\n"); return 2; }
        return nv_preset_show(n);
    }
    if (arg_is(sub, "export")) {
        if (argc < 5) { fprintf(stderr, "usage: nanovm preset export <name> <folder>\n"); return 2; }
        return nv_preset_export(argv[3], argv[4]);
    }
    if (arg_is(sub, "rm") || arg_is(sub, "remove") || arg_is(sub, "rmi")) {
        if (argc < 4) { fprintf(stderr, "usage: nanovm preset rm <name> [--wipe]\n"); return 2; }
        return nv_preset_remove(argv[3], has_flag(argc, argv, "--wipe", NULL));
    }
    fprintf(stderr, "nanovm preset: unknown subcommand '%s'\n", sub);
    return 2;
}

static int cmd_snapshot(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: nanovm snapshot create|ls|restore|rm <vm> ...\n");
        return 2;
    }
    const char *sub = argv[2];
    if (arg_is(sub, "create")) {
        if (argc < 5) { fprintf(stderr, "usage: nanovm snapshot create <vm> <snap>\n"); return 2; }
        return nv_vm_snapshot_create(argv[3], argv[4]);
    }
    if (arg_is(sub, "ls") || arg_is(sub, "list")) {
        if (argc < 4) { fprintf(stderr, "usage: nanovm snapshot ls <vm>\n"); return 2; }
        return nv_vm_snapshot_list(argv[3]);
    }
    if (arg_is(sub, "rm") || arg_is(sub, "delete")) {
        if (argc < 5) { fprintf(stderr, "usage: nanovm snapshot rm <vm> <snap>\n"); return 2; }
        return nv_vm_snapshot_delete(argv[3], argv[4]);
    }
    if (arg_is(sub, "fork")) {
        if (argc < 6) { fprintf(stderr, "usage: nanovm snapshot fork <vm> <snap> <new-vm>\n"); return 2; }
        return nv_vm_snapshot_fork(argv[3], argv[4], argv[5]);
    }
    if (arg_is(sub, "restore")) {
        if (argc < 5) { fprintf(stderr, "usage: nanovm snapshot restore <vm> <snap> [--as NAME]\n"); return 2; }
        char asbuf[128] = "";
        flag_value(argc, argv, "--as", asbuf, sizeof(asbuf));
        return nv_vm_snapshot_restore(argv[3], argv[4], *asbuf ? asbuf : NULL);
    }
    fprintf(stderr, "nanovm snapshot: unknown subcommand '%s'\n", sub);
    return 2;
}

static int cmd_proxy(int argc, char **argv) {
    if (argc < 3) return nv_proxy_main(NULL, NULL);
    const char *sub = argv[2];
    if (arg_is(sub, "start")) return nv_proxy_start();
    if (arg_is(sub, "stop")) return nv_proxy_stop();
    if (arg_is(sub, "restart")) return nv_proxy_restart();
    if (arg_is(sub, "preset")) {
        if (argc < 4) return nv_proxy_preset_list_cmd();
        const char *psub = argv[3];
        if (arg_is(psub, "ls") || arg_is(psub, "list")) return nv_proxy_preset_list_cmd();
        if (arg_is(psub, "apply") || arg_is(psub, "add")) {
            if (argc < 5) { fprintf(stderr, "usage: nanovm proxy preset apply <name>\n"); return 2; }
            return nv_proxy_preset_apply(argv[4]);
        }
        return nv_proxy_preset_apply(psub); /* shorthand: proxy preset claude-code */
    }
    if (arg_is(sub, "status")) return nv_proxy_status();
    if (arg_is(sub, "test")) {
        if (argc < 4) { fprintf(stderr, "usage: nanovm proxy test <host>\n"); return 2; }
        return nv_proxy_test(argv[3]);
    }
    if (arg_is(sub, "--foreground") || arg_is(sub, "foreground") || arg_is(sub, "run")) {
        char listenbuf[128] = "";
        flag_value(argc, argv, "--listen", listenbuf, sizeof(listenbuf));
        return nv_proxy_main(*listenbuf ? listenbuf : NULL, NULL);
    }
    if (arg_is(sub, "--uds")) {
        const char *path = argc > 3 ? argv[3] : NULL;
        if (!path) { fprintf(stderr, "usage: nanovm proxy --uds <unix-socket-path>\n"); return 2; }
        return nv_proxy_main(NULL, path);
    }
    fprintf(stderr, "usage: nanovm proxy [start|stop|restart|status|preset ls|preset apply <name>|test <host>|--foreground [--listen HOST:PORT]|--uds PATH]\n");
    return 2;
}

static void print_completion(void) {
    fputs(
"# bash completion for nanovm (source or save as ~/.local/share/bash-completion/completions/nanovm)\n"
"_nanovm() {\n"
"  local cur prev\n"
"  cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
"  COMPREPLY=( $(compgen -W \"preset images import pull run create start stop restart kill ps rm wipe erase uninstall clone inspect logs console ssh share exec agent snapshot proxy net tui doctor completion --help --version\" -- \"$cur\") )\n"
"}\n"
"complete -F _nanovm nanovm\n", stdout);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(stdout); return 0; }
    const char *cmd = argv[1];

    if (arg_is(cmd, "--version") || arg_is(cmd, "-v") || arg_is(cmd, "version")) {
        printf("NanoVM %s (Firecracker MicroVM manager, native C)\n",
               NANOVM_VERSION);
        return 0;
    }
    if (arg_is(cmd, "--help") || arg_is(cmd, "-h") || arg_is(cmd, "help")) {
        usage(stdout);
        return 0;
    }
    if (arg_is(cmd, "doctor")) return cmd_doctor();
    if (arg_is(cmd, "tui")) return nv_tui_main();
    if (arg_is(cmd, "completion")) {
        if (argc > 2 && arg_is(argv[2], "bash")) { print_completion(); return 0; }
        fprintf(stderr, "usage: nanovm completion bash\n");
        return 2;
    }
    if (arg_is(cmd, "preset") || arg_is(cmd, "presets")) return cmd_preset(argc, argv);
    if (arg_is(cmd, "images")) return nv_preset_list();
    if (arg_is(cmd, "import")) {
        const char *folder = argc > 2 ? argv[2] : NULL;
        if (!folder) { fprintf(stderr, "usage: nanovm import <folder>\n"); return 2; }
        char nm[128];
        flag_value(argc, argv, "--name", nm, sizeof(nm));
        return nv_preset_import(folder, *nm ? nm : NULL, has_flag(argc, argv, "--allow-missing", NULL));
    }
    if (arg_is(cmd, "pull")) {
        const char *arg = argc > 2 ? argv[2] : NULL;
        if (arg && (nv_is_dir(arg) || strstr(arg, "/preset.conf"))) {
            char nm[128];
            flag_value(argc, argv, "--name", nm, sizeof(nm));
            return nv_preset_import(arg, *nm ? nm : NULL, has_flag(argc, argv, "--allow-missing", NULL));
        }
        fprintf(stderr,
            "nanovm pull: remote preset API is not wired yet (by design — the API comes later).\n"
            "For now, local-only:\n"
            "  1. Get a preset bundle folder (preset.conf + vmlinux + rootfs.ext4) however you like,\n"
            "  2. then: nanovm import <folder>\n"
            "Your future API only needs to serve these folders (or preset.conf files) over HTTP;\n"
            "NanoVM's preset format is documented in presets/README.md.\n");
        return 1;
    }
    if (arg_is(cmd, "rmi")) {
        if (argc < 3) { fprintf(stderr, "usage: nanovm rmi <image> [--wipe]\n"); return 2; }
        return nv_preset_remove(argv[2], has_flag(argc, argv, "--wipe", NULL));
    }
    if (arg_is(cmd, "wipe") || arg_is(cmd, "erase")) return cmd_wipe(argc, argv);
    if (arg_is(cmd, "uninstall")) return cmd_uninstall(argc, argv);
    if (arg_is(cmd, "run")) return cmd_run_create(argc, argv, 0);
    if (arg_is(cmd, "create")) return cmd_run_create(argc, argv, 1);
    if (arg_is(cmd, "start")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm start <vm>\n"); return 2; }
        if (reject_extra("start", second_positional(argc, argv, 2))) return 2;
        if (has_flag(argc, argv, "--net", NULL) || has_flag(argc, argv, "--cpus", NULL) ||
            has_flag(argc, argv, "--memory", NULL) || has_flag(argc, argv, "--name", NULL) ||
            has_flag(argc, argv, "--agent", NULL)) {
            fprintf(stderr, "nanovm: warning: --net/--cpus/--memory/--name/--agent are create-time options and are "
                            "IGNORED by start (the VM keeps its vm.conf values).\n"
                            "To change them: nanovm rm %s, then nanovm run with the new options.\n", n);
        }
        int inter = has_flag(argc, argv, "-i", "--interactive");
        int dry = has_flag(argc, argv, "--dry-run", NULL);
        if (!dry) {
            NvConfig sc;
            char svmdir[1024];
            if (nv_vm_load(n, &sc, svmdir, sizeof(svmdir)) == 0 && *sc.agent) {
                int was_running = nv_vm_running_pid(n) != 0;
                if (nv_proxy_setup_for_agents(sc.agent) && was_running)
                    fprintf(stderr, "nanovm: proxy rules changed; restart '%s' to load them in its per-VM proxy\n", n);
            }
        }
        return nv_vm_start(n, inter, dry);
    }
    if (arg_is(cmd, "stop")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm stop <vm>\n"); return 2; }
        if (reject_extra("stop", second_positional(argc, argv, 2))) return 2;
        return nv_vm_stop(n, has_flag(argc, argv, "--force", "-f"));
    }
    if (arg_is(cmd, "kill")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm kill <vm>\n"); return 2; }
        if (reject_extra("kill", second_positional(argc, argv, 2))) return 2;
        return nv_vm_kill(n);
    }
    if (arg_is(cmd, "restart")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm restart <vm>\n"); return 2; }
        if (reject_extra("restart", second_positional(argc, argv, 2))) return 2;
        return nv_vm_restart(n);
    }
    if (arg_is(cmd, "ps")) {
        int fmt = 0;
        if (has_flag(argc, argv, "-q", "--quiet")) fmt = 1;
        char fval[32];
        flag_value(argc, argv, "--format", fval, sizeof(fval));
        if (*fval) {
            if (!strcmp(fval, "json")) fmt = 2;
            else if (!strcmp(fval, "table")) fmt = 0;
            else {
                fprintf(stderr, "nanovm: ps: unknown --format '%s' (table|json)\n", fval);
                return 2;
            }
        }
        if (first_positional(argc, argv, 2)) {
            fprintf(stderr, "nanovm: ps: unexpected argument '%s'\n", first_positional(argc, argv, 2));
            return 2;
        }
        return nv_vm_ps(has_flag(argc, argv, "-a", "--all"), fmt);
    }
    if (arg_is(cmd, "rm")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm rm [-f] [--wipe] <vm>\n"); return 2; }
        if (reject_extra("rm", second_positional(argc, argv, 2))) return 2;
        if (has_flag(argc, argv, "--wipe", NULL))
            return nv_vm_wipe(n, has_flag(argc, argv, "-f", "--force"));
        return nv_vm_remove(n, has_flag(argc, argv, "-f", "--force"));
    }
    if (arg_is(cmd, "cp")) {
        /* Docker's cp copies FILES; NanoVM's file copy is `share`.
         * (This used to alias whole-VM clone — a trap.) */
        fprintf(stderr,
                "nanovm: `cp` is not whole-VM clone. To copy files: nanovm share push|pull <vm> ...\n"
                "To copy a whole VM: nanovm clone <vm> <new-name>\n");
        return 2;
    }
    if (arg_is(cmd, "clone")) {
        if (argc < 4) { fprintf(stderr, "usage: nanovm clone <vm> <new-name>\n"); return 2; }
        return nv_vm_clone(argv[2], argv[3]);
    }
    if (arg_is(cmd, "inspect")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm inspect <vm|image>\n"); return 2; }
        if (reject_extra("inspect", second_positional(argc, argv, 2))) return 2;
        return nv_vm_inspect(n);
    }
    if (arg_is(cmd, "logs")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm logs [-f] <vm>\n"); return 2; }
        if (reject_extra("logs", second_positional(argc, argv, 2))) return 2;
        char tval[32];
        flag_value(argc, argv, "--tail", tval, sizeof(tval));
        long tail_lines = 0;
        if (*tval) {
            char *endp = NULL;
            tail_lines = strtol(tval, &endp, 10);
            if (!endp || *endp || tail_lines < 0) {
                fprintf(stderr, "nanovm: logs: bad --tail value '%s'\n", tval);
                return 2;
            }
        }
        return nv_vm_logs(n, has_flag(argc, argv, "-f", "--follow"), (int)tail_lines);
    }
    if (arg_is(cmd, "console") || arg_is(cmd, "attach")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm console <vm>\n"); return 2; }
        if (reject_extra("console", second_positional(argc, argv, 2))) return 2;
        return nv_vm_console(n);
    }
    if (arg_is(cmd, "ssh")) {
        int sep = -1;
        for (int i = 2; i < argc; i++)
            if (strcmp(argv[i], "--") == 0) { sep = i; break; }
        if (sep > 0) {
            if (sep < 3 || argv[sep - 1][0] == '-') {
                fprintf(stderr, "usage: nanovm ssh <vm> [-- <cmd>...]\n");
                return 2;
            }
            if (sep + 1 >= argc) {
                fprintf(stderr, "nanovm: ssh: missing command after --\n");
                return 2;
            }
            char cmdbuf[2048] = "";
            for (int i = sep + 1; i < argc; i++) {
                if (i > sep + 1) strncat(cmdbuf, " ", sizeof(cmdbuf) - strlen(cmdbuf) - 1);
                strncat(cmdbuf, argv[i], sizeof(cmdbuf) - strlen(cmdbuf) - 1);
            }
            return nv_vm_ssh(argv[sep - 1], cmdbuf);
        }
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm ssh <vm> [-- <cmd>...]\n"); return 2; }
        if (reject_extra("ssh", second_positional(argc, argv, 2))) return 2;
        return nv_vm_ssh(n, NULL);
    }
    if (arg_is(cmd, "share")) {
        if (argc < 4) {
            fprintf(stderr, "usage: nanovm share push <vm> <local> <guest-dir>\n"
                            "       nanovm share pull <vm> <guest-path> <local>\n"
                            "       nanovm share ls <vm> [guest-dir]\n");
            return 2;
        }
        if (arg_is(argv[2], "push")) {
            if (argc < 6) { fprintf(stderr, "usage: nanovm share push <vm> <local-or-dir> <guest-dir>\n"); return 2; }
            return nv_vm_share_push(argv[3], argv[4], argv[5]);
        }
        if (arg_is(argv[2], "pull")) {
            if (argc < 6) { fprintf(stderr, "usage: nanovm share pull <vm> <guest-path> <local-or-dir>\n"); return 2; }
            return nv_vm_share_pull(argv[3], argv[4], argv[5]);
        }
        if (arg_is(argv[2], "ls")) {
            return nv_vm_share_ls(argv[3], argc > 4 ? argv[4] : "/");
        }
        fprintf(stderr, "nanovm share: unknown subcommand '%s' (push|pull|ls)\n", argv[2]);
        return 2;
    }
    if (arg_is(cmd, "exec")) {
        /* nanovm exec [-i] <vm> [--] <command> [args...] */
        const char *vm = NULL;
        int cmdstart = -1;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--") == 0) {
                if (vm) { cmdstart = i + 1; break; }
                if (i + 1 < argc) { vm = argv[i + 1]; cmdstart = i + 2; }
                break;
            }
            if (argv[i][0] == '-' && argv[i][1]) {
                if (!strcmp(argv[i], "-i") || !strcmp(argv[i], "--interactive") ||
                    !strcmp(argv[i], "-t") || !strcmp(argv[i], "--tty") ||
                    !strcmp(argv[i], "-it"))
                    continue;
                fprintf(stderr, "nanovm exec: unknown flag '%s'\n", argv[i]);
                return 2;
            }
            vm = argv[i];
            cmdstart = i + 1;
            break;
        }
        if (!vm || cmdstart < 0 || cmdstart >= argc) {
            fprintf(stderr, "usage: nanovm exec <vm> [--] <command> [args...]\n");
            return 2;
        }
        if (strcmp(argv[cmdstart], "--") == 0) cmdstart++;
        if (cmdstart >= argc) {
            fprintf(stderr, "usage: nanovm exec <vm> [--] <command> [args...]\n");
            return 2;
        }
        return nv_vm_exec(vm, &argv[cmdstart], argc - cmdstart);
    }
    if (arg_is(cmd, "agent")) {
        if (argc < 4) {
            fprintf(stderr, "usage: nanovm agent set <vm> <agents> | nanovm agent show <vm>\n");
            return 2;
        }
        if (arg_is(argv[2], "set")) {
            if (argc < 5) { fprintf(stderr, "usage: nanovm agent set <vm> <agents>\n"); return 2; }
            if (argc > 5) { fprintf(stderr, "nanovm: agent set: unexpected argument '%s'\n", argv[5]); return 2; }
            if (*argv[4]) (void)nv_proxy_setup_for_agents(argv[4]);
            return nv_vm_agent_set(argv[3], argv[4]);
        }
        if (arg_is(argv[2], "show") || arg_is(argv[2], "ls")) {
            if (argc > 4) { fprintf(stderr, "nanovm: agent show: unexpected argument '%s'\n", argv[4]); return 2; }
            NvConfig c;
            char vmdir[1024];
            if (nv_vm_load(argv[3], &c, vmdir, sizeof(vmdir)) != 0) {
                fprintf(stderr, "nanovm: no such VM '%s'\n", argv[3]);
                return 1;
            }
            printf("%s: %s\n", argv[3], *c.agent ? c.agent : "(no agents)");
            printf("guest env: /etc/profile.d/nanovm-agent.sh (injected at create / agent set)\n");
            printf("host side: nanovm proxy preset apply <agent> for each agent, then fill secrets.conf\n");
            return 0;
        }
        fprintf(stderr, "nanovm agent: unknown subcommand '%s' (set|show)\n", argv[2]);
        return 2;
    }
    if (arg_is(cmd, "snapshot") || arg_is(cmd, "snapshots")) return cmd_snapshot(argc, argv);
    if (arg_is(cmd, "proxy")) return cmd_proxy(argc, argv);
    if (arg_is(cmd, "net")) return cmd_net(argc, argv);

    fprintf(stderr, "nanovm: unknown command '%s'\nRun `nanovm --help`.\n", cmd);
    return 2;
}
