/*
 * nanovm-bridge — runs INSIDE the guest (injected into the rootfs by NanoVM
 * when net=vsock). Listens on guest TCP loopback and forwards each
 * connection over AF_VSOCK to the host-side NanoVM Proxy, which enforces
 * domain rules and swaps fake tokens for real ones. The guest never sees
 * a real token, and no tap/root network setup is needed on the host.
 *
 * Usage: nanovm-bridge [listen_port] [vsock_port]   (both default 3128)
 * Guest apps use it as: http_proxy=http://127.0.0.1:3128
 */
#define _GNU_SOURCE 1
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef AF_VSOCK
#define AF_VSOCK 40
#endif
#ifndef VMADDR_CID_HOST
#define VMADDR_CID_HOST 2
#endif

struct sockaddr_vm {
    unsigned short svm_family;
    unsigned short svm_reserved1;
    unsigned int svm_port;
    unsigned int svm_cid;
    unsigned char svm_zero[4];
};

static void relay(int a, int b) {
    char buf[16384];
    int a_open = 1, b_open = 1;
    while (a_open || b_open) {
        struct pollfd p[2];
        p[0].fd = a; p[0].events = a_open ? POLLIN : 0; p[0].revents = 0;
        p[1].fd = b; p[1].events = b_open ? POLLIN : 0; p[1].revents = 0;
        int pr = poll(p, 2, 60000);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr == 0) continue;
        if (a_open && (p[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(a, buf, sizeof(buf));
            if (n > 0) {
                ssize_t off = 0;
                while (off < n) {
                    ssize_t w = write(b, buf + off, (size_t)(n - off));
                    if (w <= 0) break;
                    off += w;
                }
            } else { a_open = 0; shutdown(b, SHUT_WR); }
        }
        if (b_open && (p[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = read(b, buf, sizeof(buf));
            if (n > 0) {
                ssize_t off = 0;
                while (off < n) {
                    ssize_t w = write(a, buf + off, (size_t)(n - off));
                    if (w <= 0) break;
                    off += w;
                }
            } else { b_open = 0; shutdown(a, SHUT_WR); }
        }
    }
}

int main(int argc, char **argv) {
    int listen_port = argc > 1 ? atoi(argv[1]) : 3128;
    int vsock_port = argc > 2 ? atoi(argv[2]) : listen_port;
    if (listen_port <= 0 || listen_port > 65535 || vsock_port <= 0 || vsock_port > 65535) {
        fprintf(stderr, "usage: %s [listen_port] [vsock_port]\n", argv[0]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("socket(tcp)"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)listen_port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
    if (listen(lfd, 64) != 0) { perror("listen"); return 1; }
    fprintf(stderr, "nanovm-bridge: TCP 127.0.0.1:%d -> vsock CID=2 port %d\n",
            listen_port, vsock_port);
    fflush(stderr);

    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) { if (errno == EINTR) continue; perror("accept"); continue; }
        pid_t pid = fork();
        if (pid == 0) {
            close(lfd);
            alarm(3600);
            int vfd = socket(AF_VSOCK, SOCK_STREAM, 0);
            if (vfd < 0) { perror("socket(vsock)"); close(cfd); _exit(1); }
            struct sockaddr_vm vaddr;
            memset(&vaddr, 0, sizeof(vaddr));
            vaddr.svm_family = AF_VSOCK;
            vaddr.svm_cid = VMADDR_CID_HOST;
            vaddr.svm_port = (unsigned int)vsock_port;
            if (connect(vfd, (struct sockaddr *)&vaddr, sizeof(vaddr)) != 0) {
                perror("connect(vsock host proxy)");
                close(cfd); close(vfd); _exit(1);
            }
            relay(cfd, vfd);
            close(cfd); close(vfd);
            _exit(0);
        }
        close(cfd);
    }
}
