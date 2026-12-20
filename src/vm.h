#ifndef NANOVM_VM_H
#define NANOVM_VM_H

#include "preset.h"
#include <sys/types.h>

/* List VM names (malloc'd array of malloc'd strings). Returns count or -1. */
int nv_vm_list_names(char ***names_out);

int nv_vm_load(const char *name, NvConfig *cfg_out, char *vmdir_out, size_t vmdirsz);
int nv_vm_running_pid(const char *name); /* pid or 0 if not running */
int nv_vm_state(const char *name);       /* 0=stopped, 1=running, -1=missing */

/* Overrides for create/run (0/empty = inherit from preset). */
typedef struct {
    int vcpu;         /* 0 = inherit */
    int memory_mb;    /* 0 = inherit */
    char net[16];
    char tap[64];
    char agent[256];    /* comma-separated agent presets (create-time guest injection) */
    int dry_run;
} NvRunOpts;

int nv_vm_create(const char *name, const char *image, const NvRunOpts *opts);
int nv_vm_start(const char *name, int interactive, int dry_run);
int nv_vm_stop(const char *name, int force);
int nv_vm_restart(const char *name);
int nv_vm_kill(const char *name);
int nv_vm_remove(const char *name, int force);
/* Secure-erase one VM (overwrite disk/snapshots/logs, then remove).
 * A running VM needs force=1. Clones are separate copies, not erased. */
int nv_vm_wipe(const char *name, int force);
int nv_vm_wipe_all_vms(void);
/* Permanence: copy the VM's kernel/initrd into its own dir (if they still
 * point at the source image) and rewrite vm.conf to the local basenames,
 * so the VM stays runnable after its image is removed. 0 = ok/local. */
int nv_vm_detach_from_image(const char *name);
int nv_vm_clone(const char *src, const char *dst);
int nv_vm_ps(int show_all, int format); /* format: 0=table, 1=quiet(names), 2=json */
int nv_vm_inspect(const char *name);
int nv_vm_logs(const char *name, int follow, int tail_lines); /* tail_lines<=0: all */
int nv_vm_console(const char *name); /* follow serial.log, q/Ctrl-C to leave */
int nv_vm_ssh(const char *name, const char *remote_cmd); /* remote_cmd NULL = interactive */
int nv_vm_snapshot_create(const char *vm, const char *snap);
int nv_vm_snapshot_list(const char *vm);
int nv_vm_snapshot_restore(const char *vm, const char *snap, const char *as_name);
/* New stopped VM whose disk is the snapshot-time rootfs copy (cold
 * boot from it; memory state is not resumed — that is restore's job). */
int nv_vm_snapshot_fork(const char *vm, const char *snap, const char *new_name);
int nv_vm_snapshot_delete(const char *vm, const char *snap);
int nv_vm_snapshot_image(const char *vm);
/* Change a stopped VM's agent presets in place: re-injects the guest
 * env/CA files into its rootfs and updates vm.conf agent=. Empty list
 * clears the agents. The host proxy rules/secrets stay global. */
int nv_vm_agent_set(const char *name, const char *agents);

/* On-demand folder/file sharing with a running vsock-mode guest.
 * Nothing is shared by default; these run only when invoked. */
int nv_vm_share_push(const char *vm, const char *localpath, const char *guestdir);
int nv_vm_share_pull(const char *vm, const char *guestpath, const char *localpath);
int nv_vm_share_ls(const char *vm, const char *guestdir);

/* Docker-style exec in a running vsock VM via the share agent.
 * Returns the guest command's exit code (125 on transport failure). */
int nv_vm_exec(const char *name, char *const cmdargv[], int cmdargc);

/* Pump pty <-> terminal until guest exits or user hits Ctrl-C. */
int nv_vm_pump_console(int pty_master, pid_t fcpid);

#endif
