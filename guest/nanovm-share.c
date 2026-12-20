/*
 * nanovm-share — guest-side file sharing agent (injected into vsock-mode
 * VM rootfs files by NanoVM at create time, next to nanovm-bridge).
 *
 * Listens on AF_VSOCK port 4096. The host initiates connections through
 * Firecracker's vsock Unix socket ("CONNECT 4096"). One request per
 * connection:
 *
 *   PING\n                    -> "OK pong\n"
 *   MKDIR <path>\n            -> "OK\n" | "ERR <msg>\n"
 *   PUT <path> <size>\n<bytes>-> "OK <bytes_written>\n"
 *   GET <path>\n              -> "OK <size>\n<bytes>" | "ERR <msg>\n"
 *   LIST <path>\n             -> "OK\n" ("F <size> <name>\n"|"D 0 <name>\n")* "END\n"
 *   EXEC <nargs>\n<arg>\n...  -> streamed stdout+stderr, then "EXIT <code>\n"
 *                                (stdin is streamed from the host until half-close)
 *
 * Runs as root inside the guest (it is the guest's own agent, started by
 * systemd). The host end is a local Unix socket inside the owner's home
 * directory, so only the VM owner can drive it. Nothing is shared or
 * synced automatically — transfers happen only when the owner runs
 * `nanovm share push|pull|ls`.
 */
#define _GNU_SOURCE 1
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
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef AF_VSOCK
#define AF_VSOCK 40
#endif

#define SHARE_PORT 4096
#define MAX_LINE 4096

struct sockaddr_vm {
    unsigned short svm_family;
    unsigned short svm_reserved1;
    unsigned int svm_port;
    unsigned int svm_cid;
    unsigned char svm_zero[4];
};

static int write_all(int fd, const void *buf, size_t len) {
    const char *p = buf;
    while (len) {
        ssize_t n = write(fd, p, len);
        if (n < 0) { if (errno == EINTR) continue; return -1; }
        if (n == 0) return -1;
        p += n; len -= (size_t)n;
    }
    return 0;
}

static int read_line(int fd, char *buf, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char c;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) return -1;
        if (c == '\n') break;
        buf[n++] = c;
    }
    buf[n] = '\0';
    return (int)n;
}

static int mkdir_p(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    return mkdir(tmp, 0755) == 0 || errno == EEXIST ? 0 : -1;
}

static void make_parent_dirs(const char *filepath) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", filepath);
    char *slash = strrchr(tmp, '/');
    if (slash && slash != tmp) { *slash = '\0'; mkdir_p(tmp); }
}

static void reply_err(int fd, const char *what) {
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "ERR %s: %s\n", what, strerror(errno));
    write_all(fd, buf, (size_t)n);
}

static void handle(int fd) {
    char line[MAX_LINE];
    if (read_line(fd, line, sizeof(line)) < 0) return;

    if (strcmp(line, "PING") == 0) { write_all(fd, "OK pong\n", 8); return; }

    if (strncmp(line, "MKDIR ", 6) == 0) {
        if (mkdir_p(line + 6) == 0) write_all(fd, "OK\n", 3);
        else reply_err(fd, "mkdir");
        return;
    }
    if (strncmp(line, "PUT ", 4) == 0) {
        /* Path may contain spaces: size is the LAST space-separated token. */
        char path[2048];
        char *lastsp = strrchr(line + 4, ' ');
        long long size = -1;
        if (!lastsp || lastsp == line + 4) {
            write_all(fd, "ERR bad PUT header\n", 19);
            return;
        }
        size = atoll(lastsp + 1);
        size_t plen = (size_t)(lastsp - (line + 4));
        if (size < 0 || plen == 0 || plen >= sizeof(path)) {
            write_all(fd, "ERR bad PUT header\n", 19);
            return;
        }
        memcpy(path, line + 4, plen);
        path[plen] = '\0';
        make_parent_dirs(path);
        int out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) { reply_err(fd, "open"); return; }
        char buf[65536];
        long long left = size;
        int ok = 1;
        while (left > 0) {
            size_t want = left > (long long)sizeof(buf) ? sizeof(buf) : (size_t)left;
            ssize_t n = read(fd, buf, want);
            if (n <= 0) { ok = 0; break; }
            if (write_all(out, buf, (size_t)n) != 0) { ok = 0; break; }
            left -= n;
        }
        close(out);
        if (ok) {
            char resp[64];
            int n = snprintf(resp, sizeof(resp), "OK %lld\n", size);
            write_all(fd, resp, (size_t)n);
        } else {
            write_all(fd, "ERR short write\n", 16);
        }
        return;
    }
    if (strncmp(line, "GET ", 4) == 0) {
        const char *path = line + 4;
        int in = open(path, O_RDONLY);
        if (in < 0) { reply_err(fd, "open"); return; }
        struct stat st;
        if (fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
            reply_err(fd, "not a regular file");
            close(in);
            return;
        }
        char hdr[64];
        int n = snprintf(hdr, sizeof(hdr), "OK %lld\n", (long long)st.st_size);
        write_all(fd, hdr, (size_t)n);
        char buf[65536];
        ssize_t r;
        while ((r = read(in, buf, sizeof(buf))) > 0)
            if (write_all(fd, buf, (size_t)r) != 0) break;
        close(in);
        return;
    }
    if (strncmp(line, "EXEC ", 5) == 0) {
        /* Streamed command execution (nanovm exec): argv as lines, then
         * bidirectional pump host<->child until the child exits. The
         * final line on the stream is "EXIT <code>" (128+sig if killed).
         * stderr is merged into stdout (single vsock stream). */
        signal(SIGCHLD, SIG_DFL); /* main() ignores it; we need waitpid status here */
        int nargs = atoi(line + 5);
        if (nargs < 1 || nargs > 128) { write_all(fd, "ERR bad EXEC header\n", 20); return; }
        char *args[129];
        int okargs = 1;
        for (int i = 0; i < nargs; i++) {
            char abuf[2048];
            if (read_line(fd, abuf, sizeof(abuf)) < 0) { okargs = 0; break; }
            args[i] = strdup(abuf);
            if (!args[i]) { okargs = 0; break; }
        }
        args[okargs ? nargs : 0] = NULL;
        if (!okargs) {
            for (int i = 0; i < nargs; i++) free(args[i]);
            write_all(fd, "ERR bad EXEC args\n", 18);
            return;
        }
        int inpipe[2], outpipe[2];
        if (pipe(inpipe) != 0 || pipe(outpipe) != 0) {
            for (int i = 0; i < nargs; i++) free(args[i]);
            reply_err(fd, "pipe");
            return;
        }
        pid_t pid = fork();
        if (pid == 0) {
            alarm(0); /* don't inherit the connection's alarm */
            dup2(inpipe[0], STDIN_FILENO);
            dup2(outpipe[1], STDOUT_FILENO);
            dup2(outpipe[1], STDERR_FILENO);
            close(inpipe[0]); close(inpipe[1]);
            close(outpipe[0]); close(outpipe[1]);
            close(fd);
            execvp(args[0], args);
            _exit(127);
        }
        close(inpipe[0]);
        close(outpipe[1]);
        for (int i = 0; i < nargs; i++) free(args[i]);
        if (pid < 0) {
            close(inpipe[1]); close(outpipe[0]);
            reply_err(fd, "fork");
            return;
        }
        int sock_open = 1, out_open = 1, in_open = 1, idle_after_eof = 0;
        char buf[8192];
        while (out_open) {
            struct pollfd pfd[2];
            pfd[0].fd = sock_open ? fd : -1;
            pfd[0].events = POLLIN; pfd[0].revents = 0;
            pfd[1].fd = outpipe[0];
            pfd[1].events = POLLIN; pfd[1].revents = 0;
            int pr = poll(pfd, 2, 200);
            if (pr < 0) { if (errno == EINTR) continue; break; }
            if (sock_open && (pfd[0].revents & (POLLIN | POLLHUP | POLLERR))) {
                ssize_t n = read(fd, buf, sizeof(buf));
                if (n > 0) {
                    if (in_open && write_all(inpipe[1], buf, (size_t)n) != 0) {
                        close(inpipe[1]); in_open = 0;
                    }
                } else {
                    if (in_open) { close(inpipe[1]); in_open = 0; }
                    sock_open = 0;
                }
            }
            if (pfd[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t n = read(outpipe[0], buf, sizeof(buf));
                if (n > 0) {
                    if (write_all(fd, buf, (size_t)n) != 0) { kill(pid, SIGTERM); break; }
                } else {
                    out_open = 0;
                }
            }
            if (!sock_open && out_open && ++idle_after_eof > 10) {
                kill(pid, SIGTERM); /* host went away: don't leave the command running */
                break;
            }
        }
        if (in_open) close(inpipe[1]);
        close(outpipe[0]);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
        int code = 125;
        if (WIFEXITED(st)) code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) code = 128 + WTERMSIG(st);
        char resp[32];
        int n = snprintf(resp, sizeof(resp), "EXIT %d\n", code);
        write_all(fd, resp, (size_t)n);
        return;
    }
    if (strncmp(line, "LIST ", 5) == 0) {
        const char *path = line + 5;
        DIR *d = opendir(path);
        if (!d) { reply_err(fd, "opendir"); return; }
        write_all(fd, "OK\n", 3);
        struct dirent *e;
        int count = 0;
        while ((e = readdir(d)) != NULL && count < 8192) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (strchr(e->d_name, '\n')) continue;
            char full[2048];
            snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
            struct stat st;
            char out[2200];
            int n;
            if (stat(full, &st) == 0 && S_ISDIR(st.st_mode))
                n = snprintf(out, sizeof(out), "D 0 %s\n", e->d_name);
            else if (stat(full, &st) == 0)
                n = snprintf(out, sizeof(out), "F %lld %s\n", (long long)st.st_size, e->d_name);
            else
                n = snprintf(out, sizeof(out), "F 0 %s\n", e->d_name);
            if (n > 0) write_all(fd, out, (size_t)n);
            count++;
        }
        closedir(d);
        write_all(fd, "END\n", 4);
        return;
    }
    write_all(fd, "ERR unknown request\n", 20);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);
    int lfd = socket(AF_VSOCK, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket(vsock)"); return 1; }
    struct sockaddr_vm addr;
    memset(&addr, 0, sizeof(addr));
    addr.svm_family = AF_VSOCK;
    addr.svm_cid = 0xFFFFFFFFu; /* VMADDR_CID_ANY */
    addr.svm_port = SHARE_PORT;
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind(vsock)"); return 1; }
    if (listen(lfd, 16) != 0) { perror("listen(vsock)"); return 1; }
    fprintf(stderr, "nanovm-share: listening on vsock port %d\n", SHARE_PORT);
    fflush(stderr);
    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; perror("accept"); continue; }
        pid_t pid = fork();
        if (pid == 0) {
            close(lfd);
            alarm(600);
            handle(cfd);
            close(cfd);
            _exit(0);
        }
        close(cfd);
    }
}
