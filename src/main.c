#define _GNU_SOURCE 1
#include "fc.h"
#include "preset.h"
#include "proxy.h"
#include "tui.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <fcntl.h>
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
"  preset rm <name>      (alias: rmi)   delete an image\n"
"  images                               alias for `preset ls`\n"
"  import <folder>                      alias for `preset import`\n"
"  pull <name>                          FUTURE: download other's presets (your API later).\n"
"                                       For now: `nanovm import <folder-that-you-downloaded>`\n"
"\n"
"VMs  (Docker words, MicroVM meaning)\n"
"  run [--name NAME] [--cpus N] [--memory MB] [--net none|proxy|tap|vsock] [--tap IF]\n"
"      [--dry-run] [-d|--detach] [-i|--interactive] <image>\n"
"                                       create + start. Default: detached.\n"
"                                       -i attaches a writable serial console (Ctrl-C stops).\n"
"  create [--name NAME] ... <image>     create without starting (prints the name)\n"
"  start <vm> | stop <vm> | restart <vm> | kill <vm>\n"
"  ps [-a|--all]                        list VMs (running only, or all with -a)\n"
"  rm [-f|--force] <vm>                 delete a VM + its disk copy\n"
"  clone <vm> <new-name>                copy a stopped VM (disk included)\n"
"  inspect <vm|image>                   show config + state\n"
"  logs [-f|--follow] <vm>              serial log\n"
"  console <vm>                         follow serial log of a running VM (q leaves)\n"
"  ssh <vm>                             ssh to guest_ip (needs net + guest_ip in preset)\n"
"  share push <vm> <local-or-dir> <guest-dir>\n"
"  share pull <vm> <guest-path> <local-or-dir>\n"
"  share ls <vm> [guest-dir]            on-demand file sharing (vsock VMs only;\n"
"                                       nothing is shared by default)\n"
"  snapshot create <vm> <snap>          Firecracker full snapshot (VM must be running)\n"
"  snapshot ls <vm> | snapshot rm <vm> <snap>\n"
"  snapshot restore <vm> <snap>         in-place restore (VM must be stopped)\n"
"\n"
"Proxy  (Internet <- Proxy [real tokens] <- MicroVM [fake tokens])\n"
"  proxy                                run proxy in foreground (config: ~/.config/nanovm/)\n"
"  proxy start|stop|status|test <host>  manage daemon / check allowlist verdict\n"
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
"  Firecracker: $NANOVM_FIRECRACKER or `firecracker` on PATH. See README.md.\n", out);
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

static int cmd_doctor(void) {
    printf("NanoVM %s doctor\n", NANOVM_VERSION);
    struct utsname un;
    if (uname(&un) == 0)
        printf("  host: %s %s %s\n", un.sysname, un.machine, un.release);

    char *fc = nv_firecracker_path();
    int fc_ok = nv_is_exec(fc) || (strchr(fc, '/') == NULL && nv_is_exec(fc));
    /* PATH search already resolved a full path when found. */
    printf("  firecracker: %s [%s]\n", fc, nv_is_exec(fc) ? "OK" : "NOT FOUND");
    if (!nv_is_exec(fc))
        printf("    -> download a release binary, put it on PATH, or set NANOVM_FIRECRACKER\n");
    free(fc);
    (void)fc_ok;

    int kvmfd = open("/dev/kvm", O_RDWR);
    printf("  /dev/kvm: %s\n", kvmfd >= 0 ? "OK (read/write)" : strerror(errno));
    if (kvmfd >= 0) close(kvmfd);
    else printf("    -> Firecracker needs KVM: be in group `kvm` or chmod the device\n");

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

    char *img = nv_images_dir();
    printf("  images dir: %s\n", img);
    free(img);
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
    char namebuf[128] = "";
    flag_value(argc, argv, "--name", namebuf, sizeof(namebuf));

    const char *image = first_positional(argc, argv, 2);
    if (!image) {
        fprintf(stderr, "usage: nanovm %s [--name NAME] [--cpus N] [--memory MB] <image>\n",
                is_create ? "create" : "run");
        return 2;
    }
    if (interactive && detach) {
        fprintf(stderr, "nanovm run: -i and -d conflict\n");
        return 2;
    }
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
    if (opts.dry_run) {
        /* Dry run: validate against the image without enabling the VM. */
        char *idir = nv_image_dir(image);
        char *iconf = nv_path_join(idir, "preset.conf");
        NvConfig c;
        if (nv_config_parse_file(iconf, &c) != 0) {
            fprintf(stderr, "nanovm: no such image '%s' (see `nanovm images`)\n", image);
            free(iconf); free(idir);
            return 1;
        }
        if (opts.vcpu) c.vcpu = opts.vcpu;
        if (opts.memory_mb) c.memory_mb = opts.memory_mb;
        if (*opts.net) snprintf(c.net, sizeof(c.net), "%s", opts.net);
        if (*opts.tap) snprintf(c.tap, sizeof(c.tap), "%s", opts.tap);
        snprintf(c.name, sizeof(c.name), "%s", name);
        snprintf(c.image, sizeof(c.image), "%s", image);
        /* Print the exact Firecracker plan. */
        {
            char *idir2 = idir;
            char rootfs[1024];
            nv_config_resolve(idir2, c.rootfs, rootfs, sizeof(rootfs));
            printf("# NanoVM dry run (nothing created or started)\n");
            printf("# image=%s name=%s vcpu=%d mem=%dMiB net=%s tap=%s\n",
                   image, name, c.vcpu, c.memory_mb, c.net, *c.tap ? c.tap : "-");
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
    return nv_vm_start(name, interactive, 0);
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
        if (argc < 4) { fprintf(stderr, "usage: nanovm preset rm <name>\n"); return 2; }
        return nv_preset_remove(argv[3]);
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
    fprintf(stderr, "usage: nanovm proxy [start|stop|status|--foreground [--listen HOST:PORT]|--uds PATH]\n");
    return 2;
}

static void print_completion(void) {
    fputs(
"# bash completion for nanovm (source or save as ~/.local/share/bash-completion/completions/nanovm)\n"
"_nanovm() {\n"
"  local cur prev\n"
"  cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
"  COMPREPLY=( $(compgen -W \"preset images import pull run create start stop restart kill ps rm clone inspect logs console ssh snapshot proxy net tui doctor completion --help --version\" -- \"$cur\") )\n"
"}\n"
"complete -F _nanovm nanovm\n", stdout);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(stdout); return 0; }
    const char *cmd = argv[1];

    if (arg_is(cmd, "--version") || arg_is(cmd, "-v") || arg_is(cmd, "version")) {
        printf("NanoVM %s (Firecracker MicroVM manager, native C, no external libraries)\n",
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
        if (argc < 3) { fprintf(stderr, "usage: nanovm rmi <image>\n"); return 2; }
        return nv_preset_remove(argv[2]);
    }
    if (arg_is(cmd, "run")) return cmd_run_create(argc, argv, 0);
    if (arg_is(cmd, "create")) return cmd_run_create(argc, argv, 1);
    if (arg_is(cmd, "start")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm start <vm>\n"); return 2; }
        int inter = has_flag(argc, argv, "-i", "--interactive");
        int dry = has_flag(argc, argv, "--dry-run", NULL);
        return nv_vm_start(n, inter, dry);
    }
    if (arg_is(cmd, "stop")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm stop <vm>\n"); return 2; }
        return nv_vm_stop(n, has_flag(argc, argv, "--force", "-f"));
    }
    if (arg_is(cmd, "kill")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm kill <vm>\n"); return 2; }
        return nv_vm_kill(n);
    }
    if (arg_is(cmd, "restart")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm restart <vm>\n"); return 2; }
        return nv_vm_restart(n);
    }
    if (arg_is(cmd, "ps")) {
        return nv_vm_ps(has_flag(argc, argv, "-a", "--all"));
    }
    if (arg_is(cmd, "rm")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm rm [-f] <vm>\n"); return 2; }
        return nv_vm_remove(n, has_flag(argc, argv, "-f", "--force"));
    }
    if (arg_is(cmd, "clone") || arg_is(cmd, "cp")) {
        if (argc < 4) { fprintf(stderr, "usage: nanovm clone <vm> <new-name>\n"); return 2; }
        return nv_vm_clone(argv[2], argv[3]);
    }
    if (arg_is(cmd, "inspect")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm inspect <vm|image>\n"); return 2; }
        return nv_vm_inspect(n);
    }
    if (arg_is(cmd, "logs")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm logs [-f] <vm>\n"); return 2; }
        return nv_vm_logs(n, has_flag(argc, argv, "-f", "--follow"));
    }
    if (arg_is(cmd, "console") || arg_is(cmd, "attach")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm console <vm>\n"); return 2; }
        return nv_vm_console(n);
    }
    if (arg_is(cmd, "ssh")) {
        const char *n = first_positional(argc, argv, 2);
        if (!n) { fprintf(stderr, "usage: nanovm ssh <vm>\n"); return 2; }
        return nv_vm_ssh(n);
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
    if (arg_is(cmd, "snapshot") || arg_is(cmd, "snapshots")) return cmd_snapshot(argc, argv);
    if (arg_is(cmd, "proxy")) return cmd_proxy(argc, argv);
    if (arg_is(cmd, "net")) return cmd_net(argc, argv);

    fprintf(stderr, "nanovm: unknown command '%s'\nRun `nanovm --help`.\n", cmd);
    return 2;
}
