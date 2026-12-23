/* webserver.h -- VoidShell HTTP REST server and PKG server */
#ifndef WEBSERVER_H
#define WEBSERVER_H

/* Thread entry points */
void *thread_web_server(void *arg);
void *thread_pkg_server(void *arg);

/* Bind and listen on WEBSERVER_PORT. Returns 0, or -1 with errno set. */
int webserver_bind(void);

/* Start/stop the REST and PKG server threads under lifecycle locking. */
int  webserver_start_rest(void);
int  webserver_start_pkg(void);
void webserver_shutdown(void);

/* Called by sentinel / stats monitor to restart the web servers after wake */
void restart_webserver(void);

/* HTTP helpers */
void send_response(int sock, const char *content_type, const char *body,
                   long body_len, int no_cache);
void send_cors_response(int sock, const char *status, const char *content_type,
                        const char *body);

/* Individual request handlers */
void serve_dashboard(int sock);
void serve_asset(int sock, const char *title_id, const char *asset_type);
void handle_client(int sock);
void handle_pkg_upload_optimized(int sock, char *request, int request_len);

/* PKG server helpers */
void scan_pkgs_to_json(void);
void pkg_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Payload injection (send ELF to localhost:9021) */
int send_payload(const char *filename);

/* Stop the REST listener so restart_webserver() can join the thread. */
void webserver_request_stop(void);

/* Library scan */
void scan_all_paths(void);
void process_path(const char *dir_path);
void refresh_library(void);

/* Look up the current user, initializing UserService if the SDK requires it. */
int ps5_get_foreground_user(int *user_id);
/* Release UserService after the main loop and the REST launch worker stop. */
void ps5_launch_shutdown(void);

/* Launch title_id for user_id via sceSystemServiceLaunchApp. Serialized so an
 * async main-loop launch and a wait=1 worker cannot call the SDK together.
 * Returns the SDK result (app id when >= 0). */
int launch_app_ps5(const char *title_id, unsigned int user_id);

/* PKG server globals */
extern char  g_pkg_status_log[0x400];
extern char  g_pkg_list_json[0x3e800];

/* Web server port */
#define WEBSERVER_PORT  7007
#define PKGSERVER_PORT  9200
#define ELFLDR_PORT     9021

/* Default scan paths (NULL-terminated, from binary data) */
extern const char *DEFAULT_SCAN_PATHS[];

#endif /* WEBSERVER_H */
