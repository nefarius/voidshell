/* instance.c -- PID file helpers and single-instance handoff */

#include "instance.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define PIDFILE_TMP_SUFFIX ".tmp"
#define TERMINATE_POLLS    25
#define TERMINATE_POLL_MS  200
#define MAX_CANDIDATES     16

int pidfile_read(const char *path)
{
    FILE *fp;
    int pid = -1;

    if (!path)
        return -1;
    fp = fopen(path, "r");
    if (!fp)
        return -1;
    if (fscanf(fp, "%d", &pid) != 1)
        pid = -1;
    fclose(fp);
    if (pid <= 1)
        return -1;
    return pid;
}

int pidfile_write(const char *path, int pid)
{
    char tmp[512];
    FILE *fp;
    int n;

    if (!path || pid <= 1)
        return -1;

    n = snprintf(tmp, sizeof(tmp), "%s%s", path, PIDFILE_TMP_SUFFIX);
    if (n < 0 || (size_t)n >= sizeof(tmp))
        return -1;

    fp = fopen(tmp, "w");
    if (fp) {
        int wrote = fprintf(fp, "%d\n", pid);
        int closed = fclose(fp);
        if (wrote > 0 && closed == 0 && rename(tmp, path) == 0)
            return 0;
        unlink(tmp);
    }

    fp = fopen(path, "w");
    if (!fp)
        return -1;
    if (fprintf(fp, "%d\n", pid) < 0) {
        fclose(fp);
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

int pidfile_remove_if_owned(const char *path, int my_pid)
{
    if (pidfile_read(path) != my_pid)
        return 0;
    return unlink(path) == 0 ? 1 : 0;
}

int is_voidshell_proc_name(const char *name)
{
    if (!name)
        return 0;
    return strcmp(name, VOIDSHELL_PROC_NAME) == 0
        || strcmp(name, VOIDSHELL_LEGACY_NAME) == 0;
}

struct find_name {
    int pid;
    char name[20];
    int found;
};

static int find_name_cb(int pid, const char *name, void *ctx)
{
    struct find_name *f = ctx;

    if (pid != f->pid)
        return 0;
    f->found = 1;
    if (name) {
        strncpy(f->name, name, sizeof(f->name) - 1);
        f->name[sizeof(f->name) - 1] = '\0';
    }
    return 1;
}

static int lookup_name(instance_list_fn list_procs, int pid, char *out, size_t out_size)
{
    struct find_name f;

    memset(&f, 0, sizeof(f));
    f.pid = pid;
    if (list_procs(find_name_cb, &f) < 0)
        return -1;
    if (!f.found)
        return 0;
    if (out && out_size > 0) {
        strncpy(out, f.name, out_size - 1);
        out[out_size - 1] = '\0';
    }
    return 1;
}

struct candidate {
    int pid;
    int from_pidfile;
};

struct collect {
    int my_pid;
    const char *self_name;
    struct candidate items[MAX_CANDIDATES];
    int count;
    int overflow;
};

static int already_collected(const struct collect *c, int pid)
{
    int i;

    for (i = 0; i < c->count; i++) {
        if (c->items[i].pid == pid)
            return 1;
    }
    return 0;
}

static void collect_pid(struct collect *c, int pid, int from_pidfile)
{
    if (pid <= 1 || pid == c->my_pid || already_collected(c, pid))
        return;
    if (c->count >= MAX_CANDIDATES) {
        c->overflow = 1;
        return;
    }
    c->items[c->count].pid = pid;
    c->items[c->count].from_pidfile = from_pidfile;
    c->count++;
}

static int collect_named_cb(int pid, const char *name, void *ctx)
{
    struct collect *c = ctx;

    if (name && c->self_name && strcmp(name, c->self_name) == 0)
        collect_pid(c, pid, 0);
    return 0;
}

static int process_gone(instance_signal_fn signal_pid, int pid)
{
    if (signal_pid(pid, 0) == 0)
        return 0;
    return errno == ESRCH;
}

static int wait_until_gone(instance_signal_fn signal_pid, instance_sleep_fn sleep_ms, int pid)
{
    int i;

    for (i = 0; i < TERMINATE_POLLS; i++) {
        if (process_gone(signal_pid, pid))
            return 1;
        sleep_ms(TERMINATE_POLL_MS);
    }
    return process_gone(signal_pid, pid);
}

/* 1 if pid is still a VoidShell target, 0 if it is gone or reused, -1 if listing failed. */
static int confirm_target(instance_list_fn list_procs, instance_signal_fn signal_pid, int pid,
                          const char *self_name, int from_pidfile)
{
    char name[20];
    int found;

    if (process_gone(signal_pid, pid))
        return 0;
    found = lookup_name(list_procs, pid, name, sizeof(name));
    if (found < 0)
        return -1;
    if (found == 0)
        return 0;
    if (self_name && strcmp(name, self_name) == 0)
        return 1;
    if (from_pidfile && is_voidshell_proc_name(name))
        return 1;
    return 0;
}

static int terminate_pid(int pid,
                         const char *self_name,
                         int from_pidfile,
                         instance_list_fn list_procs,
                         instance_signal_fn signal_pid,
                         instance_sleep_fn sleep_ms)
{
    int confirmed;

    confirmed = confirm_target(list_procs, signal_pid, pid, self_name, from_pidfile);
    if (confirmed <= 0)
        return confirmed;

    if (signal_pid(pid, SIGTERM) != 0) {
        if (errno == ESRCH)
            return 0;
        return -1;
    }

    if (wait_until_gone(signal_pid, sleep_ms, pid))
        return 0;

    confirmed = confirm_target(list_procs, signal_pid, pid, self_name, from_pidfile);
    if (confirmed <= 0)
        return confirmed;

    if (signal_pid(pid, SIGKILL) != 0) {
        if (errno == ESRCH)
            return 0;
        return -1;
    }

    sleep_ms(1000);
    return process_gone(signal_pid, pid) ? 0 : -1;
}

int instance_terminate_existing(const char *pidfile_path,
                                const char *self_name,
                                int my_pid,
                                instance_list_fn list_procs,
                                instance_signal_fn signal_pid,
                                instance_sleep_fn sleep_ms)
{
    struct collect c;
    int file_pid;
    char name[20];
    int found;
    int i;
    int rc = 0;

    if (!self_name || !list_procs || !signal_pid || !sleep_ms)
        return -1;

    memset(&c, 0, sizeof(c));
    c.my_pid = my_pid;
    c.self_name = self_name;

    if (list_procs(collect_named_cb, &c) < 0)
        return -1;

    file_pid = pidfile_read(pidfile_path);
    if (file_pid > 1 && file_pid != my_pid && !already_collected(&c, file_pid)) {
        found = lookup_name(list_procs, file_pid, name, sizeof(name));
        if (found > 0 && is_voidshell_proc_name(name))
            collect_pid(&c, file_pid, 1);
    }

    for (i = 0; i < c.count; i++) {
        if (terminate_pid(c.items[i].pid, self_name, c.items[i].from_pidfile,
                          list_procs, signal_pid, sleep_ms) != 0)
            rc = -1;
    }
    if (c.overflow)
        return -1;
    return rc;
}
