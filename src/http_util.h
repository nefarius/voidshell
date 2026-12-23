/* http_util.h -- bounded HTTP, JSON, and path helpers for the REST and PKG servers */
#ifndef HTTP_UTIL_H
#define HTTP_UTIL_H

#include <stddef.h>
#include <stdarg.h>

#define HTTP_INITIAL_CAP   8192
#define HTTP_MAX_HEADER    (64 * 1024)
#define HTTP_MAX_BODY      (256 * 1024)
/* Headers + body + NUL so a max-size POST is not rejected as 413. */
#define HTTP_MAX_CAP       (HTTP_MAX_HEADER + HTTP_MAX_BODY + 1)
#define HTTP_READ_DEADLINE_MS 15000

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
    int    overflow;
} strbuf_t;

typedef struct {
    char        method[8];
    char        path[256];
    char        query[256];
    const char *headers;
    size_t      headers_len;
    const char *body;
    size_t      body_len;
    long        content_length;
} http_request_t;

void strbuf_init(strbuf_t *sb, char *buf, size_t cap);
int  strbuf_append(strbuf_t *sb, const char *s);
int  strbuf_appendf(strbuf_t *sb, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
int  strbuf_append_json_escaped(strbuf_t *sb, const char *s);

typedef enum {
    HTTP_ACCEPT_RETRY = 0,
    HTTP_ACCEPT_BACKOFF,
    HTTP_ACCEPT_REBIND
} http_accept_action_t;

int  send_all(int sock, const void *buf, size_t len);
void send_http_response(int sock, int status, const char *content_type,
                        const void *body, long body_len, int no_cache, int cors);
int  http_set_nonblocking(int sock);
void http_configure_client(int sock);
http_accept_action_t http_classify_accept_error(int err);

/* Parse METHOD SP PATH[?QUERY] SP HTTP/1.x from the first line. Returns 0 on success. */
int  http_parse_request_line(const char *req, http_request_t *out);

/*
 * Read a complete HTTP request (headers + Content-Length body) into a heap buffer
 * that starts at HTTP_INITIAL_CAP and grows up to HTTP_MAX_CAP. On success *buf
 * is NUL-terminated, *len is the byte count, and the caller frees *buf.
 * Returns 0, or an HTTP status (400, 413, 500) on failure.
 */
int  http_read_request(int sock, char **buf, size_t *len, size_t max_body);

int  http_parse_headers(char *buf, size_t len, http_request_t *req);
int  http_parse_content_length_header(const char *headers, size_t headers_len, long long *out_len);
int  http_header_equals(const http_request_t *req, const char *name, const char *value);
int  http_query_get(const char *query, const char *key, char *out, size_t out_size);
void http_url_decode(char *s);

int  http_safe_filename(const char *name);
int  http_safe_title_id(const char *id);
int  http_is_http_url(const char *url);
int  http_path_is_pkg_in_scan_dir(const char *path);

const char *http_status_text(int status);

#endif /* HTTP_UTIL_H */
