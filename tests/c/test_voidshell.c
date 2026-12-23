/* Host tests for utils, config, logging, and HTTP helpers. */
#include "utils.h"
#include "http_util.h"
#include "config.h"
#include "logging.h"
#include "types.h"
#include "instance.h"
#include "launch.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <pthread.h>

static int g_fails;

#define CHECK(cond, name) do { \
    if (cond) printf("  [PASS] %s\n", name); \
    else { printf("  [FAIL] %s\n", name); g_fails++; } \
} while (0)

static void test_version(void)
{
    CHECK(strcmp(VOIDSHELL_VERSION, "V1.1") == 0, "legacy version stays frozen at V1.1");
    CHECK(VOIDSHELL_SEMVER[0] != '\0' && strcmp(VOIDSHELL_SEMVER, VOIDSHELL_VERSION) != 0,
          "canonical SemVer is present and distinct from the frozen version");
}

static void test_utils(void)
{
    char out[16];
    char name[] = "bad/name?.pkg";
    char json[] = "{\"id\":\"ab\\\"c\"}";

    CHECK(extract_json_string(json, "id", out, sizeof(out)) == 0 && strcmp(out, "ab\"c") == 0,
          "extract_json_string unescapes quotes");
    CHECK(extract_json_string(json, "id", out, 0) != 0, "extract_json_string rejects out_size 0");

    sanitize_filename(name);
    CHECK(strchr(name, '/') == NULL, "sanitize_filename strips path separators");

    json_escape(out, "a\"b", sizeof(out));
    CHECK(strcmp(out, "a\\\"b") == 0, "json_escape quotes");
}

static void test_strbuf(void)
{
    char buf[16];
    strbuf_t sb;
    strbuf_init(&sb, buf, sizeof(buf));
    CHECK(strbuf_append(&sb, "hello") == 0 && sb.len == 5, "strbuf_append");
    CHECK(strbuf_append_json_escaped(&sb, "\"x") == 0, "strbuf json escape fits");
    CHECK(strbuf_append(&sb, "0123456789abcdef") != 0 && sb.overflow, "strbuf overflow is flagged");
}

static void test_http_parse(void)
{
    http_request_t req;
    const char *raw = "POST /api/launch?x=1 HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\nPPSA";
    char query_id[32];

    CHECK(http_parse_request_line(raw, &req) == 0, "parse request line");
    CHECK(strcmp(req.method, "POST") == 0 && strcmp(req.path, "/api/launch") == 0, "method and path");
    CHECK(strcmp(req.query, "x=1") == 0, "query string");
    CHECK(http_query_get("id=PPSA01234&foo=1", "id", query_id, sizeof(query_id)) == 0 &&
          strcmp(query_id, "PPSA01234") == 0, "query id");
    CHECK(http_safe_filename("game.pkg") && !http_safe_filename("../x") && !http_safe_filename("a/b"),
          "filename validator");
    CHECK(http_safe_title_id("PPSA01234") && !http_safe_title_id("../x"), "title id validator");
    CHECK(http_path_is_pkg_in_scan_dir("/user/data/void_tmp/a.pkg"), "pkg path in scan dir");
    CHECK(!http_path_is_pkg_in_scan_dir("/user/data/void_tmp/../etc/passwd.pkg"), "pkg path rejects ..");

    {
        char truncated[] = "POST /api/launch HTTP/1.1\r\nContent-Length: 9\r\n\r\nPPSA";
        CHECK(http_parse_headers(truncated, strlen(truncated), &req) == 0 &&
              req.content_length == 9 && req.body_len == 4,
              "truncated body_len stays within received bytes");
    }
}

static void *serve_split(void *arg)
{
    int fd = *(int *)arg;
    const char *part1 = "POST /api/launch HTTP/1.1\r\nContent-Length: 9\r\n\r\nPPSA";
    const char *part2 = "01234";
    send(fd, part1, strlen(part1), 0);
    usleep(20000);
    send(fd, part2, strlen(part2), 0);
    return NULL;
}

static void test_split_http(void)
{
    int sv[2];
    pthread_t tid;
    char *buf = NULL;
    size_t len = 0;
    http_request_t req;
    int rc;

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair");
    pthread_create(&tid, NULL, serve_split, &sv[1]);
    rc = http_read_request(sv[0], &buf, &len, HTTP_MAX_BODY);
    pthread_join(tid, NULL);
    CHECK(rc == 0 && buf != NULL, "split request read");
    if (buf) {
        CHECK(http_parse_headers(buf, len, &req) == 0 && req.body_len == 9 &&
              strncmp(req.body, "PPSA01234", 9) == 0, "split body reassembled");
        free(buf);
    }
    close(sv[0]);
    close(sv[1]);
}

static void *serve_max_body(void *arg)
{
    int fd = *(int *)arg;
    char hdr[128];
    int n = snprintf(hdr, sizeof(hdr),
                     "POST /api/save_ini HTTP/1.1\r\nContent-Length: %d\r\n\r\n",
                     HTTP_MAX_BODY);
    char chunk[4096];
    size_t left = HTTP_MAX_BODY;

    if (n > 0)
        send(fd, hdr, (size_t)n, 0);
    memset(chunk, 'A', sizeof(chunk));
    while (left > 0) {
        size_t want = left > sizeof(chunk) ? sizeof(chunk) : left;
        ssize_t sent = send(fd, chunk, want, 0);
        if (sent <= 0)
            break;
        left -= (size_t)sent;
    }
    return NULL;
}

static void test_max_body_http(void)
{
    int sv[2];
    pthread_t tid;
    char *buf = NULL;
    size_t len = 0;
    http_request_t req;
    int rc;

    CHECK(HTTP_MAX_CAP > HTTP_MAX_BODY, "request cap leaves room for headers");
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "max-body socketpair");
    pthread_create(&tid, NULL, serve_max_body, &sv[1]);
    rc = http_read_request(sv[0], &buf, &len, HTTP_MAX_BODY);
    pthread_join(tid, NULL);
    CHECK(rc == 0 && buf != NULL, "max-size body is accepted");
    if (buf) {
        CHECK(http_parse_headers(buf, len, &req) == 0 && req.body_len == (size_t)HTTP_MAX_BODY,
              "max-size body length matches Content-Length");
        free(buf);
    }
    close(sv[0]);
    close(sv[1]);
}

static void test_config(void)
{
    FILE *fp = fopen(VOIDSHELL_CONFIG_PATH, "w");
    CHECK(fp != NULL, "write test config");
    if (!fp) return;
    fputs("[Settings]\nScanInterval=99999\n\n[FanControl]\nTargetTemp=12\n\n"
          "[ImageMount]\nScanInterval=0\nScanPath=/mnt/usb0\nScanPath=/mnt/usb1\n", fp);
    fclose(fp);

    load_config();
    CHECK(g_scan_interval == 3600, "ScanInterval clamped to 3600");
    CHECK(g_fan_target_temp == 40, "TargetTemp clamped to 40");
    CHECK(g_img_scan_interval == 1, "image ScanInterval clamped to 1");
    CHECK(g_img_scan_paths_count == 2, "repeated ScanPath entries kept");

    load_config();
    CHECK(g_img_scan_paths_count == 2, "config reload resets ScanPath list");
    CHECK(g_whitelist_count == 0, "config reload resets whitelist");
}

#define FAKE_MAX 20

struct fake_proc {
    int pid;
    char name[20];
    int alive;
    int ignore_term;
    int reuse_as_other;
};

static struct fake_proc g_fake[FAKE_MAX];
static int g_fake_count;
static int g_kills[FAKE_MAX];
static int g_kill_count;
static int g_terms[FAKE_MAX];
static int g_term_count;
static int g_list_calls;
static int g_reuse_after_collect;

static void fake_reset(void)
{
    memset(g_fake, 0, sizeof(g_fake));
    g_fake_count = 0;
    g_kill_count = 0;
    g_term_count = 0;
    g_list_calls = 0;
    g_reuse_after_collect = 0;
}

static void fake_add(int pid, const char *name, int ignore_term, int reuse_as_other)
{
    struct fake_proc *p = &g_fake[g_fake_count++];
    p->pid = pid;
    strncpy(p->name, name, sizeof(p->name) - 1);
    p->alive = 1;
    p->ignore_term = ignore_term;
    p->reuse_as_other = reuse_as_other;
}

static struct fake_proc *fake_find(int pid)
{
    int i;
    for (i = 0; i < g_fake_count; i++) {
        if (g_fake[i].pid == pid)
            return &g_fake[i];
    }
    return NULL;
}

static int fake_list(instance_process_cb cb, void *ctx)
{
    int i;
    int count = 0;

    g_list_calls++;
    if (g_reuse_after_collect && g_list_calls > 1) {
        for (i = 0; i < g_fake_count; i++) {
            if (g_fake[i].alive)
                strncpy(g_fake[i].name, "kstuff.elf", sizeof(g_fake[i].name) - 1);
        }
    }
    for (i = 0; i < g_fake_count; i++) {
        if (!g_fake[i].alive)
            continue;
        count++;
        if (cb(g_fake[i].pid, g_fake[i].name, ctx))
            break;
    }
    return count;
}

static int fake_signal(int pid, int sig)
{
    struct fake_proc *p = fake_find(pid);
    if (!p || !p->alive) {
        errno = ESRCH;
        return -1;
    }
    if (sig == 0)
        return 0;
    if (sig == SIGTERM) {
        g_terms[g_term_count++] = pid;
        if (p->reuse_as_other) {
            strncpy(p->name, "kstuff.elf", sizeof(p->name) - 1);
            p->ignore_term = 1;
            return 0;
        }
        if (!p->ignore_term)
            p->alive = 0;
        return 0;
    }
    if (sig == SIGKILL) {
        g_kills[g_kill_count++] = pid;
        p->alive = 0;
        return 0;
    }
    errno = EINVAL;
    return -1;
}

static void fake_sleep(int ms)
{
    (void)ms;
}

static void test_pidfile(void)
{
    const char *path = "build/voidshell.pid";
    mkdir("build", 0777);
    unlink(path);
    unlink("build/voidshell.pid.tmp");

    CHECK(pidfile_read(path) == -1, "pidfile_read missing file");
    CHECK(pidfile_write(path, 1) != 0, "pidfile_write rejects pid 1");
    CHECK(pidfile_write(path, 108) == 0, "pidfile_write stores pid");
    CHECK(pidfile_read(path) == 108, "pidfile_read returns stored pid");
    CHECK(pidfile_remove_if_owned(path, 90) == 0, "owned unlink leaves another pid");
    CHECK(pidfile_read(path) == 108, "pid file still present after foreign unlink");
    CHECK(pidfile_remove_if_owned(path, 108) == 1, "owned unlink removes matching pid");
    CHECK(pidfile_read(path) == -1, "pid file gone after owned unlink");
}

static void test_proc_name(void)
{
    CHECK(is_voidshell_proc_name("voidshell.elf"), "voidshell.elf is a VoidShell name");
    CHECK(is_voidshell_proc_name("payload.elf"), "payload.elf is a legacy VoidShell name");
    CHECK(!is_voidshell_proc_name("pldmgr.elf"), "pldmgr.elf is not VoidShell");
    CHECK(!is_voidshell_proc_name("elfldr.elf"), "elfldr.elf is not VoidShell");
    CHECK(!is_voidshell_proc_name("mini-syscore.elf"), "mini-syscore.elf is not VoidShell");
    CHECK(!is_voidshell_proc_name("SceShellUI"), "SceShellUI is not VoidShell");
    CHECK(!is_voidshell_proc_name("ftpsrv.elf"), "ftpsrv.elf is not VoidShell");
    CHECK(!is_voidshell_proc_name(NULL), "null name is not VoidShell");
}

static void test_terminate(void)
{
    const char *path = "build/voidshell.pid";
    int rc;
    int i;

    mkdir("build", 0777);

    fake_reset();
    fake_add(40, "voidshell.elf", 0, 0);
    fake_add(41, "payload.elf", 0, 0);
    unlink(path);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && !fake_find(40)->alive && fake_find(41)->alive,
          "terminate stops named voidshell.elf and leaves unrelated payload.elf");

    fake_reset();
    fake_add(90, "payload.elf", 0, 0);
    pidfile_write(path, 90);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && !fake_find(90)->alive, "terminate stops legacy payload.elf from the pid file");

    fake_reset();
    fake_add(31, "ftpsrv.elf", 0, 0);
    pidfile_write(path, 31);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && fake_find(31)->alive, "terminate ignores a pid file that names another payload");

    fake_reset();
    fake_add(50, "voidshell.elf", 1, 0);
    unlink(path);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && !fake_find(50)->alive && g_kill_count == 1 && g_kills[0] == 50,
          "terminate falls back to SIGKILL when SIGTERM is ignored");

    fake_reset();
    fake_add(60, "voidshell.elf", 1, 1);
    unlink(path);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && fake_find(60)->alive && g_kill_count == 0,
          "terminate does not SIGKILL a reused pid whose name changed");

    fake_reset();
    fake_add(61, "voidshell.elf", 0, 0);
    g_reuse_after_collect = 1;
    unlink(path);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && fake_find(61)->alive && g_term_count == 0,
          "terminate does not SIGTERM a pid reused before the first signal");

    fake_reset();
    fake_add(70, "voidshell.elf", 0, 0);
    unlink(path);
    rc = instance_terminate_existing(path, "voidshell.elf", 70, fake_list, fake_signal, fake_sleep);
    CHECK(rc == 0 && fake_find(70)->alive, "terminate does not stop this process");

    fake_reset();
    for (i = 0; i < 17; i++)
        fake_add(100 + i, "voidshell.elf", 0, 0);
    unlink(path);
    rc = instance_terminate_existing(path, "voidshell.elf", 99, fake_list, fake_signal, fake_sleep);
    CHECK(rc != 0, "terminate reports overflow when more than 16 copies match");

    unlink(path);
}

struct fake_launch {
    int user_rc;
    int user_id;
    int launch_rc;
    int running_mode; /* 0 none, 1 title, -1 unknown, 2 delayed */
    int polls_before_up;
    int polls;
    int stop_after_polls;
    int stop_now;
    long long now;
    char running[0x20];
};

static struct fake_launch g_launch_fake;

static int launch_fake_user(int *user_id)
{
    *user_id = g_launch_fake.user_id;
    return g_launch_fake.user_rc;
}

static int launch_fake_app(const char *title_id, unsigned int user_id)
{
    (void)title_id;
    (void)user_id;
    return g_launch_fake.launch_rc;
}

static int launch_fake_running(char *out, size_t size)
{
    g_launch_fake.polls++;
    if (!out || size == 0)
        return -1;
    out[0] = '\0';
    if (g_launch_fake.running_mode < 0)
        return -1;
    if (g_launch_fake.running_mode == 2 && g_launch_fake.polls < g_launch_fake.polls_before_up)
        return 0;
    if (g_launch_fake.running_mode == 0)
        return 0;
    strncpy(out, g_launch_fake.running, size - 1);
    out[size - 1] = '\0';
    return 1;
}

static void launch_fake_sleep(int ms)
{
    if (ms > 0)
        g_launch_fake.now += ms;
}

static long long launch_fake_now(void)
{
    return g_launch_fake.now;
}

static int launch_fake_stop(void)
{
    if (g_launch_fake.stop_now)
        return 1;
    return g_launch_fake.stop_after_polls > 0 && g_launch_fake.polls >= g_launch_fake.stop_after_polls;
}

static launch_ops_t launch_fake_ops(void)
{
    launch_ops_t ops = {
        launch_fake_user, launch_fake_app, launch_fake_running,
        launch_fake_sleep, launch_fake_now, launch_fake_stop
    };
    return ops;
}

static void reset_launch_fake(void)
{
    memset(&g_launch_fake, 0, sizeof(g_launch_fake));
    g_launch_fake.user_id = 0x10000000;
    g_launch_fake.launch_rc = 42;
    g_launch_fake.running_mode = 1;
    strncpy(g_launch_fake.running, "PPSA99575", sizeof(g_launch_fake.running) - 1);
}

static int user_service_ready;
static int user_service_init_rc;
static int user_service_init_calls;

static int user_service_fake_get(int *user_id)
{
    if (!user_service_ready)
        return LAUNCH_USER_NOT_INITIALIZED;
    *user_id = 42;
    return 0;
}

static int user_service_fake_init(const void *params)
{
    CHECK(params == NULL, "UserService uses default initialization parameters");
    user_service_init_calls++;
    if (user_service_init_rc == 0 || user_service_init_rc == LAUNCH_USER_ALREADY_INITIALIZED)
        user_service_ready = 1;
    return user_service_init_rc;
}

static void test_user_service(void)
{
    int user_id = 0;
    int owns_service = 0;
    int rc;

    user_service_init_rc = -5;
    rc = launch_get_foreground_user(&user_id, &owns_service, user_service_fake_get, user_service_fake_init);
    CHECK(rc == -5 && user_id == -1 && !owns_service && user_service_init_calls == 1,
          "initialization failure preserves the SDK code and does not claim ownership");

    user_service_init_rc = 0;
    rc = launch_get_foreground_user(&user_id, &owns_service, user_service_fake_get, user_service_fake_init);
    CHECK(rc == 0 && user_id == 42 && owns_service && user_service_init_calls == 2,
          "next launch retries initialization and reads the real user id");
    rc = launch_get_foreground_user(&user_id, &owns_service, user_service_fake_get, user_service_fake_init);
    CHECK(rc == 0 && user_id == 42 && owns_service && user_service_init_calls == 2,
          "initialized service is reused without reinitializing or losing ownership");

    user_service_ready = 0;
    user_service_init_rc = LAUNCH_USER_ALREADY_INITIALIZED;
    rc = launch_get_foreground_user(&user_id, &owns_service, user_service_fake_get, user_service_fake_init);
    CHECK(rc == 0 && user_id == 42 && !owns_service && user_service_init_calls == 3,
          "externally reinitialized service permits lookup but clears stale ownership");
}

static void test_launch(void)
{
    int wait = -1;
    int timeout_ms = -1;
    launch_ops_t ops;
    launch_result_t result;
    char json[LAUNCH_JSON_CAP];
    int n;

    CHECK(launch_parse_query(NULL, &wait, &timeout_ms) == 0 && wait == 0 &&
          timeout_ms == LAUNCH_DEFAULT_TIMEOUT_MS, "absent query is async with default timeout");
    CHECK(launch_parse_query("wait=1", &wait, &timeout_ms) == 0 && wait == 1, "wait=1 is sync");
    CHECK(launch_parse_query("wait=true", &wait, &timeout_ms) == 0 && wait == 1, "wait=true is sync");
    CHECK(launch_parse_query("wait=0", &wait, &timeout_ms) == 0 && wait == 0, "wait=0 is async");
    CHECK(launch_parse_query("wait=false", &wait, &timeout_ms) == 0 && wait == 0, "wait=false is async");
    CHECK(launch_parse_query("wait=maybe", &wait, &timeout_ms) != 0, "unknown wait is invalid");
    CHECK(launch_parse_query("wait=1&timeout_ms=0", &wait, &timeout_ms) == 0 &&
          timeout_ms == LAUNCH_DEFAULT_TIMEOUT_MS, "timeout_ms=0 uses the default");
    CHECK(launch_parse_query("timeout_ms=100", &wait, &timeout_ms) == 0 &&
          timeout_ms == LAUNCH_MIN_TIMEOUT_MS, "timeout_ms below the minimum is clamped");
    CHECK(launch_parse_query("timeout_ms=99999", &wait, &timeout_ms) == 0 &&
          timeout_ms == LAUNCH_MAX_TIMEOUT_MS, "timeout_ms above the maximum is clamped");
    CHECK(launch_parse_query("timeout_ms=9999999999", &wait, &timeout_ms) == 0 &&
          timeout_ms == LAUNCH_MAX_TIMEOUT_MS, "timeout_ms above INT_MAX is clamped");
    CHECK(launch_parse_query("timeout_ms=000000000000000500", &wait, &timeout_ms) == 0 &&
          timeout_ms == LAUNCH_MIN_TIMEOUT_MS, "long zero-padded timeout_ms is not truncated");
    CHECK(launch_parse_query("wait=True", &wait, &timeout_ms) == 0 && wait == 1, "wait=True is sync");
    CHECK(launch_parse_query("timeout_ms=-1", &wait, &timeout_ms) != 0, "negative timeout_ms is invalid");
    CHECK(launch_parse_query("timeout_ms=abc", &wait, &timeout_ms) != 0, "non-numeric timeout_ms is invalid");

    CHECK(launch_http_status(LAUNCH_OK) == 200 && launch_http_status(LAUNCH_ALREADY_RUNNING) == 200,
          "confirmed launches map to HTTP 200");
    CHECK(launch_http_status(LAUNCH_INVALID) == 400, "invalid launch maps to HTTP 400");
    CHECK(launch_http_status(LAUNCH_FAILED) == 500, "failed launch maps to HTTP 500");
    CHECK(launch_http_status(LAUNCH_NO_USER) == 503 && launch_http_status(LAUNCH_ABORTED) == 503 &&
          launch_http_status(LAUNCH_USER_SERVICE_FAILED) == 503,
          "no user, user service failure and abort map to HTTP 503");
    CHECK(launch_http_status(LAUNCH_TIMEOUT) == 504, "timeout maps to HTTP 504");
    CHECK(strcmp(http_status_text(409), "409 Conflict") == 0 &&
          strcmp(http_status_text(503), "503 Service Unavailable") == 0 &&
          strcmp(http_status_text(504), "504 Gateway Timeout") == 0,
          "HTTP status text covers 409, 503, and 504");

    reset_launch_fake();
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_OK && result.confirmed && !result.already_running &&
          result.app_id == 42 && strcmp(result.running_app, "PPSA99575") == 0,
          "immediate running_app match confirms the launch");
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"confirmed\":true") && strstr(json, "\"already_running\":false") &&
          strstr(json, "\"app_id\":42"), "confirmed launch JSON");

    reset_launch_fake();
    g_launch_fake.running_mode = 2;
    g_launch_fake.polls_before_up = 3;
    strncpy(g_launch_fake.running, "ppsa99575", sizeof(g_launch_fake.running) - 1);
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_OK && result.confirmed && result.elapsed_ms >= 200,
          "delayed case-insensitive running_app match confirms the launch");

    reset_launch_fake();
    g_launch_fake.launch_rc = -1;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_ALREADY_RUNNING && result.confirmed && result.already_running &&
          result.app_id == 0, "negative SDK rc with matching running_app is already running");
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"already_running\":true"), "already-running JSON");

    reset_launch_fake();
    g_launch_fake.launch_rc = (int)0x80940003;
    g_launch_fake.running_mode = 0;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_FAILED && !result.confirmed, "SDK launch failure is reported");
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"code\":\"0x80940003\"") && strstr(json, "\"error\":\"launch failed\""),
          "failed launch JSON includes the hex SDK code");

    reset_launch_fake();
    g_launch_fake.user_rc = LAUNCH_USER_NOT_LOGGED_IN;
    g_launch_fake.user_id = -1;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_NO_USER && !result.confirmed, "missing foreground user fails the launch");
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"error\":\"no foreground user\""), "no-foreground-user JSON");

    g_launch_fake.user_rc = LAUNCH_USER_NOT_INITIALIZED;
    launch_sync("PPSA99575", 10000, &ops, &result);
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(result.outcome == LAUNCH_USER_SERVICE_FAILED && !result.launched &&
          n > 0 && strstr(json, "\"error\":\"foreground user lookup failed\"") &&
          strstr(json, "\"code\":\"0x80960002\""), "UserService failure is distinct from no user");

    reset_launch_fake();
    g_launch_fake.running_mode = 0;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 500, &ops, &result);
    CHECK(result.outcome == LAUNCH_TIMEOUT && !result.confirmed && result.launched &&
          result.elapsed_ms >= 500, "unconfirmed launch times out with launched true");
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"status\":\"timeout\"") && strstr(json, "\"launched\":true"),
          "timeout JSON");

    reset_launch_fake();
    g_launch_fake.running_mode = 0;
    g_launch_fake.stop_after_polls = 1;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_ABORTED && !result.confirmed, "shutdown aborts a waiting launch");

    reset_launch_fake();
    g_launch_fake.stop_now = 1;
    g_launch_fake.running_mode = -1;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(result.outcome == LAUNCH_ABORTED && result.running_known < 0 &&
          n > 0 && strstr(json, "\"running_app\":null"),
          "immediate shutdown observes running_app instead of reporting none");

    reset_launch_fake();
    g_launch_fake.launch_rc = -5;
    g_launch_fake.running_mode = -1;
    ops = launch_fake_ops();
    launch_sync("PPSA99575", 10000, &ops, &result);
    n = launch_format_json(&result, json, sizeof(json));
    CHECK(result.outcome == LAUNCH_FAILED && n > 0 && strstr(json, "\"running_app\":null"),
          "failed lookup formats running_app as null");

    launch_sync("../x", 10000, &ops, &result);
    CHECK(result.outcome == LAUNCH_INVALID, "unsafe title id is rejected");
    n = launch_format_error_json("invalid title id", json, sizeof(json));
    CHECK(n > 0 && strstr(json, "\"error\":\"invalid title id\""), "invalid title JSON");
}

static void test_http_socket_modes(void)
{
    int listen_fd;
    int sv[2] = { -1, -1 };
    int flags;
    int opt = 1;
    struct sockaddr_in addr;
    fd_set rfds;
    struct timeval tv;

    listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listen_fd >= 0, "create loopback test listener");
    if (listen_fd >= 0) {
        setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;

        CHECK(bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0 &&
              listen(listen_fd, 4) == 0,
              "bind and listen test socket");
        CHECK(http_set_nonblocking(listen_fd) == 0, "http_set_nonblocking succeeds");
        flags = fcntl(listen_fd, F_GETFL, 0);
        CHECK(flags >= 0 && (flags & O_NONBLOCK) != 0, "listener socket has O_NONBLOCK set");

        errno = 0;
        CHECK(accept(listen_fd, NULL, NULL) < 0 &&
              (errno == EAGAIN || errno == EWOULDBLOCK),
              "idle non-blocking accept returns EAGAIN immediately");

        CHECK(shutdown(listen_fd, SHUT_RDWR) == 0, "shutdown test listener");
        FD_ZERO(&rfds);
        FD_SET(listen_fd, &rfds);
        tv.tv_sec = 1;
        tv.tv_usec = 0;
        CHECK(select(listen_fd + 1, &rfds, NULL, NULL, &tv) >= 0,
              "select on shut-down listener returns promptly");
        CHECK(accept(listen_fd, NULL, NULL) < 0,
              "non-blocking accept on shut-down listener fails instead of hanging");
        close(listen_fd);
    }

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair for client mode test");
    if (sv[0] >= 0 && sv[1] >= 0) {
        CHECK(http_set_nonblocking(sv[0]) == 0, "mark client socket non-blocking");
        http_configure_client(sv[0]);
        flags = fcntl(sv[0], F_GETFL, 0);
        CHECK(flags >= 0 && (flags & O_NONBLOCK) == 0,
              "http_configure_client clears inherited O_NONBLOCK");
        close(sv[0]);
        close(sv[1]);
    }

    CHECK(http_classify_accept_error(EAGAIN) == HTTP_ACCEPT_RETRY,
          "EAGAIN retries accept immediately");
    CHECK(http_classify_accept_error(EINTR) == HTTP_ACCEPT_RETRY,
          "EINTR retries accept immediately");
    CHECK(http_classify_accept_error(ECONNABORTED) == HTTP_ACCEPT_RETRY,
          "ECONNABORTED retries accept immediately");
    CHECK(http_classify_accept_error(EMFILE) == HTTP_ACCEPT_BACKOFF,
          "EMFILE backs off without tearing down the listener");
    CHECK(http_classify_accept_error(ENOBUFS) == HTTP_ACCEPT_BACKOFF,
          "ENOBUFS backs off without tearing down the listener");
    CHECK(http_classify_accept_error(163) == HTTP_ACCEPT_REBIND,
          "PS5 SceNet errno 163 triggers listener rebind");
    CHECK(http_classify_accept_error(EINVAL) == HTTP_ACCEPT_REBIND,
          "EINVAL triggers listener rebind");
    CHECK(http_classify_accept_error(EBADF) == HTTP_ACCEPT_REBIND,
          "EBADF triggers listener rebind");
}

static void test_http_validation_and_binary_body(void)
{
    long long cl = -1;
    const char *hdr_ok = "POST /upload?name=game.pkg HTTP/1.1\r\nContent-Length: 5368709120\r\n";
    const char *hdr_garbage = "POST /upload HTTP/1.1\r\nContent-Length: 123abc\r\n";
    const char *hdr_neg = "POST /upload HTTP/1.1\r\nContent-Length: -42\r\n";
    const char *hdr_body_only = "POST /upload HTTP/1.1\r\nHost: x\r\n\r\nContent-Length: 99\r\n";
    const char *sep = strstr(hdr_body_only, "\r\n\r\n");
    int sv[2] = { -1, -1 };

    CHECK(http_parse_content_length_header(hdr_ok, strlen(hdr_ok), &cl) == 0 &&
          cl == 5368709120LL,
          "http_parse_content_length_header parses >4GB PKG length");
    CHECK(http_parse_content_length_header(hdr_garbage, strlen(hdr_garbage), &cl) != 0,
          "http_parse_content_length_header rejects trailing garbage");
    CHECK(http_parse_content_length_header(hdr_neg, strlen(hdr_neg), &cl) != 0,
          "http_parse_content_length_header rejects negative length");
    CHECK(sep != NULL &&
          http_parse_content_length_header(hdr_body_only, (size_t)(sep - hdr_body_only), &cl) != 0,
          "http_parse_content_length_header ignores Content-Length past headers");

    CHECK(http_is_http_url("http://192.168.1.5:8000/game.pkg"),
          "http_is_http_url accepts http URL");
    CHECK(http_is_http_url("https://example.com/path/a.pkg"),
          "http_is_http_url accepts https URL");
    CHECK(!http_is_http_url("/user/app/file.pkg"),
          "http_is_http_url rejects local file path");
    CHECK(!http_is_http_url("file:///etc/passwd"),
          "http_is_http_url rejects file scheme");
    CHECK(!http_is_http_url("http://"),
          "http_is_http_url rejects empty host");
    CHECK(!http_is_http_url("http://example.com/a b.pkg"),
          "http_is_http_url rejects whitespace");

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        const char head[] = "POST /api/cache/save?name=t.png HTTP/1.1\r\nContent-Length: 6\r\n\r\n";
        const char bin_body[6] = { 'A', '\0', 'B', '\0', 'C', 'D' };
        char *buf = NULL;
        size_t len = 0;
        http_request_t req;

        CHECK(write(sv[1], head, sizeof(head) - 1) == (ssize_t)(sizeof(head) - 1),
              "write binary request headers");
        CHECK(write(sv[1], bin_body, 3) == 3, "write first binary body chunk");
        CHECK(write(sv[1], bin_body + 3, 3) == 3, "write second binary body chunk");
        shutdown(sv[1], SHUT_WR);

        CHECK(http_read_request(sv[0], &buf, &len, HTTP_MAX_BODY) == 0,
              "http_read_request reads chunked binary body with NUL bytes");
        if (buf) {
            CHECK(http_parse_headers(buf, len, &req) == 0 &&
                  req.body_len == 6 &&
                  memcmp(req.body, bin_body, 6) == 0,
                  "parsed binary body matches exact bytes across NULs");
            free(buf);
        }
        close(sv[0]);
        close(sv[1]);
    }
}

static void test_logging(void)
{
    struct stat st;
    int i;
    mkdir("build/logs", 0777);
    unlink("build/logs/debug.log");
    unlink("build/logs/debug.log.1");
    for (i = 0; i < 8000; i++)
        log_debug("rotation line %d with padding XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX", i);
    CHECK(stat("build/logs/debug.log.1", &st) == 0, "debug.log rotates at 256 KB");
    log_clear_debug();
    CHECK(stat("build/logs/debug.log", &st) == 0 && st.st_size == 0,
          "log_clear_debug truncates debug.log cleanly");
}

int main(void)
{
    printf("VoidShell host tests\n");
    test_version();
    test_utils();
    test_strbuf();
    test_http_parse();
    test_split_http();
    test_max_body_http();
    test_http_socket_modes();
    test_http_validation_and_binary_body();
    test_config();
    test_pidfile();
    test_proc_name();
    test_terminate();
    test_user_service();
    test_launch();
    test_logging();
    if (g_fails) {
        printf("%d failed\n", g_fails);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
