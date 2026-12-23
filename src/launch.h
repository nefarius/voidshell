/* launch.h -- host-testable title launch, including wait-for-result */
#ifndef LAUNCH_H
#define LAUNCH_H

#include <stddef.h>

#define LAUNCH_DEFAULT_TIMEOUT_MS  10000
#define LAUNCH_MIN_TIMEOUT_MS        500
#define LAUNCH_MAX_TIMEOUT_MS      30000
#define LAUNCH_POLL_INTERVAL_MS      100
#define LAUNCH_JSON_CAP              512

#define LAUNCH_USER_NOT_INITIALIZED    ((int)0x80960002u)
#define LAUNCH_USER_ALREADY_INITIALIZED ((int)0x80960003u)
#define LAUNCH_USER_NOT_LOGGED_IN      ((int)0x80960009u)

typedef enum {
    LAUNCH_OK = 0,
    LAUNCH_ALREADY_RUNNING,
    LAUNCH_INVALID,
    LAUNCH_FAILED,
    LAUNCH_NO_USER,
    LAUNCH_USER_SERVICE_FAILED,
    LAUNCH_ABORTED,
    LAUNCH_TIMEOUT
} launch_outcome_t;

typedef struct {
    int (*get_foreground_user)(int *user_id);
    int (*launch_app)(const char *title_id, unsigned int user_id);
    /* Same contract as get_running_app_title: 1 running, 0 none, -1 unknown. */
    int (*get_running_app)(char *out, size_t size);
    void (*sleep_ms)(int ms);
    long long (*now_ms)(void);
    int (*should_stop)(void);
} launch_ops_t;

typedef struct {
    launch_outcome_t outcome;
    int confirmed;
    int already_running;
    int launched;
    char title_id[0x20];
    int app_id;
    int running_known; /* 1 title in running_app, 0 none, -1 lookup failed */
    char running_app[0x20];
    int sce_rc;
    int elapsed_ms;
    const char *error;
} launch_result_t;

/* Caller serializes access. Claim ownership only if this call initializes the
 * service; leave failed initialization retryable on the next launch. */
int launch_get_foreground_user(int *user_id, int *owns_service,
                               int (*get_user)(int *), int (*initialize)(const void *));

/* NULL on success; distinguish an absent user from a failed service call. */
const char *launch_foreground_user_error(int rc, int user_id);

/*
 * Parse wait and timeout_ms from a query string (no leading '?').
 * wait: absent, 0, or false -> *wait_out = 0; 1 or true -> *wait_out = 1.
 * timeout_ms: omitted or 0 -> LAUNCH_DEFAULT_TIMEOUT_MS; otherwise clamped to
 * [LAUNCH_MIN_TIMEOUT_MS, LAUNCH_MAX_TIMEOUT_MS].
 * Returns 0 on success, -1 when a present value is malformed.
 */
int launch_parse_query(const char *query, int *wait_out, int *timeout_ms_out);

/*
 * Launch title_id and wait until it is the running big app, the timeout
 * elapses, or should_stop() is true. timeout_ms is clamped the same way as
 * launch_parse_query. result is always filled.
 */
void launch_sync(const char *title_id, int timeout_ms, const launch_ops_t *ops,
                 launch_result_t *result);

int launch_http_status(launch_outcome_t outcome);

/* Write the JSON body for result into buf. Returns the length, or -1. */
int launch_format_json(const launch_result_t *result, char *buf, size_t cap);

/* Compact error body used for 400 and 409 replies that never start a launch. */
int launch_format_error_json(const char *error, char *buf, size_t cap);

#endif /* LAUNCH_H */
