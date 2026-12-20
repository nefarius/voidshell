/*
 * config.c — VoidShell INI configuration parser
 *
 * Config file: /data/voidshell/config.ini
 *
 * The parser is a line-by-line state machine that tracks the current
 * [Section] and dispatches key=value pairs to the appropriate globals.
 * Lines beginning with '#' or ';' are comments and are ignored.
 *
 * Section indices used internally:
 *   0 = [Settings]
 *   1 = [CustomPaths]
 *   2 = [Blacklist]
 *   3 = [Sentinel]
 *   4 = [SentinelWhitelist]
 *   5 = [SentinelGames]
 *   6 = [AutoPayloads]
 *   7 = [FanControl]
 *   8 = [ImageMount]
 *  -1 = unknown section (keys ignored)
 */

#include "config.h"
#include "types.h"
#include "fan.h"
#include "logging.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <pthread.h>
#include <time.h>

#ifndef VOIDSHELL_CONFIG_PATH
#define VOIDSHELL_CONFIG_PATH "/data/voidshell/config.ini"
#endif

/* ============================================================
 * Global config state (definitions)
 * ============================================================ */
int  g_scan_interval        = 5;
int  g_stable_window        = 10;
bool g_enable_db_patch      = true;
bool g_enable_web_server    = true;
bool g_auto_kill            = true;

bool g_fan_enabled          = false;
int  g_fan_target_temp      = 60;

bool g_sentinel_enabled     = true;
bool g_sentinel_fast_resume = true;
bool g_sentinel_debug_notify= true;
int  g_sentinel_default_delay = 10000;
int  g_sentinel_resume_delay  = 3000;

int  g_whitelist_count      = 0;
char g_whitelist[MAX_WHITELIST][0x20];

int  g_blacklist_count      = 0;
char g_blacklist[MAX_BLACKLIST][0x80];

int            g_sentinel_games_count = 0;
sentinel_game_t g_sentinel_games[MAX_SENTINEL_GAMES];

int              g_autopayload_count  = 0;
autorun_payload_t g_autopayloads[MAX_AUTOPAYLOADS];

int  g_custom_paths_count   = 0;
char g_custom_paths[MAX_CUSTOM_PATHS][0x400];

/* Config file modification time (used to detect external changes) */
static time_t g_config_mtime = 0;

/* ============================================================
 * Default config content
 * ============================================================ */
static const char DEFAULT_CONFIG[] =
    "# VOIDSHELL CONFIGURATION\n"
    "[Settings]\n"
    "ScanInterval=5\n"
    "StableWindow=10\n"
    "EnableDBPatch=true\n"
    "EnableWebServer=true\n"
    "AutoKill=true\n"
    "\n"
    "# FAN CONTROL\n"
    "[FanControl]\n"
    "Enabled=false\n"
    "TargetTemp=60\n"
    "\n"
    "# SENTINEL CONFIGURATION\n"
    "[Sentinel]\n"
    "EnableSentinel=true\n"
    "DefaultDelay=10000\n"
    "ResumeDelay=3000\n"
    "FastResume=true\n"
    "ShowDebugNotify=true\n"
    "\n"
    "[SentinelWhitelist]\n"
    "PPSA01650\n"
    "CUSA00000\n"
    "NPXS00000\n"
    "\n"
    "[SentinelGames]\n"
    "\n"
    "[AutoPayloads]\n"
    "# Filename=DelayMs\n"
    "\n"
    "[CustomPaths]\n"
    "\n"
    "[Blacklist]\n"
    "\n"
    "# IMAGE MOUNT\n"
    "[ImageMount]\n"
    "ReadOnly=1\n"
    "ScanInterval=30\n"
    "StabilityWait=5\n"
    "Backend=lvd\n"
    "# ScanPath=/mnt/usb0\n";

static void copy_bounded(char *dst, size_t dst_size, const char *src)
{
    if (dst_size == 0)
        return;
    strncpy(dst, src, dst_size - 1);
    dst[dst_size - 1] = '\0';
}

static int clamp_int(int value, int lo, int hi)
{
    if (value < lo)
        return lo;
    if (value > hi)
        return hi;
    return value;
}

static int parse_int(const char *val)
{
    return atoi(val);
}

static bool parse_true(const char *val)
{
    return strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0;
}

static void rtrim_inplace(char *s)
{
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)*(end - 1)))
        end--;
    *end = '\0';
}

static void reset_config_defaults(void)
{
    g_scan_interval          = 5;
    g_stable_window          = 10;
    g_enable_db_patch        = true;
    g_enable_web_server      = true;
    g_auto_kill              = true;

    g_sentinel_enabled       = true;
    g_sentinel_fast_resume   = true;
    g_sentinel_debug_notify  = true;
    g_sentinel_default_delay = 10000;
    g_sentinel_resume_delay  = 3000;

    g_fan_enabled            = false;
    g_fan_target_temp        = 60;

    g_whitelist_count        = 0;
    g_blacklist_count        = 0;
    g_sentinel_games_count   = 0;
    g_autopayload_count      = 0;
    g_custom_paths_count     = 0;

    memset(g_whitelist, 0, sizeof(g_whitelist));
    memset(g_blacklist, 0, sizeof(g_blacklist));
    memset(g_sentinel_games, 0, sizeof(g_sentinel_games));
    memset(g_autopayloads, 0, sizeof(g_autopayloads));
    memset(g_custom_paths, 0, sizeof(g_custom_paths));

    g_img_mount_ro           = true;
    g_img_scan_interval      = 30;
    g_img_stability_wait     = 5;
    snprintf(g_img_backend, sizeof(g_img_backend), "lvd");
    g_img_scan_paths_count   = 0;
    memset(g_img_scan_paths, 0, sizeof(g_img_scan_paths));
}

/* ============================================================
 * create_default_config  (addr 0x100930)
 * ============================================================ */
void create_default_config(void)
{
    FILE *fp = fopen(VOIDSHELL_CONFIG_PATH, "w");
    if (!fp)
        return;
    fwrite(DEFAULT_CONFIG, 1, sizeof(DEFAULT_CONFIG) - 1, fp);
    fclose(fp);
}

/* ============================================================
 * load_config  (addr 0x100990)
 * ============================================================
 * Parse /data/voidshell/config.ini.
 * Creates file with defaults if it does not exist.
 * Applies fan control ioctl if [FanControl] Enabled=true.
 */
void load_config(void)
{
    FILE *fp;
    char  line[512];
    char *p, *eq, *val;
    int   section = 0; /* default = [Settings] */
    struct stat st;

    pthread_mutex_lock(&g_config_mutex);

    reset_config_defaults();

    /* ---- Create default file if absent ---- */
    if (access(VOIDSHELL_CONFIG_PATH, F_OK) != 0) {
        fp = fopen(VOIDSHELL_CONFIG_PATH, "w");
        if (fp) {
            fwrite(DEFAULT_CONFIG, 1, sizeof(DEFAULT_CONFIG) - 1, fp);
            fclose(fp);
        }
    }

    /* Record modification time */
    if (stat(VOIDSHELL_CONFIG_PATH, &st) == 0)
        g_config_mtime = st.st_mtime;

    /* ---- Open for reading ---- */
    fp = fopen(VOIDSHELL_CONFIG_PATH, "r");
    if (!fp) {
        pthread_mutex_unlock(&g_config_mutex);
        return;
    }

    while (fgets(line, sizeof(line), fp)) {
        /* Trim leading/trailing whitespace */
        p = line;
        while (isspace((unsigned char)*p)) p++;
        rtrim_inplace(p);

        /* Skip empty lines and comments */
        if (*p == '\0' || *p == '#' || *p == ';')
            continue;

        /* ---- Section header ---- */
        if (*p == '[') {
            if (strncasecmp(p, "[Settings]",       10) == 0) { section = 0; continue; }
            if (strncasecmp(p, "[CustomPaths]",    13) == 0) { section = 1; continue; }
            if (strncasecmp(p, "[Blacklist]",      11) == 0) { section = 2; continue; }
            if (strncasecmp(p, "[Sentinel]",       10) == 0) { section = 3; continue; }
            if (strncasecmp(p, "[SentinelWhitelist]", 19) == 0) { section = 4; continue; }
            if (strncasecmp(p, "[SentinelGames]",  15) == 0) { section = 5; continue; }
            if (strncasecmp(p, "[AutoPayloads]",   14) == 0) { section = 6; continue; }
            if (strncasecmp(p, "[FanControl]",     12) == 0) { section = 7; continue; }
            if (strncasecmp(p, "[ImageMount]",     12) == 0) { section = 8; continue; }
            section = -1;
            continue;
        }

        if (section < 0)
            continue;

        /* ---- Key=Value dispatch ---- */
        switch (section) {

        case 0: /* [Settings] */
            eq = strchr(p, '=');
            if (!eq) break;
            *eq = '\0';
            rtrim_inplace(p);
            val = eq + 1;
            while (isspace((unsigned char)*val)) val++;

            if (strcasecmp(p, "ScanInterval") == 0)
                g_scan_interval = clamp_int(parse_int(val), 1, 3600);
            else if (strcasecmp(p, "StableWindow") == 0)
                g_stable_window = clamp_int(parse_int(val), 0, 3600);
            else if (strcasecmp(p, "EnableDBPatch") == 0)
                g_enable_db_patch = parse_true(val);
            else if (strcasecmp(p, "EnableWebServer") == 0)
                g_enable_web_server = parse_true(val);
            else if (strcasecmp(p, "AutoKill") == 0)
                g_auto_kill = parse_true(val);
            break;

        case 1: /* [CustomPaths] — one path per line */
            if (g_custom_paths_count < MAX_CUSTOM_PATHS) {
                int dup = 0;
                for (int i = 0; i < g_custom_paths_count; i++) {
                    if (strcmp(g_custom_paths[i], p) == 0) { dup = 1; break; }
                }
                if (!dup) {
                    copy_bounded(g_custom_paths[g_custom_paths_count],
                                 sizeof(g_custom_paths[0]), p);
                    g_custom_paths_count++;
                }
            }
            break;

        case 2: /* [Blacklist] — one title ID per line */
            if (g_blacklist_count < MAX_BLACKLIST) {
                copy_bounded(g_blacklist[g_blacklist_count],
                             sizeof(g_blacklist[0]), p);
                g_blacklist_count++;
            }
            break;

        case 3: /* [Sentinel] */
            eq = strchr(p, '=');
            if (!eq) break;
            *eq = '\0';
            rtrim_inplace(p);
            val = eq + 1;
            while (isspace((unsigned char)*val)) val++;

            if (strcasecmp(p, "EnableSentinel") == 0)
                g_sentinel_enabled = parse_true(val);
            else if (strcasecmp(p, "FastResume") == 0)
                g_sentinel_fast_resume = parse_true(val);
            else if (strcasecmp(p, "ShowDebugNotify") == 0)
                g_sentinel_debug_notify = parse_true(val);
            else if (strcasecmp(p, "DefaultDelay") == 0)
                g_sentinel_default_delay = clamp_int(parse_int(val), 0, 600000);
            else if (strcasecmp(p, "ResumeDelay") == 0)
                g_sentinel_resume_delay = clamp_int(parse_int(val), 0, 600000);
            break;

        case 4: /* [SentinelWhitelist] — one title ID per line */
            if (g_whitelist_count < MAX_WHITELIST) {
                copy_bounded(g_whitelist[g_whitelist_count],
                             sizeof(g_whitelist[0]), p);
                g_whitelist_count++;
            }
            break;

        case 5: /* [SentinelGames] — TitleId=DelayMs */
            eq = strchr(p, '=');
            if (!eq) break;
            *eq = '\0';
            rtrim_inplace(p);
            val = eq + 1;
            while (isspace((unsigned char)*val)) val++;
            if (g_sentinel_games_count < MAX_SENTINEL_GAMES) {
                copy_bounded(g_sentinel_games[g_sentinel_games_count].titleId,
                             sizeof(g_sentinel_games[0].titleId), p);
                g_sentinel_games[g_sentinel_games_count].delayMs =
                    clamp_int(parse_int(val), 0, 600000);
                g_sentinel_games_count++;
            }
            break;

        case 6: /* [AutoPayloads] — Filename=DelayMs */
            eq = strchr(p, '=');
            if (!eq) break;
            *eq = '\0';
            rtrim_inplace(p);
            val = eq + 1;
            while (isspace((unsigned char)*val)) val++;
            if (g_autopayload_count < MAX_AUTOPAYLOADS) {
                copy_bounded(g_autopayloads[g_autopayload_count].filename,
                             sizeof(g_autopayloads[0].filename), p);
                g_autopayloads[g_autopayload_count].delayMs =
                    clamp_int(parse_int(val), 0, 600000);
                g_autopayloads[g_autopayload_count].enabled = true;
                g_autopayload_count++;
            }
            break;

        case 7: /* [FanControl] */
            eq = strchr(p, '=');
            if (!eq) break;
            *eq = '\0';
            rtrim_inplace(p);
            val = eq + 1;
            while (isspace((unsigned char)*val)) val++;

            if (strcasecmp(p, "Enabled") == 0)
                g_fan_enabled = parse_true(val);
            else if (strcasecmp(p, "TargetTemp") == 0)
                g_fan_target_temp = clamp_int(parse_int(val), 40, 85);
            break;

        case 8: /* [ImageMount] */
            eq = strchr(p, '=');
            if (!eq) break;
            *eq = '\0';
            rtrim_inplace(p);
            val = eq + 1;
            while (isspace((unsigned char)*val)) val++;

            if (strcasecmp(p, "ReadOnly") == 0)
                g_img_mount_ro = (atoi(val) != 0) || parse_true(val);
            else if (strcasecmp(p, "ScanInterval") == 0)
                g_img_scan_interval = clamp_int(parse_int(val), 1, 3600);
            else if (strcasecmp(p, "StabilityWait") == 0)
                g_img_stability_wait = clamp_int(parse_int(val), 0, 3600);
            else if (strcasecmp(p, "Backend") == 0)
                snprintf(g_img_backend, sizeof(g_img_backend), "%s", val);
            else if (strcasecmp(p, "ScanPath") == 0 && g_img_scan_paths_count < 16) {
                snprintf(g_img_scan_paths[g_img_scan_paths_count],
                         sizeof(g_img_scan_paths[0]), "%s", val);
                g_img_scan_paths_count++;
            }
            break;
        }
    }

    fclose(fp);

    /* Apply fan control immediately if enabled */
    if (g_fan_enabled)
        apply_fan_control();

    pthread_mutex_unlock(&g_config_mutex);
}
