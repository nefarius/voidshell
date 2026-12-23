/* http_util.c -- bounded HTTP, JSON, and path helpers */

#include "http_util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

void strbuf_init(strbuf_t *sb, char *buf, size_t cap)
{
    sb->data = buf;
    sb->len = 0;
    sb->cap = cap;
    sb->overflow = 0;
    if (cap > 0)
        buf[0] = '\0';
}

int strbuf_append(strbuf_t *sb, const char *s)
{
    size_t n;

    if (!s || sb->overflow)
        return -1;
    n = strlen(s);
    if (sb->len + n + 1 > sb->cap) {
        sb->overflow = 1;
        return -1;
    }
    memcpy(sb->data + sb->len, s, n + 1);
    sb->len += n;
    return 0;
}

int strbuf_appendf(strbuf_t *sb, const char *fmt, ...)
{
    va_list ap;
    int n;
    size_t room;

    if (sb->overflow || sb->cap == 0)
        return -1;
    room = sb->cap - sb->len;
    va_start(ap, fmt);
    n = vsnprintf(sb->data + sb->len, room, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= room) {
        sb->overflow = 1;
        if (sb->cap > 0)
            sb->data[sb->cap - 1] = '\0';
        return -1;
    }
    sb->len += (size_t)n;
    return 0;
}

int strbuf_append_json_escaped(strbuf_t *sb, const char *s)
{
    unsigned char c;

    if (!s)
        s = "";
    while ((c = (unsigned char)*s++) != '\0') {
        char tmp[8];
        if (c == '"' || c == '\\') {
            tmp[0] = '\\';
            tmp[1] = (char)c;
            tmp[2] = '\0';
            if (strbuf_append(sb, tmp) != 0)
                return -1;
        } else if (c < 0x20) {
            snprintf(tmp, sizeof(tmp), "\\u%04x", c);
            if (strbuf_append(sb, tmp) != 0)
                return -1;
        } else {
            tmp[0] = (char)c;
            tmp[1] = '\0';
            if (strbuf_append(sb, tmp) != 0)
                return -1;
        }
    }
    return 0;
}

int send_all(int sock, const void *buf, size_t len)
{
    const char *p = buf;
    size_t sent = 0;

    while (sent < len) {
        ssize_t n = send(sock, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return -1;
        sent += (size_t)n;
    }
    return 0;
}

const char *http_status_text(int status)
{
    switch (status) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 404: return "404 Not Found";
    case 409: return "409 Conflict";
    case 413: return "413 Payload Too Large";
    case 500: return "500 Internal Server Error";
    case 503: return "503 Service Unavailable";
    case 504: return "504 Gateway Timeout";
    default:  return "500 Internal Server Error";
    }
}

void send_http_response(int sock, int status, const char *content_type,
                        const void *body, long body_len, int no_cache, int cors)
{
    char header[1024];
    const char *cache_ctrl = no_cache
        ? "no-cache, no-store, must-revalidate"
        : "public, max-age=3600";
    int n;

    if (body_len < 0)
        body_len = 0;
    if (cors) {
        n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %s\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Access-Control-Allow-Methods: POST, GET, OPTIONS\r\n"
                     "Access-Control-Allow-Headers: Content-Type, Content-Length, X-File-Name\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %ld\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: %s\r\n\r\n",
                     http_status_text(status), content_type, body_len, cache_ctrl);
    } else {
        n = snprintf(header, sizeof(header),
                     "HTTP/1.1 %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %ld\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: %s\r\n\r\n",
                     http_status_text(status), content_type, body_len, cache_ctrl);
    }
    if (n < 0 || (size_t)n >= sizeof(header))
        return;
    if (send_all(sock, header, (size_t)n) != 0)
        return;
    if (body && body_len > 0)
        send_all(sock, body, (size_t)body_len);
}

int http_set_nonblocking(int sock)
{
    int flags = fcntl(sock, F_GETFL, 0);
    if (flags < 0)
        return -1;
    if (flags & O_NONBLOCK)
        return 0;
    return fcntl(sock, F_SETFL, flags | O_NONBLOCK);
}

void http_configure_client(int sock)
{
    int opt = 1;
    int flags;
    struct timeval tv;

    /* On FreeBSD/PS5, accept() inherits O_NONBLOCK from a non-blocking
     * listening socket. Restore blocking mode so SO_RCVTIMEO/SO_SNDTIMEO
     * govern client I/O instead of returning EAGAIN immediately. */
    flags = fcntl(sock, F_GETFL, 0);
    if (flags >= 0 && (flags & O_NONBLOCK))
        fcntl(sock, F_SETFL, flags & ~O_NONBLOCK);

    tv.tv_sec = 15;
    tv.tv_usec = 0;
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
}

http_accept_action_t http_classify_accept_error(int err)
{
    if (err == EAGAIN || err == EWOULDBLOCK || err == EINTR || err == ECONNABORTED)
        return HTTP_ACCEPT_RETRY;
    if (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM)
        return HTTP_ACCEPT_BACKOFF;
    return HTTP_ACCEPT_REBIND;
}

static long long monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int wait_readable(int sock, long long deadline)
{
    if (sock < 0 || sock >= FD_SETSIZE)
        return -1;

    for (;;) {
        long long left = deadline - monotonic_ms();
        fd_set rfds;
        struct timeval tv;
        int rc;

        if (left <= 0)
            return 0;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        tv.tv_sec = (time_t)(left / 1000);
        tv.tv_usec = (suseconds_t)((left % 1000) * 1000);
        rc = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0 && errno == EINTR)
            continue;
        return rc;
    }
}

int http_parse_request_line(const char *req, http_request_t *out)
{
    const char *p = req;
    const char *sp1, *sp2, *eol, *q;
    size_t mlen, plen, qlen;

    memset(out, 0, sizeof(*out));
    out->content_length = -1;

    sp1 = strchr(p, ' ');
    if (!sp1)
        return -1;
    mlen = (size_t)(sp1 - p);
    if (mlen == 0 || mlen >= sizeof(out->method))
        return -1;
    memcpy(out->method, p, mlen);
    out->method[mlen] = '\0';

    p = sp1 + 1;
    sp2 = strchr(p, ' ');
    if (!sp2)
        return -1;
    eol = strstr(sp2, "\r\n");
    if (!eol)
        return -1;
    if (strncmp(sp2 + 1, "HTTP/1.", 7) != 0)
        return -1;

    q = memchr(p, '?', (size_t)(sp2 - p));
    if (q) {
        plen = (size_t)(q - p);
        qlen = (size_t)(sp2 - (q + 1));
        if (qlen >= sizeof(out->query))
            return -1;
        memcpy(out->query, q + 1, qlen);
        out->query[qlen] = '\0';
    } else {
        plen = (size_t)(sp2 - p);
        out->query[0] = '\0';
    }
    if (plen == 0 || plen >= sizeof(out->path) || p[0] != '/')
        return -1;
    memcpy(out->path, p, plen);
    out->path[plen] = '\0';
    return 0;
}

static long parse_content_length_value(const char *value, const char *line_end)
{
    long len = 0;
    int digits = 0;

    while (value < line_end && (*value == ' ' || *value == '\t'))
        value++;
    while (value < line_end && *value >= '0' && *value <= '9') {
        if (len > (HTTP_MAX_BODY / 10))
            return -2;
        len = len * 10 + (*value - '0');
        value++;
        digits++;
    }
    while (value < line_end && (*value == ' ' || *value == '\t'))
        value++;
    return (digits > 0 && value == line_end) ? len : -1;
}

static long find_content_length(const char *headers, const char *header_end)
{
    const char *p = headers;

    while (p < header_end) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol > header_end)
            break;
        if ((p == headers || p[-1] == '\n') && strncasecmp(p, "Content-Length:", 15) == 0)
            return parse_content_length_value(p + 15, eol);
        p = eol + 2;
    }
    return -1;
}

int http_parse_content_length_header(const char *headers, size_t headers_len, long long *out_len)
{
    const char *p = headers;
    const char *end = headers ? headers + headers_len : NULL;

    if (!headers || !out_len)
        return -1;

    while (p < end) {
        const char *eol = memchr(p, '\r', (size_t)(end - p));
        if (!eol || eol + 1 >= end || eol[1] != '\n')
            eol = end;
        if ((p == headers || p[-1] == '\n') &&
            (size_t)(eol - p) >= 15 &&
            strncasecmp(p, "Content-Length:", 15) == 0) {
            const char *v = p + 15;
            long long val = 0;
            int digits = 0;

            while (v < eol && (*v == ' ' || *v == '\t'))
                v++;
            while (v < eol && *v >= '0' && *v <= '9') {
                int d = *v - '0';
                if (val > (9223372036854775807LL - d) / 10)
                    return -1;
                val = val * 10 + d;
                v++;
                digits++;
            }
            while (v < eol && (*v == ' ' || *v == '\t'))
                v++;
            if (digits == 0 || v != eol)
                return -1;
            *out_len = val;
            return 0;
        }
        if (eol == end)
            break;
        p = eol + 2;
    }
    return -1;
}

int http_read_request(int sock, char **buf, size_t *len, size_t max_body)
{
    size_t cap = HTTP_INITIAL_CAP;
    size_t got = 0;
    char *data;
    long long deadline = monotonic_ms() + HTTP_READ_DEADLINE_MS;
    int have_headers = 0;
    long content_length = 0;
    size_t header_bytes = 0;

    data = malloc(cap);
    if (!data)
        return 500;
    data[0] = '\0';

    for (;;) {
        if (!have_headers) {
            char *sep = strstr(data, "\r\n\r\n");
            if (sep) {
                long parsed_cl;
                header_bytes = (size_t)(sep + 4 - data);
                if (header_bytes > HTTP_MAX_HEADER) {
                    free(data);
                    return 413;
                }
                parsed_cl = find_content_length(data, sep);
                if (parsed_cl == -2 || (parsed_cl >= 0 && (size_t)parsed_cl > max_body)) {
                    free(data);
                    return 413;
                }
                content_length = parsed_cl < 0 ? 0 : parsed_cl;
                have_headers = 1;
            } else if (got > HTTP_MAX_HEADER) {
                free(data);
                return 413;
            }
        }

        if (have_headers && got >= header_bytes + (size_t)content_length) {
            data[got] = '\0';
            *buf = data;
            *len = got;
            return 0;
        }

        if (got + 1 >= cap) {
            size_t ncap = cap * 2;
            char *grown;
            if (ncap > HTTP_MAX_CAP)
                ncap = HTTP_MAX_CAP;
            if (ncap <= cap) {
                free(data);
                return 413;
            }
            grown = realloc(data, ncap);
            if (!grown) {
                free(data);
                return 500;
            }
            data = grown;
            cap = ncap;
        }

        if (wait_readable(sock, deadline) <= 0) {
            free(data);
            return 400;
        }
        {
            ssize_t n = recv(sock, data + got, cap - 1 - got, 0);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                free(data);
                return 400;
            }
            got += (size_t)n;
            data[got] = '\0';
        }
    }
}

int http_parse_headers(char *buf, size_t len, http_request_t *req)
{
    char *sep;
    size_t header_bytes;
    size_t available;
    size_t declared;

    if (!buf || len < 4)
        return -1;
    if (http_parse_request_line(buf, req) != 0)
        return -1;
    sep = strstr(buf, "\r\n\r\n");
    if (!sep)
        return -1;
    header_bytes = (size_t)(sep + 4 - buf);
    if (header_bytes > len)
        return -1;
    req->headers = buf;
    req->headers_len = (size_t)(sep - buf);
    req->body = sep + 4;
    req->content_length = find_content_length(buf, sep);
    if (req->content_length < 0)
        req->content_length = 0;
    declared = (size_t)req->content_length;
    available = len - header_bytes;
    /* Never advertise more body bytes than the buffer actually holds. */
    req->body_len = available < declared ? available : declared;
    return 0;
}

int http_header_equals(const http_request_t *req, const char *name, const char *value)
{
    const char *p = req->headers;
    const char *end = req->headers + req->headers_len;
    size_t nlen = strlen(name);

    while (p < end) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol > end)
            break;
        if (strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *v = p + nlen + 1;
            while (v < eol && (*v == ' ' || *v == '\t'))
                v++;
            if ((size_t)(eol - v) == strlen(value) && strncmp(v, value, strlen(value)) == 0)
                return 1;
            /* Allow a trailing space after the value. */
            if ((size_t)(eol - v) > strlen(value) &&
                strncmp(v, value, strlen(value)) == 0 &&
                (v[strlen(value)] == ' ' || v[strlen(value)] == '\t'))
                return 1;
        }
        p = eol + 2;
    }
    return 0;
}

int http_query_get(const char *query, const char *key, char *out, size_t out_size)
{
    size_t klen = strlen(key);
    const char *p = query;

    if (!out_size)
        return -1;
    out[0] = '\0';
    while (p && *p) {
        const char *amp = strchr(p, '&');
        size_t seglen = amp ? (size_t)(amp - p) : strlen(p);
        if (seglen > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            size_t vlen = seglen - klen - 1;
            if (vlen >= out_size)
                vlen = out_size - 1;
            memcpy(out, p + klen + 1, vlen);
            out[vlen] = '\0';
            return 0;
        }
        p = amp ? amp + 1 : NULL;
    }
    return -1;
}

void http_url_decode(char *s)
{
    char *r = s, *w = s;

    if (!s)
        return;
    while (*r) {
        if (*r == '+') {
            *w++ = ' ';
            r++;
        } else if (*r == '%' && isxdigit((unsigned char)r[1]) && isxdigit((unsigned char)r[2])) {
            char hex[3] = { r[1], r[2], '\0' };
            *w++ = (char)strtol(hex, NULL, 16);
            r += 3;
        } else {
            *w++ = *r++;
        }
    }
    *w = '\0';
}

int http_safe_filename(const char *name)
{
    size_t i, n;

    if (!name || !name[0])
        return 0;
    n = strlen(name);
    if (n > 255)
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '/' || c == '\\' || c == '\0' || c < 0x20)
            return 0;
    }
    if (strstr(name, ".."))
        return 0;
    return 1;
}

int http_safe_title_id(const char *id)
{
    size_t i, n;

    if (!id || !id[0])
        return 0;
    n = strlen(id);
    if (n > 30)
        return 0;
    for (i = 0; i < n; i++) {
        if (!isalnum((unsigned char)id[i]))
            return 0;
    }
    return 1;
}

int http_is_http_url(const char *url)
{
    const char *rest;
    const char *p;

    if (!url)
        return 0;
    if (strncmp(url, "http://", 7) == 0)
        rest = url + 7;
    else if (strncmp(url, "https://", 8) == 0)
        rest = url + 8;
    else
        return 0;

    if (*rest == '\0' || *rest == '/' || isspace((unsigned char)*rest))
        return 0;
    for (p = url; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 0x20 || c >= 0x7f)
            return 0;
    }
    return 1;
}

static int path_has_dotdot(const char *path)
{
    const char *p = path;
    while (*p) {
        if (p[0] == '.' && p[1] == '.' &&
            (p == path || p[-1] == '/') &&
            (p[2] == '/' || p[2] == '\0'))
            return 1;
        p++;
    }
    return 0;
}

int http_path_is_pkg_in_scan_dir(const char *path)
{
    static const char *dirs[] = {
        "/user/data/void_tmp/",
        "/data/voidshell/payloads/",
        "/mnt/usb3/etaHEN/games/",
        "/mnt/ext0/etaHEN/homebrew/",
        "/data/etaHEN/homebrew/",
        "/user/homebrew/lib/",
        NULL
    };
    const char *ext;
    int i;

    if (!path || path[0] != '/')
        return 0;
    if (path_has_dotdot(path) || strchr(path, '\\'))
        return 0;
    ext = strrchr(path, '.');
    if (!ext || strcasecmp(ext, ".pkg") != 0)
        return 0;
    for (i = 0; dirs[i]; i++) {
        size_t dlen = strlen(dirs[i]);
        if (strncmp(path, dirs[i], dlen) == 0 && path[dlen] != '\0')
            return 1;
    }
    /* Custom scan paths are absolute directories; accept a .pkg whose parent is listed at runtime by the caller. */
    return 0;
}
