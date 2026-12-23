/*
 * logging.c — VoidShell debug and startup loggers
 *
 * Both log_debug() and log_startup() work identically except for the file
 * path and the line prefix:
 *
 *   debug.log   writes:  "[HH:MM:SS] <message>\n"
 *   startup.log writes:  "[HH:MM:SS] STARTUP: <message>\n"
 *
 * debug.log is rotated to debug.log.1 once it reaches 256 KB.
 * log_startup() still fsyncs; log_debug() only fflush()es.
 */

#include "logging.h"

#include <stdio.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <pthread.h>
#include <string.h>

#ifndef VOIDSHELL_LOGS_DIR
#define VOIDSHELL_LOGS_DIR "/data/voidshell/logs"
#endif
#define LOGS_DIR    VOIDSHELL_LOGS_DIR
#define DEBUG_LOG   LOGS_DIR "/debug.log"
#define DEBUG_LOG_1 LOGS_DIR "/debug.log.1"
#define STARTUP_LOG   LOGS_DIR "/startup.log"
#define STARTUP_LOG_1 LOGS_DIR "/startup.log.1"
#define DEBUG_LOG_MAX_BYTES (256 * 1024)

static pthread_mutex_t g_log_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_logs_dir_ready = 0;

static void ensure_logs_dir(void)
{
    if (g_logs_dir_ready)
        return;
    mkdir(LOGS_DIR, 0777);
    g_logs_dir_ready = 1;
}

static void rotate_log_if_needed(const char *path, const char *backup)
{
    struct stat st;
    if (stat(path, &st) != 0)
        return;
    if (st.st_size < DEBUG_LOG_MAX_BYTES)
        return;
    unlink(backup);
    rename(path, backup);
}

static void write_log_line(const char *path, const char *prefix,
                           const char *fmt, va_list ap, int do_fsync)
{
    char timebuf[64];
    time_t now;
    struct tm tm_buf;
    struct tm *tm_info;
    FILE *fp;
    int fd;

    ensure_logs_dir();

    fp = fopen(path, "a");
    if (!fp)
        return;

    now     = time(NULL);
    tm_info = localtime_r(&now, &tm_buf);
    if (tm_info)
        strftime(timebuf, sizeof(timebuf), "%H:%M:%S", tm_info);
    else
        snprintf(timebuf, sizeof(timebuf), "??:??:??");

    fprintf(fp, "[%s] ", timebuf);
    if (prefix)
        fputs(prefix, fp);

    vfprintf(fp, fmt, ap);
    fputc('\n', fp);
    fflush(fp);

    if (do_fsync) {
        fd = fileno(fp);
        fsync(fd);
    }

    fclose(fp);
}

void log_debug(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&g_log_mutex);
    rotate_log_if_needed(DEBUG_LOG, DEBUG_LOG_1);
    va_start(ap, fmt);
    write_log_line(DEBUG_LOG, NULL, fmt, ap, 0);
    va_end(ap);
    pthread_mutex_unlock(&g_log_mutex);
}

void log_startup(const char *fmt, ...)
{
    va_list ap;

    pthread_mutex_lock(&g_log_mutex);
    rotate_log_if_needed(STARTUP_LOG, STARTUP_LOG_1);
    va_start(ap, fmt);
    write_log_line(STARTUP_LOG, "STARTUP: ", fmt, ap, 1);
    va_end(ap);
    pthread_mutex_unlock(&g_log_mutex);
}

void log_clear_debug(void)
{
    FILE *fp;

    pthread_mutex_lock(&g_log_mutex);
    ensure_logs_dir();
    fp = fopen(DEBUG_LOG, "w");
    if (fp)
        fclose(fp);
    pthread_mutex_unlock(&g_log_mutex);
}

void log_lock(void)
{
    pthread_mutex_lock(&g_log_mutex);
}

void log_unlock(void)
{
    pthread_mutex_unlock(&g_log_mutex);
}
