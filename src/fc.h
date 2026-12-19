#ifndef NANOVM_FC_H
#define NANOVM_FC_H

#include "preset.h"
#include <stddef.h>
#include <sys/types.h>

/* Minimal hand-written HTTP client over a Firecracker Unix socket.
 * No HTTP library. Returns 0 when an HTTP response was received. */
int fc_api(const char *sockpath, const char *method, const char *path,
           const char *json_body, char **resp_out, int *status_out);

char *fc_json_escape(const char *s);

/* Payload builders (also used for --dry-run output / tests). */
char *fc_boot_source_json(const NvConfig *c, const char *bundle_dir);
char *fc_machine_config_json(const NvConfig *c);
char *fc_drive_json(const char *rootfs_abspath);
char *fc_network_json(const char *tap);
char *fc_vsock_json(const char *vmdir);

/* Configure a freshly launched Firecracker process and start the guest.
 * bundle_dir: dir containing kernel files for relative paths.
 * rootfs_abspath: per-VM rootfs copy on host. */
int fc_configure_and_start(const char *sockpath, const NvConfig *c,
                           const char *bundle_dir, const char *rootfs_abspath);

/* Launch the firecracker binary.
 * Detached: stdout/stderr -> vmdir/serial.log, stdin=/dev/null.
 * Interactive: stdin/out/err attached to a fresh pty slave; *pty_master_out
 * receives the master fd the caller pumps between pty and user terminal. */
int fc_launch(const char *vmname, const char *vmdir, const char *sockpath,
              int interactive, pid_t *pid_out, int *pty_master_out);

int fc_wait_socket(const char *sockpath, pid_t pid, int timeout_sec);

#endif
