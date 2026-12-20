/* instance.h -- PID file helpers and single-instance handoff */
#ifndef INSTANCE_H
#define INSTANCE_H

#define VOIDSHELL_PID_PATH   "/data/voidshell/voidshell.pid"
#define VOIDSHELL_PROC_NAME  "voidshell.elf"
#define VOIDSHELL_LEGACY_NAME "payload.elf"

/* Read a pid (> 1) from path. Returns the pid, or -1 if missing or invalid. */
int pidfile_read(const char *path);

/* Atomically write pid to path via path.tmp + rename. Returns 0 or -1. */
int pidfile_write(const char *path, int pid);

/* Unlink path only when it still holds my_pid. Returns 1 if unlinked, 0 otherwise. */
int pidfile_remove_if_owned(const char *path, int my_pid);

/*
 * True for names a VoidShell instance may use: "voidshell.elf" after this
 * build names itself, or the loader's generic "payload.elf" from older builds.
 */
int is_voidshell_proc_name(const char *name);

typedef int (*instance_process_cb)(int pid, const char *name, void *ctx);
typedef int (*instance_list_fn)(instance_process_cb cb, void *ctx);
typedef int (*instance_signal_fn)(int pid, int sig);
typedef void (*instance_sleep_fn)(int ms);

/*
 * Stop every other VoidShell: processes named VOIDSHELL_PROC_NAME, plus a live
 * pid-file process whose name is VOIDSHELL_PROC_NAME or VOIDSHELL_LEGACY_NAME.
 * Re-checks the name, sends SIGTERM, waits up to 5 s, re-checks again, then SIGKILL.
 * Returns 0 when no other instance remains, -1 if a kill failed or more copies
 * were found than can be tracked.
 */
int instance_terminate_existing(const char *pidfile_path,
                                const char *self_name,
                                int my_pid,
                                instance_list_fn list_procs,
                                instance_signal_fn signal_pid,
                                instance_sleep_fn sleep_ms);

#endif /* INSTANCE_H */
