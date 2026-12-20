/* Host tests for utils, config, logging, and HTTP helpers. */
#include "utils.h"
#include "http_util.h"
#include "config.h"
#include "logging.h"
#include "types.h"
#include "instance.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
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
    test_config();
    test_pidfile();
    test_proc_name();
    test_terminate();
    test_logging();
    if (g_fails) {
        printf("%d failed\n", g_fails);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
