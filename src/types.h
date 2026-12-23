#ifndef TYPES_H
#define TYPES_H

#include <stdint.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>

/* ============================================================
 * VoidShell — Shared Types and Globals
 * Binary:  voidshell.elf  (x86-64, FreeBSD/PS5)
 * Version: frozen legacy "V1.1"; public version is VOIDSHELL_SEMVER
 * Author:  VoidWhisper
 * ============================================================ */

/* Frozen and deprecated. GET /api/version and GET /api/stats keep "version":"V1.1"
 * so older consumers that require the field keep working. Never bump, repurpose, or
 * delete this string. Display and release identity use VOIDSHELL_SEMVER. */
#define VOIDSHELL_VERSION  "V1.1"

/* Canonical public SemVer of this build, reported as "semver" by GET /api/version
 * and GET /api/stats (upstream has no such field). Release and CI builds stamp it
 * from Git v* tags via -DVOIDSHELL_SEMVER (scripts/resolve-version.sh, Makefile,
 * and Dockerfile). Keep the fallback as a non-release sentinel so unstamped builds
 * never impersonate a release. */
#ifndef VOIDSHELL_SEMVER
#define VOIDSHELL_SEMVER   "0.0.0-dev"
#endif

/* ----------------------------------------------------------
 * game_info struct — layout recovered from get_game_info_extended()
 *
 *  +0x000  titleId[0x20]         -- "PPSA01234"
 *  +0x020  titleName[0x100]      -- display name (UTF-8)
 *  +0x120  contentVersion[0x10]  -- "01.00" / "00"
 *  +0x130  regionCode[4+1]       -- first 4 chars of titleId (e.g. "PPSA")
 *  +0x134  <padding>
 * ---------------------------------------------------------- */
typedef struct {
    char titleId[0x20];          /* e.g. "PPSA01234"           */
    char titleName[0x100];       /* localised display name      */
    char contentVersion[0x10];   /* "01.00"                    */
    char regionCode[5];          /* first 4 chars + NUL        */
} game_info_t;

/* ----------------------------------------------------------
 * Library entry.  g_library holds up to 200 entries.
 * ---------------------------------------------------------- */
#define LIBRARY_MAX_ENTRIES  200

typedef struct {
    char titleId[0x20];
    char titleName[0x100];
    char contentVersion[0x10];
    char regionCode[5];
    char type[4];          /* "PS5" or "PS4" */
    char fullPath[0x400];
    char exists;           /* 1 when the title is present on disk */
} library_entry_t;

#define PATH_CACHE_SLOTS  512
#define PATH_CACHE_PATH   0x420

typedef struct {
    char path[PATH_CACHE_PATH];
    char valid;
} path_cache_entry_t;

/* ----------------------------------------------------------
 * Sentinel game entry (from [SentinelGames] config section)
 * stride 0x24, max 50 entries
 * ---------------------------------------------------------- */
typedef struct {
    char  titleId[0x20];  /* game title ID        */
    int   delayMs;        /* delay override (ms)  */
} sentinel_game_t;

/* ----------------------------------------------------------
 * AutoPayload entry (from [AutoPayloads] config section)
 * stride 0x48, max 50 entries
 * ---------------------------------------------------------- */
typedef struct {
    char  filename[0x40];  /* payload filename in /data/voidshell/payloads */
    int   delayMs;         /* sleep before sending (converted to us)       */
    bool  enabled;         /* true if entry is valid                       */
} autorun_payload_t;

/* ----------------------------------------------------------
 * Config globals (recovered from load_config / main)
 * ---------------------------------------------------------- */
extern int  g_scan_interval;        /* [Settings] ScanInterval (seconds)   */
extern int  g_stable_window;        /* [Settings] StableWindow             */
extern bool g_enable_db_patch;      /* [Settings] EnableDBPatch            */
extern bool g_enable_web_server;    /* [Settings] EnableWebServer          */
extern bool g_auto_kill;            /* [Settings] AutoKill                 */

extern bool g_fan_enabled;          /* [FanControl] Enabled                */
extern int  g_fan_target_temp;      /* [FanControl] TargetTemp (°C)        */

extern bool g_sentinel_enabled;     /* [Sentinel] EnableSentinel           */
extern bool g_sentinel_fast_resume; /* [Sentinel] FastResume               */
extern bool g_sentinel_debug_notify;/* [Sentinel] ShowDebugNotify          */
extern int  g_sentinel_default_delay;/* [Sentinel] DefaultDelay (ms)       */
extern int  g_sentinel_resume_delay; /* [Sentinel] ResumeDelay (ms)        */

/* Whitelist / blacklist / game arrays */
#define MAX_WHITELIST    50
#define MAX_BLACKLIST    50
#define MAX_SENTINEL_GAMES 50
#define MAX_AUTOPAYLOADS   50
#define MAX_CUSTOM_PATHS   50

extern int  g_whitelist_count;
extern char g_whitelist[MAX_WHITELIST][0x20];

extern int  g_blacklist_count;
extern char g_blacklist[MAX_BLACKLIST][0x80];

extern int            g_sentinel_games_count;
extern sentinel_game_t g_sentinel_games[MAX_SENTINEL_GAMES];

extern int              g_autopayload_count;
extern autorun_payload_t g_autopayloads[MAX_AUTOPAYLOADS];

extern int  g_custom_paths_count;
extern char g_custom_paths[MAX_CUSTOM_PATHS][0x400];

/* ----------------------------------------------------------
 * Runtime state globals
 * ---------------------------------------------------------- */
extern _Atomic int   g_running;       /* main loop guard (1 = run)          */
extern _Atomic int   g_paused;        /* scanner paused flag                */
extern _Atomic int   g_cmd_rescan;    /* command: trigger rescan            */
extern char          g_cmd_launch_id[0x20]; /* command: title ID to launch  */
extern _Atomic int   g_library_dirty; /* set when library needs refresh     */
extern char          g_ip_address[0x20]; /* detected local IP               */
extern int           g_session_count; /* number of apps installed this session */

extern pthread_t     g_tid_webserver; /* web server thread handle           */
extern pthread_mutex_t g_sentinel_mutex;
extern pthread_mutex_t g_lib_mutex;
extern pthread_mutex_t g_stats_mutex;
extern pthread_mutex_t g_config_mutex;
extern pthread_mutex_t g_session_mutex;
extern pthread_mutex_t g_cmd_mutex;
extern pthread_mutex_t g_pkg_mutex;

/* ----------------------------------------------------------
 * Sentinel state (protected by g_sentinel_mutex)
 * ---------------------------------------------------------- */
extern char        g_s_current_id[0x20];      /* title ID of foreground game       */
extern int         g_s_current_state;         /* 0x454d4147 = "GAME", 0x554e454d = "MENU" */
extern int         g_s_is_resume_event;       /* non-zero on resume               */
extern int         g_s_in_control_center;     /* 1 when control centre is open    */
extern _Atomic int g_sentinel_override;       /* manual override flag             */
extern _Atomic int g_in_rest_mode;            /* console in rest/suspend mode     */

/* ----------------------------------------------------------
 * Library / stats
 * ---------------------------------------------------------- */
extern library_entry_t g_library[LIBRARY_MAX_ENTRIES];
extern int  g_lib_count;   /* total entries in g_library   */
extern int  g_stat_total;
extern int  g_stat_ps5;
extern int  g_stat_ps4;

extern int  g_temp_cpu;          /* CPU temperature (degrees)     */
extern int  g_temp_soc;          /* SoC temperature (degrees)     */
extern char g_sys_uptime[0x40];  /* formatted uptime string       */

/* ----------------------------------------------------------
 * Kernel exploit state (kstuff)
 * ---------------------------------------------------------- */
extern uint64_t g_sysentvec;      /* kernel address of sysentvec struct     */
extern uint64_t g_sysentvec_ps4;  /* same for PS4-compat sysentvec          */
extern uint64_t KERNEL_ADDRESS_DATA_BASE; /* kernel data base (kstuff)      */

/* Security trip wire — set if exploit fails */
extern _Atomic int g_security_trip;

/* ----------------------------------------------------------
 * PKG server
 * ---------------------------------------------------------- */
extern char g_pkg_status_log[0x400]; /* last PKG install status string      */
extern char g_pkg_list_json[0x3e800];/* JSON list of available PKGs         */

/* ----------------------------------------------------------
 * Scan path table (NULL-terminated array of char pointers)
 * Default paths populated from kstuff/etaHEN paths at startup.
 * ---------------------------------------------------------- */
extern char *SCAN_PATHS[];  /* default scan paths (NULL-terminated)         */

/* ----------------------------------------------------------
 * Session tracking
 * ---------------------------------------------------------- */
extern char g_session_installed[200][0x20]; /* title IDs installed this boot */

/* ----------------------------------------------------------
 * Path-cache for processed paths (avoids re-processing)
 * ---------------------------------------------------------- */
extern path_cache_entry_t path_cache[PATH_CACHE_SLOTS];

/* ----------------------------------------------------------
 * Scan-path sentinel data (recovered from thread_sentinel_logic)
 * ---------------------------------------------------------- */
/* Sentinel override flag written by REST API */
/* g_sentinel_override above */

/* ----------------------------------------------------------
 * Notification helper imported at runtime via dlsym
 * ---------------------------------------------------------- */
extern void *f_sceNotificationSend;

/* ---- Image mount types (ported from ShadowMountPlus) ---- */
#define MAX_IMAGE_MOUNTS   64
#define IMAGE_MOUNT_BASE   "/data/imgmnt"

typedef enum {
    IMAGE_FS_UNKNOWN = 0,
    IMAGE_FS_EXFAT,
    IMAGE_FS_UFS,       /* .ffpkg */
    IMAGE_FS_PFS,       /* .ffpfs */
} image_fs_type_e;

typedef enum {
    ATTACH_BACKEND_NONE = 0,
    ATTACH_BACKEND_LVD,
    ATTACH_BACKEND_MD,
} attach_backend_e;

typedef struct {
    char             path[1024];        /* absolute source image path   */
    char             mount_point[1024]; /* mount directory              */
    int              unit_id;           /* lvdN / mdN unit number       */
    attach_backend_e backend;
    bool             valid;
} image_mount_entry_t;

extern image_mount_entry_t image_cache[MAX_IMAGE_MOUNTS];

/* Image mount config (set by config.c, read by image_mount.c) */
extern bool g_img_mount_ro;          /* [ImageMount] ReadOnly      */
extern int  g_img_scan_interval;     /* [ImageMount] ScanInterval  */
extern int  g_img_stability_wait;    /* [ImageMount] StabilityWait */
extern char g_img_backend[8];        /* [ImageMount] Backend "lvd"/"md" */
extern int  g_img_scan_paths_count;
extern char g_img_scan_paths[16][1024]; /* [ImageMount] ScanPath= lines */

#endif /* TYPES_H */
