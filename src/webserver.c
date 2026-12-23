/*
 * webserver.c -- VoidShell HTTP REST server and PKG install server
 *
 * REST server (port 7007):
 *   GET  /               -> serve_dashboard (index.html from /data/voidshell/www/)
 *   GET  /index.html     -> serve_dashboard
 *   GET  /assets/icon/:id  -> serve icon0.png from /user/appmeta/<id>/
 *   GET  /assets/pic/:id   -> serve pic0.png  from /user/appmeta/<id>/
 *   GET  /api/stats        -> JSON: cpu/soc temps, uptime, active game, running app, counts, firmware
 *   GET  /api/library      -> JSON: full installed app library
 *   GET  /api/payloads     -> JSON: .elf/.bin files in /data/voidshell/payloads/
 *   GET  /api/config_raw   -> raw text: /data/voidshell/config.ini
 *   GET  /api/logs         -> last 64KB of debug.log
 *   GET  /api/logs/clear   -> truncate debug.log
 *   POST /api/logs/clear   -> truncate debug.log
 *   POST /api/send_payload -> send ELF payload to 127.0.0.1:9021
 *   GET  /api/processes    -> JSON: running processes (pid, name)
 *   POST /api/kill         -> SIGKILL the process whose pid is the body
 *   POST /api/launch       -> queue g_cmd_launch_id, or wait=1 to confirm
 *   POST /api/rescan       -> set g_cmd_rescan
 *   POST /api/pause        -> toggle g_paused
 *   POST /api/repair       -> trigger_repair()
 *   POST /api/save_ini     -> overwrite config.ini + reload
 *   POST /api/cache/save   -> save a PNG to /data/voidshell/cache/
 *   GET  /api/images       -> JSON: currently mounted images (image_cache)
 *   POST /api/images/unmount -> unmount image by source path (body = path)
 *
 * PKG server (port 9200):
 *   POST /upload               -> upload PKG file, start install
 *   GET  /status               -> current install status string
 *   GET  /list                 -> JSON: available PKG files
 *   POST /install_existing     -> install PKG already on device
 *   POST /api/install_url      -> install PKG from URL
 *   POST /delete               -> delete a PKG file
 *   OPTIONS *                  -> CORS preflight
 */

#include "webserver.h"
#include "http_util.h"
#include "types.h"
#include "logging.h"
#include "utils.h"
#include "kernel.h"
#include "install.h"
#include "sentinel.h"
#include "config.h"
#include "image_mount.h"
#include "main.h"
#include "ps5_sdk.h"
#include "launch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <pthread.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <time.h>
#include <stdarg.h>
#include <ctype.h>
#include <stdbool.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <strings.h>

/* ============================================================
 * Global PKG server state
 * ============================================================ */
char g_pkg_status_log[0x400]   = {0};
char g_pkg_list_json[0x3e800]  = {0};

/* ============================================================
 * Default scan paths (from binary data at 0x238078 area)
 * The NULL-terminated list of paths scanned for homebrew apps.
 * ============================================================ */
const char *DEFAULT_SCAN_PATHS[] = {
    "/data/etaHEN/homebrew",
    "/mnt/ext0/etaHEN/homebrew",
    "/mnt/usb3/etaHEN/games",
    "/user/homebrew/lib",
    NULL
};

/* ============================================================
 * pkg_log  (addr 0x105c00)
 * ============================================================
 * Write to g_pkg_status_log AND append to /user/data/void_install.log.
 */
static pthread_mutex_t g_pkg_log_mutex = PTHREAD_MUTEX_INITIALIZER;

#define PKG_INSTALL_LOG     "/user/data/void_install.log"
#define PKG_INSTALL_LOG_1   "/user/data/void_install.log.1"
#define PKG_INSTALL_LOG_MAX (256 * 1024)

void pkg_log(const char *fmt, ...)
{
    char       msg[1024];
    char       timebuf[64];
    time_t     now;
    struct tm  tm_buf;
    struct tm *tm_info;
    struct stat st;
    FILE      *fp;
    va_list    ap;

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_pkg_mutex);
    strncpy(g_pkg_status_log, msg, sizeof(g_pkg_status_log) - 1);
    g_pkg_status_log[sizeof(g_pkg_status_log) - 1] = '\0';
    pthread_mutex_unlock(&g_pkg_mutex);

    pthread_mutex_lock(&g_pkg_log_mutex);
    if (stat(PKG_INSTALL_LOG, &st) == 0 && st.st_size >= PKG_INSTALL_LOG_MAX) {
        unlink(PKG_INSTALL_LOG_1);
        rename(PKG_INSTALL_LOG, PKG_INSTALL_LOG_1);
    }
    fp = fopen(PKG_INSTALL_LOG, "a");
    if (fp) {
        now = time(NULL);
        tm_info = localtime_r(&now, &tm_buf);
        if (tm_info)
            strftime(timebuf, sizeof(timebuf), "%H:%M:%S", tm_info);
        else
            snprintf(timebuf, sizeof(timebuf), "??:??:??");
        fprintf(fp, "[%s] %s\n", timebuf, msg);
        fclose(fp);
    }
    pthread_mutex_unlock(&g_pkg_log_mutex);
}

static pthread_mutex_t g_web_lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_web_mutex           = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int     g_web_stop            = 0;
static _Atomic int     g_pkg_stop            = 0;
static int             g_web_listen_fd       = -1;
static int             g_pkg_listen_fd       = -1;
static int             g_web_thread_running  = 0;
static int             g_pkg_thread_running  = 0;
static pthread_t       g_tid_pkg;

static int pkgserver_bind(void);

static int bind_with_retry(int (*bind_fn)(void), int attempts, int delay_ms)
{
    int i;
    int last_errno = 0;

    if (attempts < 1)
        attempts = 1;
    for (i = 0; i < attempts && atomic_load(&g_running); i++) {
        if (bind_fn() == 0)
            return 0;
        last_errno = errno;
        if (i + 1 < attempts) {
            int rem = delay_ms;
            while (rem > 0 && atomic_load(&g_running)) {
                int slice = rem > 100 ? 100 : rem;
                usleep((useconds_t)slice * 1000);
                rem -= slice;
            }
        }
    }
    errno = last_errno ? last_errno : ECANCELED;
    return -1;
}

void webserver_request_stop(void)
{
    atomic_store(&g_web_stop, 1);
    atomic_store(&g_pkg_stop, 1);
    pthread_mutex_lock(&g_web_mutex);
    if (g_web_listen_fd >= 0)
        shutdown(g_web_listen_fd, SHUT_RDWR);
    if (g_pkg_listen_fd >= 0)
        shutdown(g_pkg_listen_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_web_mutex);
    wake_main_loop();
}

static void stop_web_thread_locked(void)
{
    atomic_store(&g_web_stop, 1);
    pthread_mutex_lock(&g_web_mutex);
    if (g_web_listen_fd >= 0)
        shutdown(g_web_listen_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_web_mutex);

    if (g_web_thread_running) {
        pthread_join(g_tid_webserver, NULL);
        g_web_thread_running = 0;
    }

    pthread_mutex_lock(&g_web_mutex);
    if (g_web_listen_fd >= 0) {
        close(g_web_listen_fd);
        g_web_listen_fd = -1;
    }
    pthread_mutex_unlock(&g_web_mutex);
}

static void stop_pkg_thread_locked(void)
{
    atomic_store(&g_pkg_stop, 1);
    pthread_mutex_lock(&g_web_mutex);
    if (g_pkg_listen_fd >= 0)
        shutdown(g_pkg_listen_fd, SHUT_RDWR);
    pthread_mutex_unlock(&g_web_mutex);

    if (g_pkg_thread_running) {
        pthread_join(g_tid_pkg, NULL);
        g_pkg_thread_running = 0;
    }

    pthread_mutex_lock(&g_web_mutex);
    if (g_pkg_listen_fd >= 0) {
        close(g_pkg_listen_fd);
        g_pkg_listen_fd = -1;
    }
    pthread_mutex_unlock(&g_web_mutex);
}

static int start_web_thread_locked(int attempts, int delay_ms)
{
    int rc;

    if (g_web_thread_running)
        return 0;

    atomic_store(&g_web_stop, 0);
    if (bind_with_retry(webserver_bind, attempts, delay_ms) != 0) {
        log_debug("REST: bind port %d failed (%s)", WEBSERVER_PORT, strerror(errno));
        return -1;
    }

    rc = pthread_create(&g_tid_webserver, NULL, thread_web_server, NULL);
    if (rc != 0) {
        pthread_mutex_lock(&g_web_mutex);
        if (g_web_listen_fd >= 0) {
            close(g_web_listen_fd);
            g_web_listen_fd = -1;
        }
        pthread_mutex_unlock(&g_web_mutex);
        log_debug("REST: thread_web_server start failed (%d)", rc);
        return -1;
    }

    g_web_thread_running = 1;
    return 0;
}

static int start_pkg_thread_locked(int attempts, int delay_ms)
{
    int rc;

    if (g_pkg_thread_running)
        return 0;

    atomic_store(&g_pkg_stop, 0);
    if (bind_with_retry(pkgserver_bind, attempts, delay_ms) != 0) {
        log_debug("PKG: bind port %d failed (%s)", PKGSERVER_PORT, strerror(errno));
        return -1;
    }

    rc = pthread_create(&g_tid_pkg, NULL, thread_pkg_server, NULL);
    if (rc != 0) {
        pthread_mutex_lock(&g_web_mutex);
        if (g_pkg_listen_fd >= 0) {
            close(g_pkg_listen_fd);
            g_pkg_listen_fd = -1;
        }
        pthread_mutex_unlock(&g_web_mutex);
        log_debug("PKG: thread_pkg_server start failed (%d)", rc);
        return -1;
    }

    g_pkg_thread_running = 1;
    return 0;
}

int webserver_start_rest(void)
{
    int rc;

    pthread_mutex_lock(&g_web_lifecycle_mutex);
    rc = start_web_thread_locked(1, 0);
    pthread_mutex_unlock(&g_web_lifecycle_mutex);
    return rc;
}

int webserver_start_pkg(void)
{
    int rc;

    pthread_mutex_lock(&g_web_lifecycle_mutex);
    rc = start_pkg_thread_locked(1, 0);
    pthread_mutex_unlock(&g_web_lifecycle_mutex);
    return rc;
}

void webserver_shutdown(void)
{
    webserver_request_stop();
    pthread_mutex_lock(&g_web_lifecycle_mutex);
    stop_web_thread_locked();
    stop_pkg_thread_locked();
    pthread_mutex_unlock(&g_web_lifecycle_mutex);
}

/* ============================================================
 * restart_webserver  (addr 0x1012d0)
 * ============================================================ */
void restart_webserver(void)
{
    int web_ok = 1;
    int pkg_ok = 1;

    pthread_mutex_lock(&g_web_lifecycle_mutex);
    if (!atomic_load(&g_running)) {
        pthread_mutex_unlock(&g_web_lifecycle_mutex);
        return;
    }

    log_debug("REST: Restarting webserver service...");

    stop_web_thread_locked();
    stop_pkg_thread_locked();

    if (!atomic_load(&g_running)) {
        pthread_mutex_unlock(&g_web_lifecycle_mutex);
        return;
    }

    detect_local_ip();

    if (g_enable_web_server && start_web_thread_locked(10, 500) != 0)
        web_ok = 0;
    if (start_pkg_thread_locked(10, 500) != 0)
        pkg_ok = 0;

    pthread_mutex_unlock(&g_web_lifecycle_mutex);

    if (!atomic_load(&g_running))
        return;

    if (web_ok && pkg_ok) {
        log_debug("REST: Webserver is back online");
        notify_system("Webserver back online");
    } else {
        log_debug("REST: Webserver restart FAILED (rest=%d pkg=%d)", web_ok, pkg_ok);
    }
}

/* ============================================================
 * CORS response helper  (addr 0x106040)
 * ============================================================ */
#define CORS_HEADERS \
    "Access-Control-Allow-Origin: *\r\n" \
    "Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n" \
    "Access-Control-Allow-Headers: Content-Type, Content-Length, X-File-Name\r\n"

void send_cors_response(int sock, const char *status, const char *content_type,
                        const char *body)
{
    int code = 200;
    if (status && status[0] == '4' && status[1] == '0' && status[2] == '0')
        code = 400;
    else if (status && strncmp(status, "404", 3) == 0)
        code = 404;
    else if (status && strncmp(status, "413", 3) == 0)
        code = 413;
    else if (status && status[0] == '5')
        code = 500;
    send_http_response(sock, code, content_type, body, (long)strlen(body), 1, 1);
}

/* ============================================================
 * send_response  (addr 0x107130)
 * ============================================================ */
void send_response(int sock, const char *content_type, const char *body,
                   long body_len, int no_cache)
{
    char header[1024];
    const char *cache_ctrl = no_cache
        ? "no-cache, no-store, must-revalidate"
        : "public, max-age=3600";

    snprintf(header, sizeof(header),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %ld\r\n"
             "Connection: close\r\n"
             "Cache-Control: %s\r\n\r\n",
             content_type, body_len, cache_ctrl);

    send_all(sock, header, strlen(header));
    send_all(sock, body, (size_t)body_len);
}

/* Builds the /api/processes array; names are reduced to printable ASCII with " and \ escaped. */
struct proc_json {
    char *buf;
    int   pos;
    int   cap;
    int   count;
};

static int proc_json_cb(int pid, const char *name, void *ctx)
{
    struct proc_json *pj = ctx;
    char esc[48];
    int  n = 0;

    for (; *name && n < (int)sizeof(esc) - 2; name++) {
        unsigned char c = (unsigned char)*name;
        if (c < 0x20 || c > 0x7e) continue;
        if (c == '"' || c == '\\') esc[n++] = '\\';
        esc[n++] = (char)c;
    }
    esc[n] = '\0';

    if (pj->cap - pj->pos < 128) return 1; /* keep room for the closing brackets */
    pj->pos += snprintf(pj->buf + pj->pos, pj->cap - pj->pos,
                        "%s{\"pid\":%d,\"name\":\"%s\"}", pj->count ? "," : "", pid, esc);
    pj->count++;
    return 0;
}

/* ============================================================
 * serve_dashboard  (addr 0x1071d0)
 * ============================================================
 * Serve /data/voidshell/www/index.html.
 * If the file is missing, serve a built-in recovery page.
 */
void serve_dashboard(int sock)
{
    char   path[1024];
    char   header[1024];
    FILE  *fp;
    long   sz;
    char  *buf;

    static const char RECOVERY_HTML[] =
        "<html><body style='background:#111;color:#fff;"
        "font-family:sans-serif;text-align:center;padding-top:50px;'>"
        "<h1>VoidShell Recovery</h1>"
        "<p>Dashboard not found at: /data/voidshell/www/index.html</p>"
        "</body></html>";

    snprintf(path, sizeof(path), "%s/index.html", "/data/voidshell/www");
    fp = fopen(path, "rb");

    if (!fp) {
        snprintf(header, sizeof(header),
                 "HTTP/1.1 200 OK\r\n"
                 "Content-Type: text/html\r\n"
                 "Content-Length: %zu\r\n"
                 "Connection: close\r\n"
                 "Cache-Control: no-cache, no-store, must-revalidate\r\n\r\n",
                 strlen(RECOVERY_HTML));
        send_all(sock, header, strlen(header));
        send_all(sock, RECOVERY_HTML, strlen(RECOVERY_HTML));
        return;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        return;
    }
    sz = ftell(fp);
    if (sz < 0 || sz > (8 * 1024 * 1024) || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        return;
    }
    buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(fp);
        send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        return;
    }
    if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        return;
    }
    buf[sz] = '\0';
    fclose(fp);

    send_http_response(sock, 200, "text/html", buf, sz, 1, 0);
    free(buf);
}

/* ============================================================
 * serve_asset  (addr 0x107370)
 * ============================================================
 * Serve icon0.png or pic0.png from /user/appmeta/<title_id>/.
 * Falls back to /data/voidshell/cache/<title_id>.png for pic0.
 */
void serve_asset(int sock, const char *title_id, const char *asset_type)
{
    char   path[1024];
    char   header[512];
    FILE  *fp;
    long   sz;
    char   buf[8192];
    size_t n;

    /* Determine path */
    if (strcmp(asset_type, "pic") == 0) {
        /* Try cache first */
        snprintf(path, sizeof(path), "/data/voidshell/cache/%s.png", title_id);
        if (access(path, F_OK) != 0)
            snprintf(path, sizeof(path), "/user/appmeta/%s/pic0.png", title_id);
    } else {
        snprintf(path, sizeof(path), "/user/appmeta/%s/icon0.png", title_id);
    }

    fp = fopen(path, "rb");
    if (!fp) {
        send_http_response(sock, 404, "text/plain", "Not Found", 9, 1, 0);
        return;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        return;
    }
    sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        return;
    }

    snprintf(header, sizeof(header),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: image/png\r\n"
             "Content-Length: %ld\r\n"
             "Connection: close\r\n"
             "Cache-Control: public, max-age=3600\r\n\r\n",
             sz);
    send_all(sock, header, strlen(header));

    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if (send_all(sock, buf, n) != 0)
            break;
    }

    fclose(fp);
}

/* ============================================================
 * refresh_library  (addr 0x102480)
 * ============================================================
 * Rebuild g_library[] by scanning /user/app/ (PS5 apps) and
 * /user/appmeta/ (PS4 apps installed via appmeta).
 */
void refresh_library(void)
{
    DIR           *dir;
    struct dirent *entry;
    game_info_t gi;
    long idx = 0;

    pthread_mutex_lock(&g_lib_mutex);

    memset(g_library, 0, sizeof(g_library));
    g_stat_ps5 = 0;
    g_stat_ps4 = 0;

    /* Scan /user/app/ for PS5 (PPSA) and PS4 (CUSA) apps */
    dir = opendir("/user/app");
    if (dir) {
        while ((entry = readdir(dir)) != NULL && idx < LIBRARY_MAX_ENTRIES) {
            char app_path[1024];
            library_entry_t *slot = &g_library[idx];
            int is_ps5;

            if (entry->d_name[0] == '.') continue;
            if (strncmp(entry->d_name, "PPSA", 4) != 0 &&
                strncmp(entry->d_name, "CUSA", 4) != 0)
                continue;

            is_ps5 = (strncmp(entry->d_name, "PPSA", 4) == 0);
            snprintf(app_path, sizeof(app_path), "/user/app/%s", entry->d_name);

            memset(&gi, 0, sizeof(gi));
            if (get_game_info_extended(app_path, &gi) != 0) {
                strncpy(slot->titleId, entry->d_name, sizeof(slot->titleId) - 1);
                strncpy(slot->titleName, entry->d_name, sizeof(slot->titleName) - 1);
                strncpy(slot->contentVersion, "01.00", sizeof(slot->contentVersion) - 1);
            } else {
                strncpy(slot->titleId, gi.titleId, sizeof(slot->titleId) - 1);
                strncpy(slot->titleName, gi.titleName, sizeof(slot->titleName) - 1);
                strncpy(slot->contentVersion, gi.contentVersion, sizeof(slot->contentVersion) - 1);
                strncpy(slot->regionCode, gi.regionCode, sizeof(slot->regionCode) - 1);
            }
            memcpy(slot->type, is_ps5 ? "PS5" : "PS4", 4);
            snprintf(slot->fullPath, sizeof(slot->fullPath), "/user/app/%s", entry->d_name);
            slot->exists = 1;

            if (is_ps5) g_stat_ps5++;
            else        g_stat_ps4++;
            idx++;
        }
        closedir(dir);
    }

    /* Scan /user/appmeta/ for additional entries (homebrew installed via appmeta) */
    dir = opendir("/user/appmeta");
    if (dir) {
        while ((entry = readdir(dir)) != NULL && idx < LIBRARY_MAX_ENTRIES) {
            library_entry_t *slot = &g_library[idx];

            if (entry->d_name[0] == '.') continue;
            if (strncmp(entry->d_name, "NPXS", 4) != 0 &&
                strncmp(entry->d_name, "PPSB", 4) != 0)
                continue;

            strncpy(slot->titleId, entry->d_name, sizeof(slot->titleId) - 1);
            memcpy(slot->type, "PS4", 4);
            strncpy(slot->titleName, entry->d_name, sizeof(slot->titleName) - 1);
            strncpy(slot->contentVersion, "01.00", sizeof(slot->contentVersion) - 1);
            strncpy(slot->regionCode, entry->d_name, 4);
            slot->regionCode[4] = '\0';
            snprintf(slot->fullPath, sizeof(slot->fullPath),
                     "/user/appmeta/%s", entry->d_name);
            slot->exists = 1;

            g_stat_ps4++;
            idx++;
        }
        closedir(dir);
    }

    g_lib_count = g_stat_total = (int)idx;

    pthread_mutex_unlock(&g_lib_mutex);
}

/* ============================================================
 * process_path  (addr 0x102030)
 * ============================================================
 * Scan one directory for homebrew apps and call mount_and_install().
 * Maintains a simple path cache to avoid re-processing.
 */
void process_path(const char *dir_path)
{
    DIR           *dir;
    struct dirent *entry;
    char           app_path[1024];
    game_info_t gi;

    if (g_security_trip) return;

    dir = opendir(dir_path);
    if (!dir) return;

    while ((entry = readdir(dir)) != NULL) {
        char   hist_path[1024];
        char   user_app_path[1024];
        long   ci;
        int    in_cache = 0;
        struct stat st;

        if (g_paused) break;
        if (entry->d_name[0] == '.') continue;

        snprintf(app_path, sizeof(app_path), "%s/%s", dir_path, entry->d_name);

        memset(&gi, 0, sizeof(gi));
        if (get_game_info_extended(app_path, &gi) != 0)
            continue;

        /* Check path cache */
        for (ci = 0; ci < PATH_CACHE_SLOTS; ci++) {
            if (path_cache[ci].valid != 0 &&
                strcmp(path_cache[ci].path, app_path) == 0) {
                in_cache = 1;

                /* Already cached: check if still mounted; if so, do DB patch only */
                snprintf(hist_path, sizeof(hist_path),
                         "/system_ex/app/%s/sce_sys/param.json", gi.titleId);
                if (access(hist_path, F_OK) == 0) {
                    snprintf(hist_path, sizeof(hist_path),
                             "/data/voidshell/history/%s", gi.titleId);
                    if (access(hist_path, F_OK) != 0) {
                        update_app_db(gi.titleId);
                        FILE *fp = fopen(hist_path, "w");
                        if (fp) { fputs(app_path, fp); fclose(fp); }
                    }
                }
                break;
            }
        }

        if (in_cache) continue;

        /* Check if already installed */
        snprintf(user_app_path, sizeof(user_app_path), "/user/app/%s", gi.titleId);
        int already_installed = (stat(user_app_path, &st) == 0);

        mount_and_install(app_path, gi.titleId, gi.titleName, already_installed);

        /* Add to cache */
        for (ci = 0; ci < PATH_CACHE_SLOTS; ci++) {
            if (path_cache[ci].valid == 0) {
                strncpy(path_cache[ci].path, app_path, PATH_CACHE_PATH - 1);
                path_cache[ci].path[PATH_CACHE_PATH - 1] = '\0';
                path_cache[ci].valid = 1;
                break;
            }
        }
    }

    closedir(dir);
}

/* ============================================================
 * scan_all_paths  (addr 0x1023f0)
 * ============================================================ */
void scan_all_paths(void)
{
    char (*custom_paths)[0x400] = NULL;
    int  custom_count = 0;
    int  i;

    /* Default scan paths */
    for (i = 0; DEFAULT_SCAN_PATHS[i] != NULL && atomic_load(&g_running); i++)
        process_path(DEFAULT_SCAN_PATHS[i]);

    /* Snapshot user-defined custom paths from config under mutex */
    custom_paths = calloc(MAX_CUSTOM_PATHS, sizeof(*custom_paths));
    if (!custom_paths)
        return;

    pthread_mutex_lock(&g_config_mutex);
    custom_count = g_custom_paths_count;
    if (custom_count < 0) custom_count = 0;
    if (custom_count > MAX_CUSTOM_PATHS) custom_count = MAX_CUSTOM_PATHS;
    for (i = 0; i < custom_count; i++) {
        strncpy(custom_paths[i], g_custom_paths[i], sizeof(custom_paths[i]) - 1);
        custom_paths[i][sizeof(custom_paths[i]) - 1] = '\0';
    }
    pthread_mutex_unlock(&g_config_mutex);

    for (i = 0; i < custom_count && atomic_load(&g_running); i++)
        process_path(custom_paths[i]);
    free(custom_paths);
}

/* ============================================================
 * launch_app_ps5
 * ============================================================
 * Launch a title ID via sceSystemServiceLaunchApp. The mutex keeps the
 * async main-loop path and a wait=1 worker from calling the SDK together.
 */
static pthread_mutex_t g_launch_sdk_mutex = PTHREAD_MUTEX_INITIALIZER;
static int             g_owns_user_service;
static pthread_mutex_t g_launch_mutex     = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_launch_tid;
static int             g_launch_busy;
static int             g_launch_joinable;

int launch_app_ps5(const char *title_id, unsigned int user_id)
{
    struct {
        unsigned int size;     /* 0x20 */
        unsigned int user_id;
        unsigned char pad[16];
        unsigned long long reserved;
    } params;
    int rc;

    memset(&params, 0, sizeof(params));
    params.size    = 0x20;
    params.user_id = user_id;

    pthread_mutex_lock(&g_launch_sdk_mutex);
    rc = sceSystemServiceLaunchApp(title_id, NULL, &params);
    pthread_mutex_unlock(&g_launch_sdk_mutex);
    return rc;
}

int ps5_get_foreground_user(int *user_id)
{
    int rc;

    pthread_mutex_lock(&g_launch_sdk_mutex);
    rc = launch_get_foreground_user(user_id, &g_owns_user_service,
                                    sceUserServiceGetForegroundUser, sceUserServiceInitialize);
    pthread_mutex_unlock(&g_launch_sdk_mutex);
    return rc;
}

void ps5_launch_shutdown(void)
{
    pthread_mutex_lock(&g_launch_sdk_mutex);
    if (g_owns_user_service) {
        sceUserServiceTerminate();
        g_owns_user_service = 0;
    }
    pthread_mutex_unlock(&g_launch_sdk_mutex);
}

static int ps5_launch_app(const char *title_id, unsigned int user_id)
{
    return launch_app_ps5(title_id, user_id);
}

static int ps5_get_running_app(char *out, size_t size)
{
    return get_running_app_title(out, size);
}

static void ps5_sleep_ms(int ms)
{
    if (ms > 0)
        usleep((useconds_t)ms * 1000);
}

static long long ps5_now_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int ps5_should_stop(void)
{
    return !atomic_load(&g_running) || atomic_load(&g_web_stop);
}

static const launch_ops_t ps5_launch_ops = {
    ps5_get_foreground_user,
    ps5_launch_app,
    ps5_get_running_app,
    ps5_sleep_ms,
    ps5_now_ms,
    ps5_should_stop,
};

struct launch_job {
    int sock;
    int timeout_ms;
    char title_id[0x20];
};

static void launch_join_finished(void)
{
    pthread_t tid;
    int join = 0;

    pthread_mutex_lock(&g_launch_mutex);
    if (g_launch_joinable && !g_launch_busy) {
        tid = g_launch_tid;
        g_launch_joinable = 0;
        join = 1;
    }
    pthread_mutex_unlock(&g_launch_mutex);
    if (join)
        pthread_join(tid, NULL);
}

static void launch_join_any(void)
{
    for (;;) {
        pthread_t tid;
        int join = 0;

        pthread_mutex_lock(&g_launch_mutex);
        if (g_launch_joinable) {
            tid = g_launch_tid;
            g_launch_joinable = 0;
            join = 1;
        } else if (!g_launch_busy) {
            pthread_mutex_unlock(&g_launch_mutex);
            return;
        }
        pthread_mutex_unlock(&g_launch_mutex);
        if (join) {
            pthread_join(tid, NULL);
            pthread_mutex_lock(&g_launch_mutex);
            g_launch_busy = 0;
            pthread_mutex_unlock(&g_launch_mutex);
            return;
        }
        usleep(1000);
    }
}

static void *thread_launch_worker(void *arg)
{
    struct launch_job *job = arg;
    launch_result_t result;
    char json[LAUNCH_JSON_CAP];
    int n;
    int status;

    launch_sync(job->title_id, job->timeout_ms, &ps5_launch_ops, &result);
    n = launch_format_json(&result, json, sizeof(json));
    status = launch_http_status(result.outcome);
    if (n > 0)
        send_http_response(job->sock, status, "application/json", json, n, 1, 0);
    else
        send_http_response(job->sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
    close(job->sock);
    free(job);

    pthread_mutex_lock(&g_launch_mutex);
    g_launch_busy = 0;
    pthread_mutex_unlock(&g_launch_mutex);
    return NULL;
}

/* ============================================================
 * send_payload  (addr 0x105a00)
 * ============================================================
 * Load a payload file from /data/voidshell/payloads/ and send
 * it to the local kernel exploit listener on port 15651 (0x3D23).
 */
int send_payload(const char *filename)
{
    char path[1024];
    FILE *fp;
    long  sz;
    char *buf;
    int   sock;
    struct sockaddr_in addr;
    struct timeval tv;
    int   ok = 0;

    snprintf(path, sizeof(path), "/data/voidshell/payloads/%s", filename);
    fp = fopen(path, "rb");
    if (!fp) return false;

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return false; }
    sz = ftell(fp);
    if (sz <= 0 || sz > (64 * 1024 * 1024) || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }
    buf = malloc((size_t)sz);
    if (!buf) { fclose(fp); return false; }
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        free(buf);
        fclose(fp);
        return false;
    }
    fclose(fp);

    sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { free(buf); return false; }

    tv.tv_sec = 10;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(ELFLDR_PORT);
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");

    if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
        send_all(sock, buf, (size_t)sz) == 0) {
        shutdown(sock, SHUT_WR);
        ok = 1;
    }

    close(sock);
    free(buf);
    return ok;
}

/* ============================================================
 * handle_pkg_upload_optimized  (addr 0x1060e0)
 * ============================================================
 * Handle multipart file upload for PKG files.
 * Receives the file incrementally, writes to /user/data/void_tmp/,
 * then spawns thread_installer_worker.
 */
static int write_all_fd(int fd, const char *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        off += (size_t)n;
    }
    return 0;
}

void handle_pkg_upload_optimized(int sock, char *request, int request_len)
{
    char       filename[256] = {0};
    char       tmp_path[512];
    long long  content_length = -1;
    char      *body_start;
    long long  bytes_written = 0;
    char      *tmp_buf;
    int        fd;
    http_request_t req;
    char       name_q[256];

    /* Handle OPTIONS preflight */
    if (strncmp(request, "OPTIONS", 7) == 0) {
        send_cors_response(sock, "200 OK", "text/plain", "");
        close(sock);
        return;
    }

    if (http_parse_request_line(request, &req) == 0 &&
        http_query_get(req.query, "name", name_q, sizeof(name_q)) == 0) {
        http_url_decode(name_q);
        strncpy(filename, name_q, sizeof(filename) - 1);
    }

    sanitize_filename(filename);
    if (!http_safe_filename(filename)) {
        pkg_log("Error: Invalid upload filename");
        send_cors_response(sock, "400 Bad Request", "text/plain", "Bad filename");
        close(sock);
        return;
    }

    body_start = strstr(request, "\r\n\r\n");
    if (!body_start ||
        http_parse_content_length_header(request, (size_t)(body_start - request),
                                         &content_length) != 0 ||
        content_length <= 0) {
        pkg_log("Error: Invalid Content-Length");
        send_cors_response(sock, "400 Bad Request", "text/plain", "Missing Size");
        close(sock);
        return;
    }
    body_start += 4;

    snprintf(tmp_path, sizeof(tmp_path), "%s/%s",
             "/user/data/void_tmp", filename);

    {
        double mb = (double)content_length / (1024.0 * 1024.0);
        pkg_log("Receiving: %s (%.2f MB)...", filename, mb);
    }

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0777);
    if (fd < 0) {
        pkg_log("Error: Cannot write to %s", tmp_path);
        send_cors_response(sock, "500 Internal Server Error", "text/plain", "Write Error");
        close(sock);
        return;
    }

    {
        long long initial_len = (long long)request_len - (long long)(body_start - request);
        if (initial_len > 0) {
            if (initial_len > content_length)
                initial_len = content_length;
            if (write_all_fd(fd, body_start, (size_t)initial_len) != 0) {
                close(fd);
                unlink(tmp_path);
                send_cors_response(sock, "500 Internal Server Error", "application/json",
                                   "{\"status\":\"fail\"}");
                close(sock);
                return;
            }
            bytes_written = initial_len;
        }
    }

    tmp_buf = malloc(512 * 1024);
    if (!tmp_buf) {
        close(fd);
        unlink(tmp_path);
        send_cors_response(sock, "500 Internal Server Error", "application/json",
                           "{\"status\":\"fail\"}");
        close(sock);
        return;
    }
    while (bytes_written < content_length &&
           atomic_load(&g_running) && !atomic_load(&g_pkg_stop)) {
        long long remaining = content_length - bytes_written;
        size_t want = remaining > (512 * 1024) ? (512 * 1024) : (size_t)remaining;
        ssize_t n;
        n = recv(sock, tmp_buf, want, 0);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;
        if (write_all_fd(fd, tmp_buf, (size_t)n) != 0) {
            bytes_written = -1;
            break;
        }
        bytes_written += n;
    }
    free(tmp_buf);
    close(fd);

    if (bytes_written < content_length) {
        unlink(tmp_path);
        pkg_log("Error: Upload truncated");
        send_cors_response(sock, "500 Internal Server Error", "application/json",
                           "{\"status\":\"fail\"}");
        close(sock);
        return;
    }

    chmod(tmp_path, 0777);
    pkg_log("Upload Complete. Triggering Install...");

    send_cors_response(sock, "200 OK", "application/json", "{\"status\":\"ok\"}");

    {
        pthread_t  tid;
        char      *path_copy = strdup(tmp_path);
        if (path_copy) {
            if (pthread_create(&tid, NULL, thread_installer_worker, path_copy) == 0)
                pthread_detach(tid);
            else
                free(path_copy);
        }
    }

    close(sock);
}

static void append_pkg_dir_entries(const char *dir_path, strbuf_t *sb, int *first)
{
    DIR           *dir;
    struct dirent *entry;
    struct stat    st;
    char           path[1024];

    dir = opendir(dir_path);
    if (!dir)
        return;

    while ((entry = readdir(dir)) != NULL) {
        char *ext;
        char  entry_buf[2560];
        strbuf_t eb;

        if (entry->d_name[0] == '.') continue;
        ext = strrchr(entry->d_name, '.');
        if (!ext || strcasecmp(ext, ".pkg") != 0) continue;

        snprintf(path, sizeof(path), "%s/%s", dir_path, entry->d_name);
        if (stat(path, &st) != 0) continue;

        strbuf_init(&eb, entry_buf, sizeof(entry_buf));
        if (!*first)
            strbuf_append(&eb, ",");
        strbuf_append(&eb, "{\"name\":\"");
        strbuf_append_json_escaped(&eb, entry->d_name);
        strbuf_append(&eb, "\",\"path\":\"");
        strbuf_append_json_escaped(&eb, path);
        strbuf_appendf(&eb, "\",\"size\":\"%.2f MB\"}",
                       (double)st.st_size / (1024.0 * 1024.0));
        if (eb.overflow || sb->len + eb.len + 3 > sb->cap)
            break;
        strbuf_append(sb, entry_buf);
        *first = 0;
    }
    closedir(dir);
}

/* ============================================================
 * scan_pkgs_to_json  (addr 0x106760)
 * ============================================================
 * Scan default and custom paths for .pkg files and build
 * g_pkg_list_json as a JSON array of objects.
 */
void scan_pkgs_to_json(void)
{
    static const char *PKG_SCAN_PATHS[] = {
        "/user/data/void_tmp",
        "/data/voidshell/payloads",
        "/mnt/usb3/etaHEN/games",
        "/mnt/ext0/etaHEN/homebrew",
        NULL
    };

    char   (*custom_paths)[0x400] = NULL;
    int      custom_count = 0;
    char    *tmp;
    int      first = 1;
    int      i;
    strbuf_t sb;

    tmp = malloc(sizeof(g_pkg_list_json));
    if (!tmp)
        return;

    custom_paths = calloc(MAX_CUSTOM_PATHS, sizeof(*custom_paths));
    if (custom_paths) {
        pthread_mutex_lock(&g_config_mutex);
        custom_count = g_custom_paths_count;
        if (custom_count < 0) custom_count = 0;
        if (custom_count > MAX_CUSTOM_PATHS) custom_count = MAX_CUSTOM_PATHS;
        for (i = 0; i < custom_count; i++) {
            strncpy(custom_paths[i], g_custom_paths[i], sizeof(custom_paths[i]) - 1);
            custom_paths[i][sizeof(custom_paths[i]) - 1] = '\0';
        }
        pthread_mutex_unlock(&g_config_mutex);
    }

    strbuf_init(&sb, tmp, sizeof(g_pkg_list_json));
    strbuf_append(&sb, "{\"files\":[");

    for (i = 0; PKG_SCAN_PATHS[i] != NULL; i++)
        append_pkg_dir_entries(PKG_SCAN_PATHS[i], &sb, &first);
    for (i = 0; i < custom_count; i++)
        append_pkg_dir_entries(custom_paths[i], &sb, &first);
    free(custom_paths);

    strbuf_append(&sb, "]}");

    pthread_mutex_lock(&g_pkg_mutex);
    memcpy(g_pkg_list_json, tmp, sb.len + 1);
    pthread_mutex_unlock(&g_pkg_mutex);
    free(tmp);
}

/* ============================================================
 * handle_client  (addr 0x107570)
 * ============================================================
 * Dispatch HTTP requests for the REST API server (port 7007).
 */
static void reply_json(int sock, int status, const char *json)
{
    send_http_response(sock, status, "application/json", json, (long)strlen(json), 1, 0);
}

static void copy_body_trim(const http_request_t *req, char *out, size_t out_size)
{
    size_t n = 0;
    if (!out_size)
        return;
    out[0] = '\0';
    if (!req->body)
        return;
    while (n + 1 < out_size && n < req->body_len) {
        char c = req->body[n];
        if (c == '\0')
            break;
        out[n++] = c;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\r' || out[n - 1] == '\n' || out[n - 1] == ' ' || out[n - 1] == '\t'))
        out[--n] = '\0';
    {
        size_t lead = 0;
        while (out[lead] == ' ' || out[lead] == '\t' || out[lead] == '\r' || out[lead] == '\n')
            lead++;
        if (lead > 0)
            memmove(out, out + lead, n - lead + 1);
    }
}

static int pkg_delete_allowed(const char *path)
{
    int i;
    if (http_path_is_pkg_in_scan_dir(path))
        return 1;
    pthread_mutex_lock(&g_config_mutex);
    for (i = 0; i < g_custom_paths_count; i++) {
        size_t dlen = strlen(g_custom_paths[i]);
        if (dlen > 0 && strncmp(path, g_custom_paths[i], dlen) == 0 &&
            (path[dlen] == '/' || (g_custom_paths[i][dlen - 1] == '/' && path[dlen] != '\0'))) {
            const char *ext = strrchr(path, '.');
            int ok = ext && strcasecmp(ext, ".pkg") == 0 && !strstr(path, "..");
            pthread_mutex_unlock(&g_config_mutex);
            return ok;
        }
    }
    pthread_mutex_unlock(&g_config_mutex);
    return 0;
}

void handle_client(int sock)
{
    char *request = NULL;
    size_t bytes_recv = 0;
    http_request_t req;
    int rc;
    char title_id_buf[32];
    int sock_handed_off = 0;

    http_configure_client(sock);
    rc = http_read_request(sock, &request, &bytes_recv, HTTP_MAX_BODY);
    if (rc != 0) {
        send_http_response(sock, rc, "text/plain", http_status_text(rc),
                           (long)strlen(http_status_text(rc)), 1, 0);
        close(sock);
        return;
    }
    if (http_parse_headers(request, bytes_recv, &req) != 0) {
        send_http_response(sock, 400, "text/plain", "Bad Request", 11, 1, 0);
        free(request);
        close(sock);
        return;
    }

    if (strcmp(req.method, "GET") == 0 &&
        (strcmp(req.path, "/") == 0 || strcmp(req.path, "/index.html") == 0)) {
        serve_dashboard(sock);
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 &&
        (strcmp(req.path, "/assets/icon") == 0 || strcmp(req.path, "/assets/pic") == 0)) {
        if (http_query_get(req.query, "id", title_id_buf, sizeof(title_id_buf)) != 0 ||
            !http_safe_title_id(title_id_buf)) {
            send_http_response(sock, 400, "text/plain", "Bad Request", 11, 1, 0);
            goto done;
        }
        serve_asset(sock, title_id_buf, strcmp(req.path, "/assets/pic") == 0 ? "pic" : "icon");
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/stats") == 0) {
        char json[1024];
        char uptime[64];
        char ip_copy[sizeof(g_ip_address)];
        char active_game[0x20];
        char running_app[0x20];
        char running_json[0x40];
        int running_rc;
        char state_str[8];
        char firmware[8];
        uint32_t fw;
        int cpu, soc;
        int total, ps5, ps4;
        int fan_active, fan_target, session_count;
        int paused;
        strbuf_t sb;

        pthread_mutex_lock(&g_stats_mutex);
        cpu = g_temp_cpu;
        soc = g_temp_soc;
        strncpy(uptime, g_sys_uptime, sizeof(uptime) - 1);
        uptime[sizeof(uptime) - 1] = '\0';
        memcpy(ip_copy, g_ip_address, sizeof(ip_copy));
        ip_copy[sizeof(ip_copy) - 1] = '\0';
        pthread_mutex_unlock(&g_stats_mutex);

        pthread_mutex_lock(&g_lib_mutex);
        total = g_stat_total;
        ps5 = g_stat_ps5;
        ps4 = g_stat_ps4;
        pthread_mutex_unlock(&g_lib_mutex);

        pthread_mutex_lock(&g_config_mutex);
        fan_active = g_fan_enabled;
        fan_target = g_fan_target_temp;
        pthread_mutex_unlock(&g_config_mutex);

        pthread_mutex_lock(&g_session_mutex);
        session_count = g_session_count;
        pthread_mutex_unlock(&g_session_mutex);

        paused = atomic_load(&g_paused);

        pthread_mutex_lock(&g_sentinel_mutex);
        strncpy(active_game, g_s_current_id, sizeof(active_game) - 1);
        active_game[sizeof(active_game) - 1] = '\0';
        memcpy(state_str, &g_s_current_state, 4);
        state_str[4] = '\0';
        pthread_mutex_unlock(&g_sentinel_mutex);

        running_rc = get_running_app_title(running_app, sizeof(running_app));
        if (running_rc < 0)
            snprintf(running_json, sizeof(running_json), "null");
        else {
            strbuf_t rj;
            strbuf_init(&rj, running_json, sizeof(running_json));
            strbuf_append(&rj, "\"");
            strbuf_append_json_escaped(&rj, running_rc == 1 ? running_app : "");
            strbuf_append(&rj, "\"");
        }

        fw = kernel_get_fw_version();
        snprintf(firmware, sizeof(firmware), "%02x.%02x",
                 (unsigned)((fw >> 24) & 0xFF), (unsigned)((fw >> 16) & 0xFF));

        strbuf_init(&sb, json, sizeof(json));
        strbuf_appendf(&sb,
                       "{\"total\":%d,\"ps5\":%d,\"ps4\":%d,\"cpu\":%d,\"soc\":%d,\"sys_uptime\":\"",
                       total, ps5, ps4, cpu, soc);
        strbuf_append_json_escaped(&sb, uptime);
        strbuf_append(&sb, "\",\"active_game\":\"");
        strbuf_append_json_escaped(&sb, active_game);
        strbuf_appendf(&sb, "\",\"running_app\":%s,\"state\":\"", running_json);
        strbuf_append_json_escaped(&sb, state_str);
        strbuf_appendf(&sb, "\",\"paused\":%s,\"ip\":\"", paused ? "true" : "false");
        strbuf_append_json_escaped(&sb, ip_copy);
        strbuf_appendf(&sb,
                       "\",\"fan_active\":%s,\"fan_target\":%d,\"session_count\":%d,\"version\":\"%s\",\"semver\":\"",
                       fan_active ? "true" : "false", fan_target, session_count,
                       VOIDSHELL_VERSION);
        strbuf_append_json_escaped(&sb, VOIDSHELL_SEMVER);
        strbuf_append(&sb, "\",\"firmware\":\"");
        strbuf_append_json_escaped(&sb, firmware);
        strbuf_append(&sb, "\"}");
        send_http_response(sock, 200, "application/json", json, (long)sb.len, 1, 0);
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/library") == 0) {
        char *json = malloc(0x20000);
        strbuf_t sb;
        int i;
        if (!json) {
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
            goto done;
        }
        strbuf_init(&sb, json, 0x20000);
        pthread_mutex_lock(&g_lib_mutex);
        strbuf_append(&sb, "{\"games\":[");
        for (i = 0; i < g_lib_count; i++) {
            const library_entry_t *slot = &g_library[i];
            char entry_buf[1024];
            strbuf_t eb;

            strbuf_init(&eb, entry_buf, sizeof(entry_buf));
            if (i > 0)
                strbuf_append(&eb, ",");
            strbuf_append(&eb, "{\"id\":\"");
            strbuf_append_json_escaped(&eb, slot->titleId);
            strbuf_append(&eb, "\",\"name\":\"");
            strbuf_append_json_escaped(&eb, slot->titleName);
            strbuf_append(&eb, "\",\"type\":\"");
            strbuf_append_json_escaped(&eb, slot->type);
            strbuf_append(&eb, "\",\"version\":\"");
            strbuf_append_json_escaped(&eb, slot->contentVersion);
            strbuf_append(&eb, "\",\"region\":\"");
            strbuf_append_json_escaped(&eb, slot->regionCode);
            strbuf_appendf(&eb, "\",\"exists\":%s}", slot->exists ? "true" : "false");
            if (eb.overflow || sb.len + eb.len + 3 > sb.cap)
                break;
            strbuf_append(&sb, entry_buf);
        }
        strbuf_append(&sb, "]}");
        pthread_mutex_unlock(&g_lib_mutex);
        send_http_response(sock, 200, "application/json", json, (long)sb.len, 1, 0);
        free(json);
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/payloads") == 0) {
        char *json = malloc(0x8000);
        DIR *dir;
        struct dirent *entry;
        int first = 1;
        strbuf_t sb;
        if (!json) {
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
            goto done;
        }
        strbuf_init(&sb, json, 0x8000);
        strbuf_append(&sb, "{\"files\":[");
        dir = opendir("/data/voidshell/payloads");
        if (dir) {
            while ((entry = readdir(dir)) != NULL) {
                char *ext;
                bool enabled = false;
                int delay = 0;
                int j;
                char entry_buf[768];
                strbuf_t eb;

                if (entry->d_name[0] == '.') continue;
                ext = strrchr(entry->d_name, '.');
                if (!ext) continue;
                if (strcasecmp(ext, ".elf") != 0 && strcasecmp(ext, ".bin") != 0)
                    continue;
                pthread_mutex_lock(&g_config_mutex);
                for (j = 0; j < g_autopayload_count; j++) {
                    if (strcmp(g_autopayloads[j].filename, entry->d_name) == 0) {
                        enabled = g_autopayloads[j].enabled;
                        delay = g_autopayloads[j].delayMs;
                        break;
                    }
                }
                pthread_mutex_unlock(&g_config_mutex);

                strbuf_init(&eb, entry_buf, sizeof(entry_buf));
                if (!first)
                    strbuf_append(&eb, ",");
                strbuf_append(&eb, "{\"name\":\"");
                strbuf_append_json_escaped(&eb, entry->d_name);
                strbuf_appendf(&eb, "\",\"enabled\":%s,\"delay\":%d}",
                               enabled ? "true" : "false", delay);
                if (eb.overflow || sb.len + eb.len + 3 > sb.cap)
                    break;
                strbuf_append(&sb, entry_buf);
                first = 0;
            }
            closedir(dir);
        }
        strbuf_append(&sb, "]}");
        send_http_response(sock, 200, "application/json", json, (long)sb.len, 1, 0);
        free(json);
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/send_payload") == 0) {
        char payload_name[256];
        bool ok;
        copy_body_trim(&req, payload_name, sizeof(payload_name));
        if (!http_safe_filename(payload_name)) {
            reply_json(sock, 400, "{\"status\":\"Failed\"}");
            goto done;
        }
        ok = send_payload(payload_name);
        reply_json(sock, 200, ok ? "{\"status\":\"Success\"}" : "{\"status\":\"Failed\"}");
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/repair") == 0) {
        trigger_repair();
        reply_json(sock, 200, "{\"status\":\"ok\"}");
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/launch") == 0) {
        char title[0x20];
        char json[LAUNCH_JSON_CAP];
        int wait = 0;
        int timeout_ms = LAUNCH_DEFAULT_TIMEOUT_MS;
        int n;

        copy_body_trim(&req, title, sizeof(title));
        if (!http_safe_title_id(title)) {
            n = launch_format_error_json("invalid title id", json, sizeof(json));
            if (n > 0)
                reply_json(sock, 400, json);
            goto done;
        }
        if (launch_parse_query(req.query, &wait, &timeout_ms) != 0) {
            n = launch_format_error_json("invalid query parameter", json, sizeof(json));
            if (n > 0)
                reply_json(sock, 400, json);
            goto done;
        }
        if (!wait) {
            pthread_mutex_lock(&g_cmd_mutex);
            strncpy(g_cmd_launch_id, title, sizeof(g_cmd_launch_id) - 1);
            g_cmd_launch_id[sizeof(g_cmd_launch_id) - 1] = '\0';
            pthread_mutex_unlock(&g_cmd_mutex);
            wake_main_loop();
            reply_json(sock, 200, "{\"status\":\"ok\"}");
            goto done;
        }

        launch_join_finished();
        pthread_mutex_lock(&g_launch_mutex);
        if (g_launch_busy) {
            pthread_mutex_unlock(&g_launch_mutex);
            n = launch_format_error_json("launch already in progress", json, sizeof(json));
            if (n > 0)
                reply_json(sock, 409, json);
            goto done;
        }
        g_launch_busy = 1;
        pthread_mutex_unlock(&g_launch_mutex);

        {
            struct launch_job *job = malloc(sizeof(*job));
            pthread_t tid;

            if (!job) {
                pthread_mutex_lock(&g_launch_mutex);
                g_launch_busy = 0;
                pthread_mutex_unlock(&g_launch_mutex);
                send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
                goto done;
            }
            job->sock = sock;
            job->timeout_ms = timeout_ms;
            strncpy(job->title_id, title, sizeof(job->title_id) - 1);
            job->title_id[sizeof(job->title_id) - 1] = '\0';
            if (pthread_create(&tid, NULL, thread_launch_worker, job) != 0) {
                free(job);
                pthread_mutex_lock(&g_launch_mutex);
                g_launch_busy = 0;
                pthread_mutex_unlock(&g_launch_mutex);
                send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
                goto done;
            }
            pthread_mutex_lock(&g_launch_mutex);
            g_launch_tid = tid;
            g_launch_joinable = 1;
            pthread_mutex_unlock(&g_launch_mutex);
            sock_handed_off = 1;
            goto done;
        }
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/rescan") == 0) {
        atomic_store(&g_cmd_rescan, 1);
        wake_main_loop();
        reply_json(sock, 200, "{\"status\":\"ok\"}");
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/pause") == 0) {
        int now_paused = atomic_fetch_xor(&g_paused, 1) ^ 1;
        notify_system("%s", now_paused ? "Scanner Paused" : "Scanner Resumed");
        reply_json(sock, 200, "{\"status\":\"ok\"}");
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/config_raw") == 0) {
        FILE *fp;
        char *buf = NULL;
        long sz = -1;
        int had_file = 0;
        int ok = 0;

        pthread_mutex_lock(&g_config_mutex);
        fp = fopen("/data/voidshell/config.ini", "r");
        if (fp) {
            had_file = 1;
            if (fseek(fp, 0, SEEK_END) == 0) {
                sz = ftell(fp);
                if (sz >= 0 && sz <= (1024 * 1024) && fseek(fp, 0, SEEK_SET) == 0) {
                    buf = malloc((size_t)sz + 1);
                    if (buf && (sz == 0 || fread(buf, 1, (size_t)sz, fp) == (size_t)sz)) {
                        buf[sz] = '\0';
                        ok = 1;
                    }
                }
            }
            fclose(fp);
        }
        pthread_mutex_unlock(&g_config_mutex);

        if (!had_file)
            send_http_response(sock, 200, "text/plain", "", 0, 1, 0);
        else if (ok)
            send_http_response(sock, 200, "text/plain", buf, sz, 1, 0);
        else
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        free(buf);
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/save_ini") == 0) {
        int saved = 0;
        FILE *fp;

        pthread_mutex_lock(&g_config_mutex);
        fp = fopen("/data/voidshell/config.ini.tmp", "wb");
        if (fp) {
            int write_ok = (req.body_len == 0 ||
                            fwrite(req.body, 1, req.body_len, fp) == req.body_len);
            if (write_ok && fflush(fp) == 0)
                fsync(fileno(fp));
            else
                write_ok = 0;
            if (fclose(fp) != 0)
                write_ok = 0;
            if (write_ok && rename("/data/voidshell/config.ini.tmp",
                                   "/data/voidshell/config.ini") == 0) {
                saved = 1;
            } else {
                unlink("/data/voidshell/config.ini.tmp");
            }
        }
        pthread_mutex_unlock(&g_config_mutex);

        if (saved) {
            load_config();
            reply_json(sock, 200, "{\"status\":\"ok\"}");
        } else {
            reply_json(sock, 500, "{\"status\":\"error\"}");
        }
        goto done;
    }

    if ((strcmp(req.method, "GET") == 0 || strcmp(req.method, "POST") == 0) &&
        strcmp(req.path, "/api/logs/clear") == 0) {
        log_clear_debug();
        reply_json(sock, 200, "{\"status\":\"cleared\"}");
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/logs") == 0) {
        FILE *fp;
        char *buf = NULL;
        size_t n = 0;
        int had_file = 0;
        int ok = 0;

        log_lock();
        fp = fopen("/data/voidshell/logs/debug.log", "r");
        if (fp) {
            long sz, start_off = 0, to_read;
            had_file = 1;
            if (fseek(fp, 0, SEEK_END) == 0) {
                sz = ftell(fp);
                if (sz >= 0) {
                    to_read = sz > 64000 ? 64000 : sz;
                    start_off = sz - to_read;
                    if (fseek(fp, start_off, SEEK_SET) == 0) {
                        buf = malloc((size_t)to_read + 1);
                        if (buf) {
                            n = fread(buf, 1, (size_t)to_read, fp);
                            buf[n] = '\0';
                            ok = 1;
                        }
                    }
                }
            }
            fclose(fp);
        }
        log_unlock();

        if (!had_file)
            send_http_response(sock, 200, "text/plain", "No logs yet.", 12, 1, 0);
        else if (ok)
            send_http_response(sock, 200, "text/plain", buf, (long)n, 1, 0);
        else
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
        free(buf);
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/cache/save") == 0) {
        char filename[256] = {0};
        char cache_path[512];
        int saved = 0;

        if (http_query_get(req.query, "name", filename, sizeof(filename)) == 0)
            http_url_decode(filename);
        if (!http_safe_filename(filename)) {
            reply_json(sock, 400, "{\"status\":\"error\"}");
            goto done;
        }
        mkdir("/data/voidshell/cache", 0777);
        snprintf(cache_path, sizeof(cache_path), "/data/voidshell/cache/%s", filename);
        {
            FILE *fp = fopen(cache_path, "wb");
            if (fp) {
                int write_ok = (req.body_len == 0 ||
                                fwrite(req.body, 1, req.body_len, fp) == req.body_len);
                if (fclose(fp) == 0 && write_ok)
                    saved = 1;
                else
                    unlink(cache_path);
            }
        }
        if (saved)
            reply_json(sock, 200, "{\"status\":\"ok\"}");
        else
            reply_json(sock, 500, "{\"status\":\"error\"}");
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/processes") == 0) {
        struct proc_json pj = { malloc(0x10000), 0, 0x10000, 0 };
        if (!pj.buf) {
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
            goto done;
        }
        pj.pos = snprintf(pj.buf, (size_t)pj.cap, "{\"processes\":[");
        if (list_processes(proc_json_cb, &pj) < 0) {
            const char *err = "{\"status\":\"error\",\"error\":\"process list unavailable\"}";
            reply_json(sock, 200, err);
            free(pj.buf);
            goto done;
        }
        pj.pos += snprintf(pj.buf + pj.pos, (size_t)(pj.cap - pj.pos), "]}");
        send_http_response(sock, 200, "application/json", pj.buf, pj.pos, 1, 0);
        free(pj.buf);
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/kill") == 0) {
        char pid_text[16];
        char *end = NULL;
        long pid = 0;
        char json[96];
        int krc = EINVAL;
        const char *body_ok = NULL;

        if (!http_header_equals(&req, "X-VoidShell-Request", "1")) {
            reply_json(sock, 200, "{\"status\":\"error\",\"error\":\"forbidden\"}");
            goto done;
        }

        if (req.body_len > 0 && req.body_len < sizeof(pid_text)) {
            memcpy(pid_text, req.body, req.body_len);
            pid_text[req.body_len] = '\0';
            if (strlen(pid_text) == req.body_len) {
                errno = 0;
                pid = strtol(pid_text, &end, 10);
                while (end && *end && isspace((unsigned char)*end)) end++;
                if (errno == 0 && end != pid_text && *end == '\0' && pid > 1 && pid <= INT_MAX)
                    body_ok = req.body;
            }
        }

        if (body_ok) krc = kill_process((int)pid);
        if (krc == 0) {
            snprintf(json, sizeof(json), "{\"status\":\"ok\"}");
        } else if (krc == EINVAL) {
            snprintf(json, sizeof(json), "{\"status\":\"error\",\"error\":\"bad request\"}");
        } else {
            snprintf(json, sizeof(json), "{\"status\":\"error\",\"error\":\"%s\"}",
                     krc == ESRCH ? "no such process" : krc == EPERM ? "refused" : "failed");
        }
        reply_json(sock, 200, json);
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/version") == 0) {
        char json[128];
        snprintf(json, sizeof(json), "{\"version\":\"%s\",\"semver\":\"%s\"}", VOIDSHELL_VERSION, VOIDSHELL_SEMVER);
        reply_json(sock, 200, json);
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/session") == 0) {
        char *json = malloc(0x4000);
        strbuf_t sb;
        int i;
        if (!json) {
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
            goto done;
        }
        strbuf_init(&sb, json, 0x4000);
        pthread_mutex_lock(&g_session_mutex);
        strbuf_appendf(&sb, "{\"count\":%d,\"installed\":[", g_session_count);
        for (i = 0; i < g_session_count && i < 200; i++) {
            char entry_buf[128];
            strbuf_t eb;

            strbuf_init(&eb, entry_buf, sizeof(entry_buf));
            if (i) strbuf_append(&eb, ",");
            strbuf_append(&eb, "\"");
            strbuf_append_json_escaped(&eb, g_session_installed[i]);
            strbuf_append(&eb, "\"");
            if (eb.overflow || sb.len + eb.len + 3 > sb.cap)
                break;
            strbuf_append(&sb, entry_buf);
        }
        strbuf_append(&sb, "]}");
        pthread_mutex_unlock(&g_session_mutex);
        send_http_response(sock, 200, "application/json", json, (long)sb.len, 1, 0);
        free(json);
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/notify") == 0) {
        char msg[256];
        copy_body_trim(&req, msg, sizeof(msg));
        if (msg[0])
            notify_system("%s", msg);
        reply_json(sock, 200, "{\"status\":\"ok\"}");
        goto done;
    }

    if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/api/images") == 0) {
        char *img_json = malloc(0x20000);
        int len;
        if (!img_json) {
            send_http_response(sock, 500, "text/plain", "Internal Server Error", 21, 1, 0);
            goto done;
        }
        len = image_mount_list_json(img_json, 0x20000);
        send_http_response(sock, 200, "application/json", img_json, len, 1, 0);
        free(img_json);
        goto done;
    }

    if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/images/unmount") == 0) {
        char target[1024];
        bool ok;
        copy_body_trim(&req, target, sizeof(target));
        ok = (target[0] != '\0') && image_mount_unmount_by_path(target);
        reply_json(sock, 200, ok ? "{\"status\":\"ok\"}" : "{\"status\":\"error\"}");
        goto done;
    }

    if (strncmp(req.path, "/api/", 5) == 0) {
        send_http_response(sock, 404, "application/json",
                           "{\"status\":\"error\",\"error\":\"not found\"}", 38, 1, 0);
        goto done;
    }

    serve_dashboard(sock);

done:
    free(request);
    if (!sock_handed_off)
        close(sock);
}

static int bind_listener_socket(int port, int rcvbuf)
{
    int            server_fd;
    int            opt = 1;
    struct sockaddr_in addr;

    server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0)
        return -1;
    if (server_fd >= FD_SETSIZE) {
        close(server_fd);
        errno = EMFILE;
        return -1;
    }

    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    if (rcvbuf > 0)
        setsockopt(server_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((uint16_t)port);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0
        || listen(server_fd, 10) < 0
        || http_set_nonblocking(server_fd) != 0) {
        int saved = errno;
        close(server_fd);
        errno = saved;
        return -1;
    }

    return server_fd;
}

/* ============================================================
 * webserver_bind
 * ============================================================
 * Bind and listen on WEBSERVER_PORT before the PID file is written, so a
 * second copy that cannot take the port never overwrites the running pid.
 */
int webserver_bind(void)
{
    int server_fd;

    pthread_mutex_lock(&g_web_mutex);
    if (g_web_listen_fd >= 0) {
        pthread_mutex_unlock(&g_web_mutex);
        return 0;
    }
    pthread_mutex_unlock(&g_web_mutex);

    server_fd = bind_listener_socket(WEBSERVER_PORT, 0);
    if (server_fd < 0)
        return -1;

    pthread_mutex_lock(&g_web_mutex);
    if (g_web_listen_fd >= 0) {
        pthread_mutex_unlock(&g_web_mutex);
        close(server_fd);
        return 0;
    }
    g_web_listen_fd = server_fd;
    pthread_mutex_unlock(&g_web_mutex);
    return 0;
}

static int pkgserver_bind(void)
{
    int server_fd;

    pthread_mutex_lock(&g_web_mutex);
    if (g_pkg_listen_fd >= 0) {
        pthread_mutex_unlock(&g_web_mutex);
        return 0;
    }
    pthread_mutex_unlock(&g_web_mutex);

    server_fd = bind_listener_socket(PKGSERVER_PORT, 0x200000);
    if (server_fd < 0)
        return -1;

    pthread_mutex_lock(&g_web_mutex);
    if (g_pkg_listen_fd >= 0) {
        pthread_mutex_unlock(&g_web_mutex);
        close(server_fd);
        return 0;
    }
    g_pkg_listen_fd = server_fd;
    pthread_mutex_unlock(&g_web_mutex);
    return 0;
}

static void sleep_until_stop_ms(_Atomic int *stop_flag, int ms)
{
    while (ms > 0 && atomic_load(&g_running) && !atomic_load(stop_flag)) {
        int slice = ms > 100 ? 100 : ms;
        usleep((useconds_t)slice * 1000);
        ms -= slice;
    }
}

/*
 * Close an invalidated listening socket (e.g. PS5 SceNet errno 163 /
 * SCE_NET_ERETURN after a network reset or suspend event) and rebind it
 * with an interruptible 1-second backoff so the server self-heals without
 * spinning CPU or hanging shutdown/restart.
 */
static int rebind_listener_in_thread(int *server_fd, int *shared_fd,
                                     _Atomic int *stop_flag, int port,
                                     int rcvbuf, const char *tag, int err)
{
    int logged_retry_err = 0;

    log_debug("%s: listener on port %d error (errno %d: %s); rebinding...",
              tag, port, err, strerror(err));

    if (*server_fd >= 0) {
        pthread_mutex_lock(&g_web_mutex);
        if (*shared_fd == *server_fd)
            *shared_fd = -1;
        pthread_mutex_unlock(&g_web_mutex);
        close(*server_fd);
        *server_fd = -1;
    }

    while (atomic_load(&g_running) && !atomic_load(stop_flag)) {
        int new_fd;

        sleep_until_stop_ms(stop_flag, 1000);
        if (!atomic_load(&g_running) || atomic_load(stop_flag))
            return -1;

        new_fd = bind_listener_socket(port, rcvbuf);
        if (new_fd < 0) {
            if (!logged_retry_err) {
                log_debug("%s: rebind port %d failed (errno %d: %s); retrying...",
                          tag, port, errno, strerror(errno));
                logged_retry_err = 1;
            }
            continue;
        }

        pthread_mutex_lock(&g_web_mutex);
        if (!atomic_load(&g_running) || atomic_load(stop_flag)) {
            pthread_mutex_unlock(&g_web_mutex);
            close(new_fd);
            return -1;
        }
        *shared_fd = new_fd;
        pthread_mutex_unlock(&g_web_mutex);

        *server_fd = new_fd;
        log_debug("%s: listener on port %d is back", tag, port);
        return 0;
    }

    return -1;
}

/* ============================================================
 * thread_web_server  (addr 0x108380)
 * ============================================================
 * Single-threaded HTTP server on port 7007.
 * Uses select() with 1-second timeout so g_running / restart stop is checked.
 */
void *thread_web_server(void *arg)
{
    int            server_fd;
    int            client_fd;
    fd_set         rfds;
    struct timeval tv;
    int            rc;

    (void)arg;

    pthread_mutex_lock(&g_web_mutex);
    server_fd = g_web_listen_fd;
    pthread_mutex_unlock(&g_web_mutex);

    if (server_fd < 0) {
        if (webserver_bind() != 0)
            return NULL;
        pthread_mutex_lock(&g_web_mutex);
        server_fd = g_web_listen_fd;
        pthread_mutex_unlock(&g_web_mutex);
        if (server_fd < 0)
            return NULL;
    }

    while (atomic_load(&g_running) && !atomic_load(&g_web_stop)) {
        FD_ZERO(&rfds);
        FD_SET(server_fd, &rfds);
        tv.tv_sec  = 1;
        tv.tv_usec = 0;

        rc = select(server_fd + 1, &rfds, NULL, NULL, &tv);
        if (!atomic_load(&g_running) || atomic_load(&g_web_stop))
            break;
        if (rc < 0) {
            int err = errno;
            if (err == EINTR)
                continue;
            if (err == ENOMEM) {
                sleep_until_stop_ms(&g_web_stop, 100);
                continue;
            }
            if (rebind_listener_in_thread(&server_fd, &g_web_listen_fd, &g_web_stop,
                                          WEBSERVER_PORT, 0, "REST", err) != 0)
                break;
            detect_local_ip();
            continue;
        }
        if (rc == 0)
            continue;

        client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) {
            int err = errno;
            http_accept_action_t action;

            if (!atomic_load(&g_running) || atomic_load(&g_web_stop))
                break;
            action = http_classify_accept_error(err);
            if (action == HTTP_ACCEPT_RETRY)
                continue;
            if (action == HTTP_ACCEPT_BACKOFF) {
                sleep_until_stop_ms(&g_web_stop, 100);
                continue;
            }
            if (rebind_listener_in_thread(&server_fd, &g_web_listen_fd, &g_web_stop,
                                          WEBSERVER_PORT, 0, "REST", err) != 0)
                break;
            detect_local_ip();
            continue;
        }
        handle_client(client_fd);
    }

    if (server_fd >= 0) {
        pthread_mutex_lock(&g_web_mutex);
        if (g_web_listen_fd == server_fd)
            g_web_listen_fd = -1;
        pthread_mutex_unlock(&g_web_mutex);
        close(server_fd);
    }
    launch_join_any();
    return NULL;
}

/* ============================================================
 * thread_pkg_server
 * ============================================================
 * PKG install server on port 9200.
 */
void *thread_pkg_server(void *arg)
{
    int   server_fd, client_fd;
    fd_set rfds;
    struct timeval tv;

    (void)arg;

    pthread_mutex_lock(&g_web_mutex);
    server_fd = g_pkg_listen_fd;
    pthread_mutex_unlock(&g_web_mutex);

    if (server_fd < 0) {
        if (pkgserver_bind() != 0)
            return NULL;
        pthread_mutex_lock(&g_web_mutex);
        server_fd = g_pkg_listen_fd;
        pthread_mutex_unlock(&g_web_mutex);
        if (server_fd < 0)
            return NULL;
    }

    while (atomic_load(&g_running) && !atomic_load(&g_pkg_stop)) {
        char *buf = NULL;
        size_t n = 0;
        int rc;
        int sel;
        http_request_t req;

        FD_ZERO(&rfds);
        FD_SET(server_fd, &rfds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        sel = select(server_fd + 1, &rfds, NULL, NULL, &tv);
        if (!atomic_load(&g_running) || atomic_load(&g_pkg_stop))
            break;
        if (sel < 0) {
            int err = errno;
            if (err == EINTR)
                continue;
            if (err == ENOMEM) {
                sleep_until_stop_ms(&g_pkg_stop, 100);
                continue;
            }
            if (rebind_listener_in_thread(&server_fd, &g_pkg_listen_fd, &g_pkg_stop,
                                          PKGSERVER_PORT, 0x200000, "PKG", err) != 0)
                break;
            continue;
        }
        if (sel == 0)
            continue;

        client_fd = accept(server_fd, NULL, NULL);
        if (client_fd < 0) {
            int err = errno;
            http_accept_action_t action;

            if (!atomic_load(&g_running) || atomic_load(&g_pkg_stop))
                break;
            action = http_classify_accept_error(err);
            if (action == HTTP_ACCEPT_RETRY)
                continue;
            if (action == HTTP_ACCEPT_BACKOFF) {
                sleep_until_stop_ms(&g_pkg_stop, 100);
                continue;
            }
            if (rebind_listener_in_thread(&server_fd, &g_pkg_listen_fd, &g_pkg_stop,
                                          PKGSERVER_PORT, 0x200000, "PKG", err) != 0)
                break;
            continue;
        }
        http_configure_client(client_fd);

        /* Read headers first; uploads stream the body themselves. */
        {
            size_t cap = 8192;
            long long deadline = ps5_now_ms() + HTTP_READ_DEADLINE_MS;
            buf = malloc(cap);
            if (!buf) { close(client_fd); continue; }
            n = 0;
            buf[0] = '\0';
            while (!strstr(buf, "\r\n\r\n")) {
                ssize_t got;
                if (ps5_now_ms() >= deadline) break;
                if (n + 1 >= cap) {
                    char *grown;
                    if (cap >= 65536) break;
                    cap *= 2;
                    grown = realloc(buf, cap);
                    if (!grown) break;
                    buf = grown;
                }
                got = recv(client_fd, buf + n, cap - 1 - n, 0);
                if (got < 0 && errno == EINTR) continue;
                if (got <= 0) break;
                n += (size_t)got;
                buf[n] = '\0';
            }

            if (n < 1 || !strstr(buf, "\r\n\r\n")) {
                free(buf);
                close(client_fd);
                continue;
            }

            if (http_parse_request_line(buf, &req) != 0) {
                send_cors_response(client_fd, "400 Bad Request", "text/plain", "");
                free(buf);
                close(client_fd);
                continue;
            }

            if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/upload") == 0) {
                handle_pkg_upload_optimized(client_fd, buf, (int)n);
                free(buf);
                continue;
            }

            /* Finish reading the declared body for the remaining POST routes. */
            rc = 0;
            if (strcmp(req.method, "POST") == 0) {
                if (http_parse_headers(buf, n, &req) != 0) {
                    send_cors_response(client_fd, "400 Bad Request", "text/plain", "");
                    free(buf);
                    close(client_fd);
                    continue;
                }
                if (req.content_length > 0) {
                    size_t header_bytes = (size_t)(req.body - buf);
                    size_t want_total = header_bytes + (size_t)req.content_length;
                    if (want_total >= 65536) {
                        send_cors_response(client_fd, "413 Payload Too Large", "text/plain", "");
                        free(buf);
                        close(client_fd);
                        continue;
                    }
                    while (n < want_total) {
                        ssize_t got;
                        if (ps5_now_ms() >= deadline) break;
                        if (n + 1 >= cap) {
                            size_t ncap = cap * 2;
                            char *grown;
                            if (ncap > 65536) ncap = 65536;
                            if (ncap <= cap) break;
                            grown = realloc(buf, ncap);
                            if (!grown) break;
                            buf = grown;
                            cap = ncap;
                        }
                        got = recv(client_fd, buf + n, cap - 1 - n, 0);
                        if (got < 0 && errno == EINTR) continue;
                        if (got <= 0) break;
                        n += (size_t)got;
                        buf[n] = '\0';
                    }
                    if (http_parse_headers(buf, n, &req) != 0 ||
                        req.body_len < (size_t)req.content_length) {
                        send_cors_response(client_fd, "400 Bad Request", "text/plain", "");
                        free(buf);
                        close(client_fd);
                        continue;
                    }
                }
                (void)rc;
            }
        }

        if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/status") == 0) {
            char status_copy[0x400];
            pthread_mutex_lock(&g_pkg_mutex);
            memcpy(status_copy, g_pkg_status_log, sizeof(status_copy));
            status_copy[sizeof(status_copy) - 1] = '\0';
            pthread_mutex_unlock(&g_pkg_mutex);
            send_http_response(client_fd, 200, "text/plain", status_copy,
                               (long)strlen(status_copy), 1, 1);

        } else if (strcmp(req.method, "GET") == 0 && strcmp(req.path, "/list") == 0) {
            char *list_copy;
            size_t list_len = 0;

            scan_pkgs_to_json();
            list_copy = malloc(sizeof(g_pkg_list_json));
            if (list_copy) {
                pthread_mutex_lock(&g_pkg_mutex);
                list_len = strlen(g_pkg_list_json);
                memcpy(list_copy, g_pkg_list_json, list_len + 1);
                pthread_mutex_unlock(&g_pkg_mutex);
                send_http_response(client_fd, 200, "application/json", list_copy,
                                   (long)list_len, 1, 1);
                free(list_copy);
            } else {
                send_cors_response(client_fd, "500 Internal Server Error", "application/json",
                                   "{\"status\":\"error\"}");
            }

        } else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/install_existing") == 0) {
            char path[1024];
            size_t plen;
            int valid_pkg;

            copy_body_trim(&req, path, sizeof(path));
            if (path[0] == '"') {
                plen = strlen(path);
                if (plen >= 2 && path[plen - 1] == '"')
                    path[plen - 1] = '\0';
                memmove(path, path + 1, strlen(path + 1) + 1);
            }
            plen = strlen(path);
            valid_pkg = (path[0] == '/' && strstr(path, "..") == NULL &&
                         plen > 4 && strcasecmp(path + plen - 4, ".pkg") == 0);
            if (!valid_pkg) {
                send_cors_response(client_fd, "400 Bad Request", "application/json",
                                   "{\"status\":\"error\"}");
            } else {
                pthread_t tid;
                char *path2 = strdup(path);
                if (path2) {
                    if (pthread_create(&tid, NULL, thread_installer_worker, path2) == 0)
                        pthread_detach(tid);
                    else
                        free(path2);
                }
                send_cors_response(client_fd, "200 OK", "application/json",
                                   "{\"status\":\"ok\"}");
            }

        } else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/install_url") == 0) {
            char url[1024];
            char *url_end;
            copy_body_trim(&req, url, sizeof(url));
            url_end = strpbrk(url, "\"'} \r\n");
            if (url_end) *url_end = '\0';
            if (!http_is_http_url(url)) {
                send_cors_response(client_fd, "400 Bad Request", "application/json",
                                   "{\"status\":\"error\"}");
            } else {
                pthread_t tid;
                char *dup = strdup(url);
                if (dup) {
                    if (pthread_create(&tid, NULL, thread_installer_worker, dup) == 0)
                        pthread_detach(tid);
                    else
                        free(dup);
                }
                send_cors_response(client_fd, "200 OK", "application/json",
                                   "{\"status\":\"ok\"}");
            }

        } else if (strcmp(req.method, "POST") == 0 && strcmp(req.path, "/delete") == 0) {
            char path[1024];
            copy_body_trim(&req, path, sizeof(path));
            if (pkg_delete_allowed(path))
                unlink(path);
            send_cors_response(client_fd, "200 OK", "application/json",
                               "{\"status\":\"ok\"}");

        } else if (strcmp(req.method, "OPTIONS") == 0) {
            send_cors_response(client_fd, "200 OK", "text/plain", "");
        } else {
            send_cors_response(client_fd, "404 Not Found", "text/plain", "");
        }

        free(buf);
        close(client_fd);
    }

    if (server_fd >= 0) {
        pthread_mutex_lock(&g_web_mutex);
        if (g_pkg_listen_fd == server_fd)
            g_pkg_listen_fd = -1;
        pthread_mutex_unlock(&g_web_mutex);
        close(server_fd);
    }
    return NULL;
}
