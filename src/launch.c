/* launch.c -- query parsing, wait-for-result launch, and JSON replies */

#include "launch.h"
#include "http_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>

static int titles_equal(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    return strcasecmp(a, b) == 0;
}

static int clamp_timeout_ms(int timeout_ms)
{
    if (timeout_ms <= 0)
        return LAUNCH_DEFAULT_TIMEOUT_MS;
    if (timeout_ms < LAUNCH_MIN_TIMEOUT_MS)
        return LAUNCH_MIN_TIMEOUT_MS;
    if (timeout_ms > LAUNCH_MAX_TIMEOUT_MS)
        return LAUNCH_MAX_TIMEOUT_MS;
    return timeout_ms;
}

static int parse_wait_value(const char *value, int *wait_out)
{
    if (!value || !wait_out)
        return -1;
    if (strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0) {
        *wait_out = 1;
        return 0;
    }
    if (strcmp(value, "0") == 0 || strcasecmp(value, "false") == 0) {
        *wait_out = 0;
        return 0;
    }
    return -1;
}

static int parse_timeout_value(const char *value, int *timeout_out)
{
    char *end = NULL;
    long n;

    if (!value || !timeout_out || value[0] == '\0')
        return -1;
    if (value[0] == '-' || value[0] == '+')
        return -1;
    for (const char *p = value; *p; p++) {
        if (!isdigit((unsigned char)*p))
            return -1;
    }
    errno = 0;
    n = strtol(value, &end, 10);
    if (end == value || (end && *end != '\0') || n < 0)
        return -1;
    /* Digit strings that overflow long still clamp to the documented maximum. */
    if (errno == ERANGE || n > LAUNCH_MAX_TIMEOUT_MS)
        n = LAUNCH_MAX_TIMEOUT_MS;
    *timeout_out = clamp_timeout_ms((int)n);
    return 0;
}

int launch_parse_query(const char *query, int *wait_out, int *timeout_ms_out)
{
    /* Query strings are capped at 255 bytes, so these buffers cannot truncate. */
    char wait_val[256];
    char timeout_val[256];
    int wait = 0;
    int timeout_ms = LAUNCH_DEFAULT_TIMEOUT_MS;

    if (!wait_out || !timeout_ms_out)
        return -1;

    if (query && http_query_get(query, "wait", wait_val, sizeof(wait_val)) == 0) {
        if (parse_wait_value(wait_val, &wait) != 0)
            return -1;
    }
    if (query && http_query_get(query, "timeout_ms", timeout_val, sizeof(timeout_val)) == 0) {
        if (parse_timeout_value(timeout_val, &timeout_ms) != 0)
            return -1;
    }

    *wait_out = wait;
    *timeout_ms_out = timeout_ms;
    return 0;
}

static void observe_running(const launch_ops_t *ops, launch_result_t *result)
{
    char buf[0x20];
    int rc;

    memset(buf, 0, sizeof(buf));
    rc = ops->get_running_app(buf, sizeof(buf));
    if (rc < 0) {
        result->running_known = -1;
        result->running_app[0] = '\0';
        return;
    }
    if (rc == 0 || buf[0] == '\0') {
        result->running_known = 0;
        result->running_app[0] = '\0';
        return;
    }
    result->running_known = 1;
    strncpy(result->running_app, buf, sizeof(result->running_app) - 1);
    result->running_app[sizeof(result->running_app) - 1] = '\0';
}

static int running_matches(const launch_result_t *result, const char *title_id)
{
    return result->running_known == 1 && titles_equal(result->running_app, title_id);
}

static void fill_elapsed(launch_result_t *result, const launch_ops_t *ops, long long start)
{
    long long elapsed = ops->now_ms() - start;
    if (elapsed < 0)
        elapsed = 0;
    if (elapsed > INT_MAX)
        elapsed = INT_MAX;
    result->elapsed_ms = (int)elapsed;
}

int launch_get_foreground_user(int *user_id, int *owns_service,
                               int (*get_user)(int *), int (*initialize)(const void *))
{
    int rc;

    *user_id = -1;
    rc = get_user(user_id);
    if (rc != LAUNCH_USER_NOT_INITIALIZED)
        return rc;

    /* The previously initialized service is gone; don't carry ownership
     * over if another caller initializes it before we do. */
    *owns_service = 0;
    rc = initialize(NULL);
    if (rc == 0)
        *owns_service = 1;
    else if (rc != LAUNCH_USER_ALREADY_INITIALIZED)
        return rc;

    *user_id = -1;
    return get_user(user_id);
}

const char *launch_foreground_user_error(int rc, int user_id)
{
    if (rc == LAUNCH_USER_NOT_LOGGED_IN || (rc >= 0 && user_id == -1))
        return "no foreground user";
    if (rc < 0)
        return "foreground user lookup failed";
    return NULL;
}

void launch_sync(const char *title_id, int timeout_ms, const launch_ops_t *ops,
                 launch_result_t *result)
{
    int user_id = -1;
    int user_rc;
    int launch_rc;
    long long start;

    if (!result)
        return;
    memset(result, 0, sizeof(*result));
    result->outcome = LAUNCH_INVALID;
    result->error = "invalid title id";
    result->running_known = 0;

    if (!ops || !ops->get_foreground_user || !ops->launch_app || !ops->get_running_app ||
        !ops->sleep_ms || !ops->now_ms || !ops->should_stop) {
        result->error = "launch unavailable";
        return;
    }

    if (!http_safe_title_id(title_id))
        return;

    strncpy(result->title_id, title_id, sizeof(result->title_id) - 1);
    timeout_ms = clamp_timeout_ms(timeout_ms);
    start = ops->now_ms();

    if (ops->should_stop()) {
        result->outcome = LAUNCH_ABORTED;
        result->error = "shutting down";
        observe_running(ops, result);
        fill_elapsed(result, ops, start);
        return;
    }

    user_rc = ops->get_foreground_user(&user_id);
    result->sce_rc = user_rc;
    result->error = launch_foreground_user_error(user_rc, user_id);
    if (result->error) {
        result->outcome = (user_rc >= 0 || user_rc == LAUNCH_USER_NOT_LOGGED_IN)
            ? LAUNCH_NO_USER : LAUNCH_USER_SERVICE_FAILED;
        observe_running(ops, result);
        fill_elapsed(result, ops, start);
        return;
    }

    launch_rc = ops->launch_app(title_id, (unsigned int)user_id);
    result->sce_rc = launch_rc;
    observe_running(ops, result);

    if (launch_rc < 0) {
        if (running_matches(result, title_id)) {
            result->outcome = LAUNCH_ALREADY_RUNNING;
            result->confirmed = 1;
            result->already_running = 1;
            result->launched = 0;
            result->app_id = 0;
            result->error = NULL;
            fill_elapsed(result, ops, start);
            return;
        }
        result->outcome = LAUNCH_FAILED;
        result->error = "launch failed";
        fill_elapsed(result, ops, start);
        return;
    }

    result->app_id = launch_rc;
    result->launched = 1;

    for (;;) {
        if (running_matches(result, title_id)) {
            result->outcome = LAUNCH_OK;
            result->confirmed = 1;
            result->already_running = 0;
            result->error = NULL;
            fill_elapsed(result, ops, start);
            return;
        }
        if (ops->should_stop()) {
            result->outcome = LAUNCH_ABORTED;
            result->confirmed = 0;
            result->error = "shutting down";
            fill_elapsed(result, ops, start);
            return;
        }
        fill_elapsed(result, ops, start);
        if (result->elapsed_ms >= timeout_ms) {
            /* One last observation after the deadline, then give up. */
            observe_running(ops, result);
            if (running_matches(result, title_id)) {
                result->outcome = LAUNCH_OK;
                result->confirmed = 1;
                result->already_running = 0;
                result->error = NULL;
                fill_elapsed(result, ops, start);
                return;
            }
            result->outcome = LAUNCH_TIMEOUT;
            result->confirmed = 0;
            result->error = "timed out waiting for app to start";
            fill_elapsed(result, ops, start);
            return;
        }
        ops->sleep_ms(LAUNCH_POLL_INTERVAL_MS);
        observe_running(ops, result);
    }
}

int launch_http_status(launch_outcome_t outcome)
{
    switch (outcome) {
    case LAUNCH_OK:
    case LAUNCH_ALREADY_RUNNING:
        return 200;
    case LAUNCH_INVALID:
        return 400;
    case LAUNCH_FAILED:
        return 500;
    case LAUNCH_NO_USER:
    case LAUNCH_USER_SERVICE_FAILED:
    case LAUNCH_ABORTED:
        return 503;
    case LAUNCH_TIMEOUT:
        return 504;
    default:
        return 500;
    }
}

static int append_running_app(strbuf_t *sb, const launch_result_t *result)
{
    if (result->running_known < 0)
        return strbuf_append(sb, "null");
    if (strbuf_append(sb, "\"") != 0)
        return -1;
    if (result->running_known == 1 &&
        strbuf_append_json_escaped(sb, result->running_app) != 0)
        return -1;
    return strbuf_append(sb, "\"");
}

int launch_format_json(const launch_result_t *result, char *buf, size_t cap)
{
    strbuf_t sb;
    char code[16];

    if (!result || !buf || cap == 0)
        return -1;

    strbuf_init(&sb, buf, cap);

    if (result->outcome == LAUNCH_OK || result->outcome == LAUNCH_ALREADY_RUNNING) {
        if (strbuf_append(&sb, "{\"status\":\"ok\",\"confirmed\":true,\"already_running\":") != 0)
            return -1;
        if (strbuf_append(&sb, result->already_running ? "true" : "false") != 0)
            return -1;
        if (strbuf_append(&sb, ",\"title_id\":\"") != 0)
            return -1;
        if (strbuf_append_json_escaped(&sb, result->title_id) != 0)
            return -1;
        if (strbuf_appendf(&sb, "\",\"app_id\":%d,\"running_app\":", result->app_id) != 0)
            return -1;
        if (append_running_app(&sb, result) != 0)
            return -1;
        if (strbuf_appendf(&sb, ",\"elapsed_ms\":%d}", result->elapsed_ms) != 0)
            return -1;
        return (int)sb.len;
    }

    if (result->outcome == LAUNCH_TIMEOUT) {
        if (strbuf_append(&sb, "{\"status\":\"timeout\",\"confirmed\":false,\"launched\":true,\"error\":\"") != 0)
            return -1;
        if (strbuf_append_json_escaped(&sb, result->error ? result->error : "timed out waiting for app to start") != 0)
            return -1;
        if (strbuf_append(&sb, "\",\"title_id\":\"") != 0)
            return -1;
        if (strbuf_append_json_escaped(&sb, result->title_id) != 0)
            return -1;
        if (strbuf_appendf(&sb, "\",\"app_id\":%d,\"running_app\":", result->app_id) != 0)
            return -1;
        if (append_running_app(&sb, result) != 0)
            return -1;
        if (strbuf_appendf(&sb, ",\"elapsed_ms\":%d}", result->elapsed_ms) != 0)
            return -1;
        return (int)sb.len;
    }

    if (strbuf_append(&sb, "{\"status\":\"error\",\"confirmed\":false,\"error\":\"") != 0)
        return -1;
    if (strbuf_append_json_escaped(&sb, result->error ? result->error : "launch failed") != 0)
        return -1;
    if (result->title_id[0] != '\0') {
        snprintf(code, sizeof(code), "0x%08x", (unsigned int)result->sce_rc);
        if (strbuf_append(&sb, "\",\"title_id\":\"") != 0)
            return -1;
        if (strbuf_append_json_escaped(&sb, result->title_id) != 0)
            return -1;
        if (strbuf_append(&sb, "\",\"code\":\"") != 0)
            return -1;
        if (strbuf_append(&sb, code) != 0)
            return -1;
        if (strbuf_append(&sb, "\",\"running_app\":") != 0)
            return -1;
        if (append_running_app(&sb, result) != 0)
            return -1;
        if (strbuf_append(&sb, "}") != 0)
            return -1;
        return (int)sb.len;
    }
    if (strbuf_append(&sb, "\"}") != 0)
        return -1;
    return (int)sb.len;
}

int launch_format_error_json(const char *error, char *buf, size_t cap)
{
    launch_result_t result;

    memset(&result, 0, sizeof(result));
    result.outcome = LAUNCH_INVALID;
    result.error = error ? error : "invalid request";
    return launch_format_json(&result, buf, cap);
}
