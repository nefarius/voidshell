/* Host tests for utils, config, logging, and HTTP helpers. */
#include "utils.h"
#include "http_util.h"
#include "config.h"
#include "logging.h"
#include "types.h"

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
    test_logging();
    if (g_fails) {
        printf("%d failed\n", g_fails);
        return 1;
    }
    printf("all passed\n");
    return 0;
}
