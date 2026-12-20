#ifndef NANOVM_PRESET_H
#define NANOVM_PRESET_H

#include <stddef.h>

/* One config struct is used for both preset.conf (image bundle) and
 * vm.conf (per-VM instance). Format: key=value lines, '#' comments.
 * No JSON library needed; the future API (nanovm pull) will serve this
 * exact format. */
typedef struct {
    char name[65];
    char image[65];        /* vm.conf only: source image */
    char created[40];      /* vm.conf only */
    char description[256];
    char arch[32];
    char kernel[1024];     /* relative to bundle dir, or absolute */
    char initrd[1024];
    char rootfs[1024];
    int vcpu;
    int memory_mb;
    char cmdline[1024];
    char net[16];          /* none | proxy | tap */
    char tap[64];
    char host_ip[64];
    char guest_ip[64];
    int proxy_port;
    int ssh_port;
    char ssh_user[64];
    char agent[256];     /* vm.conf only: comma-separated agent presets, e.g. claude-code,codex */
} NvConfig;

void nv_config_defaults(NvConfig *c);
int nv_config_parse_file(const char *path, NvConfig *c);
int nv_config_write_file(const char *path, const NvConfig *c);

/* Resolve kernel/rootfs field against bundle dir if relative. Writes
 * absolute (or joined) path into out. */
void nv_config_resolve(const char *bundle_dir, const char *field, char *out, size_t outsz);

/* Validate values (and files if require_files). Error text into err. */
int nv_config_validate(const NvConfig *c, const char *bundle_dir, int require_files,
                       char *err, size_t errsz, int *warnings);

int nv_preset_init(const char *folder, const char *name);      /* scaffold a bundle */
int nv_preset_import(const char *srcdir, const char *name_override, int allow_missing);
int nv_preset_export(const char *name, const char *destdir);
/* wipe=1 secure-erases the image files instead of a plain unlink.
 * Either way, VMs created from the image keep their own copies and
 * remain runnable (their kernel/initrd are localized first). */
int nv_preset_remove(const char *name, int wipe);
int nv_preset_list_names(char ***names_out); /* caller frees strings + array */
int nv_preset_list(void);
int nv_preset_show(const char *name);

#endif
