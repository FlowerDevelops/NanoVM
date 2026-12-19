#ifndef NANOVM_UTIL_H
#define NANOVM_UTIL_H

#define _GNU_SOURCE 1

#include <stddef.h>
#include <sys/types.h>

void *nv_xmalloc(size_t n);
void *nv_xrealloc(void *p, size_t n);
char *nv_xstrdup(const char *s);
char *nv_xstrndup(const char *s, size_t n);

/* Storage roots (static buffers, computed once).
 * NANOVM_HOME, else $XDG_DATA_HOME/nanovm, else ~/.local/share/nanovm */
const char *nv_home(void);
const char *nv_config_dir(void); /* NANOVM_CONFIG, else XDG_CONFIG_HOME/nanovm, else ~/.config/nanovm */

char *nv_path_join(const char *a, const char *b);
char *nv_images_dir(void);       /* $HOME/images/<name>/... */
char *nv_vms_dir(void);          /* $HOME/vms/<name>/... */
char *nv_image_dir(const char *name);
char *nv_vm_dir(const char *name);
char *nv_firecracker_path(void); /* NANOVM_FIRECRACKER, else searched in PATH, else "firecracker" */

int nv_mkdir_p(const char *path);
int nv_exists(const char *path);
int nv_is_dir(const char *path);
int nv_is_exec(const char *path);

/* Read whole file (NUL-terminated). Returns 0 on success. */
int nv_read_file(const char *path, char **out, size_t *len_out);
int nv_write_file(const char *path, const char *data);

/* Copy with reflink (FICLONE) -> copy_file_range -> plain copy. 0 on success. */
int nv_copy_file(const char *src, const char *dst);
/* Recursive copy of regular files/dirs. Skips runtime/secret files. */
int nv_copy_tree(const char *src, const char *dst);
int nv_remove_tree(const char *path);
/* Secure erase: overwrite every regular file's allocated extents with
 * zeros + fsync, then remove the tree. Symlinks are unlinked, never
 * followed. 0 on success. (Best effort: SSDs/CoW filesystems and
 * snapshots taken outside NanoVM are outside this guarantee.) */
int nv_wipe_tree(const char *path);
int nv_wipe_file(const char *path);
int nv_fsync_dir(const char *path);

int nv_pid_alive(pid_t pid);
/* 1 if /proc/<pid>/cmdline contains both substrings (NULL = skip that
 * one). Used to avoid killing a recycled pid after a host reboot. */
int nv_pid_cmdline_has(pid_t pid, const char *needle_a, const char *needle_b);
int nv_valid_name(const char *s);
char *nv_trim(char *s); /* in-place trim, returns pointer inside s */
void nv_lower(char *s);

long long nv_file_size(const char *path);
const char *nv_now_iso(char *buf, size_t bufsz); /* YYYY-MM-DDTHH:MM:SS */

#endif
