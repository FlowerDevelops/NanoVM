#define _GNU_SOURCE 1
#include "tui.h"
#include "proxy.h"
#include "util.h"
#include "vm.h"

#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

static struct termios g_orig;
static int g_have_term = 0;

static void tui_restore(void) {
    fputs("\x1b[?25h\x1b[?1049l", stdout);
    fflush(stdout);
    if (g_have_term) tcsetattr(STDIN_FILENO, TCSANOW, &g_orig);
}

static volatile sig_atomic_t g_redraw = 1;
static volatile sig_atomic_t g_quit = 0;
static void on_winch(int sig) { (void)sig; g_redraw = 1; }
static void on_term(int sig) { (void)sig; g_quit = 1; }

static void draw(int selected, int count, const char *msg) {
    char **names = NULL;
    int n = nv_vm_list_names(&names);
    if (selected >= n) selected = n - 1;
    if (selected < 0) selected = 0;

    /* Status line: proxy daemon state + counts. */
    char *pppath = nv_path_join(nv_home(), "proxy.pid");
    char *ppdata = NULL;
    int proxypid = 0;
    if (nv_read_file(pppath, &ppdata, NULL) == 0) {
        pid_t pp = (pid_t)atoi(ppdata);
        if (pp > 0 && nv_pid_alive(pp)) proxypid = (int)pp;
        free(ppdata);
    }
    free(pppath);
    int imgcount = 0;
    {
        char *idir = nv_images_dir();
        DIR *d = opendir(idir);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                char *full = nv_path_join(idir, e->d_name);
                if (nv_is_dir(full)) imgcount++;
                free(full);
            }
            closedir(d);
        }
        free(idir);
    }

    fputs("\x1b[H\x1b[2J", stdout);
    fputs("\x1b[1m\x1b[36mNanoVM\x1b[0m  \x1b[2mMicroVM dashboard — local only\x1b[0m\r\n", stdout);
    if (proxypid) printf("  \x1b[32mproxy: running\x1b[0m (pid %d)   images: %d\r\n", proxypid, imgcount);
    else printf("  \x1b[2mproxy: stopped\x1b[0m              images: %d\r\n", imgcount);
    fputs("\x1b[2m---------------------------------------------------------------\x1b[0m\r\n", stdout);
    printf("  %-28s %-18s %-10s %s\r\n", "NAME", "IMAGE", "STATE", "PID");
    if (n == 0) {
        fputs("  (no VMs yet — quit and run: nanovm run --name demo <image>)\r\n", stdout);
    }
    for (int i = 0; i < n; i++) {
        NvConfig c;
        char vmdir[1024];
        char image[70] = "-";
        int pid = 0;
        if (nv_vm_load(names[i], &c, vmdir, sizeof(vmdir)) == 0)
            snprintf(image, sizeof(image), "%s", *c.image ? c.image : "-");
        pid = nv_vm_running_pid(names[i]);
        if (i == selected) fputs("\x1b[7m", stdout);
        printf("  %-28s %-18s %-10s %d\r\n", names[i], image,
               pid ? "running" : "stopped", pid);
        if (i == selected) fputs("\x1b[0m", stdout);
    }
    fputs("\x1b[2m---------------------------------------------------------------\x1b[0m\r\n", stdout);
    if (msg && *msg) printf("  %s\r\n", msg);
    fputs("  \x1b[1mj/k\x1b[0m move  \x1b[1ms\x1b[0m start  \x1b[1mx\x1b[0m stop  "
          "\x1b[1mc\x1b[0m console(follow)  \x1b[1mp\x1b[0m proxy toggle  "
          "\x1b[1mr\x1b[0m refresh  \x1b[1md\x1b[0m delete  \x1b[1mq\x1b[0m quit\r\n", stdout);
    fputs("  \x1b[2mcreate/clone/snapshot: use the CLI — dashboard stays simple\x1b[0m\r\n", stdout);
    fflush(stdout);
    (void)count;
    for (int i = 0; i < n; i++) free(names[i]);
    free(names);
}

int nv_tui_main(void) {
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "nanovm tui: needs a real terminal (stdin+stdout tty).\n"
                        "Run it interactively, or use `nanovm ps` etc. in scripts.\n");
        return 1;
    }
    if (tcgetattr(STDIN_FILENO, &g_orig) != 0) return 1;
    g_have_term = 1;
    struct termios raw = g_orig;
    raw.c_lflag &= ~(unsigned)(ICANON | ECHO);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_winch;
    sigaction(SIGWINCH, &sa, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    fputs("\x1b[?1049h\x1b[?25l", stdout);
    fflush(stdout);

    int selected = 0;
    int confirm_delete = 0;
    char msg[256] = "";
    draw(selected, 0, msg);

    int tick = 0;
    while (!g_quit) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int pr = poll(&pfd, 1, 250);
        if (pr < 0) break;
        if (g_redraw) { g_redraw = 0; draw(selected, 0, msg); continue; }
        if (pr == 0) { /* periodic refresh about every 2s */
            if (++tick >= 8) { tick = 0; draw(selected, 0, msg); }
            continue;
        }
        tick = 0;
        char ch;
        ssize_t n = read(STDIN_FILENO, &ch, 1);
        if (n <= 0) continue;

        char **names = NULL;
        int cnt = nv_vm_list_names(&names);
        const char *cur = (cnt > 0 && selected < cnt) ? names[selected] : NULL;
        char curbuf[128] = "";
        if (cur) snprintf(curbuf, sizeof(curbuf), "%s", cur);

        if (confirm_delete) {
            confirm_delete = 0;
            if ((ch == 'y' || ch == 'Y') && *curbuf) {
                snprintf(msg, sizeof(msg), "deleting %s ...", curbuf);
                draw(selected, cnt, msg);
                /* Restore terminal briefly for the CLI helper output. */
                tui_restore();
                /* Re-enter alt screen after. */
                nv_vm_remove(curbuf, 1);
                tcsetattr(STDIN_FILENO, TCSANOW, &raw);
                fputs("\x1b[?1049h\x1b[?25l", stdout);
                snprintf(msg, sizeof(msg), "deleted %s", curbuf);
            } else {
                snprintf(msg, sizeof(msg), "delete cancelled");
            }
            for (int i = 0; i < cnt; i++) free(names[i]);
            free(names);
            draw(selected, cnt, msg);
            continue;
        }

        switch (ch) {
            case 'q':
                g_quit = 1;
                break;
            case 'j':
                if (selected < cnt - 1) selected++;
                break;
            case 'k':
                if (selected > 0) selected--;
                break;
            case 27: /* ESC: bare ESC quits; arrow sequences handled below */
                break;
            case 's':
                if (*curbuf) {
                    if (nv_vm_start(curbuf, 0, 0) == 0)
                        snprintf(msg, sizeof(msg), "started %s", curbuf);
                    else
                        snprintf(msg, sizeof(msg), "start %s failed (see stderr/serial.log)", curbuf);
                }
                break;
            case 'x':
                if (*curbuf) {
                    nv_vm_stop(curbuf, 0);
                    snprintf(msg, sizeof(msg), "stopped %s", curbuf);
                }
                break;
            case 'r':
                break; /* refresh: falls through to redraw below */
            case 'd':
                if (*curbuf) {
                    confirm_delete = 1;
                    snprintf(msg, sizeof(msg), "Delete %s? Press y to confirm, any other key cancels.", curbuf);
                }
                break;
            case 'p': {
                /* Toggle by reading the proxy pidfile directly (status
                 * would print to the screen). */
                char *pp = nv_path_join(nv_home(), "proxy.pid");
                char *data = NULL;
                int running = 0;
                if (nv_read_file(pp, &data, NULL) == 0) {
                    pid_t ppid = (pid_t)atoi(data);
                    if (ppid > 0 && nv_pid_alive(ppid)) running = 1;
                    free(data);
                }
                free(pp);
                if (running) {
                    nv_proxy_stop();
                    snprintf(msg, sizeof(msg), "proxy stopped");
                } else {
                    nv_proxy_start();
                    snprintf(msg, sizeof(msg), "proxy started");
                }
                break;
            }
            case 'c':
                if (*curbuf) {
                    tui_restore();
                    tcsetattr(STDIN_FILENO, TCSANOW, &g_orig);
                    printf("--- nanovm console %s (leave with q / Ctrl-C) ---\n", curbuf);
                    nv_vm_console(curbuf);
                    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
                    fputs("\x1b[?1049h\x1b[?25l", stdout);
                }
                break;
            default:
                break;
        }
        /* Arrow keys arrive as ESC [ A/B in separate reads; handle the
         * '[' + letter sequence opportunistically. */
        if (ch == '\x1b') {
            char seq[2];
            struct pollfd p2 = { .fd = STDIN_FILENO, .events = POLLIN };
            int is_arrow = 0;
            if (poll(&p2, 1, 50) > 0 && read(STDIN_FILENO, &seq[0], 1) == 1 && seq[0] == '[') {
                if (poll(&p2, 1, 50) > 0 && read(STDIN_FILENO, &seq[1], 1) == 1) {
                    is_arrow = 1;
                    if (seq[1] == 'B' && selected < cnt - 1) selected++;
                    if (seq[1] == 'A' && selected > 0) selected--;
                }
            }
            if (!is_arrow) g_quit = 1; /* bare ESC */
        }
        for (int i = 0; i < cnt; i++) free(names[i]);
        free(names);
        draw(selected, cnt, msg);
    }

    tui_restore();
    return 0;
}
