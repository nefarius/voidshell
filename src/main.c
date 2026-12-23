/* main.c -- VoidShell entry point, startup, and top-level threads
 *
 * PS5 homebrew system management daemon.
 * Binary:  voidshell.elf  |  Version: V1.1  |  Author: VoidWhisper
 *
 * EXPIRY CHECK (beta gate) -- PATCHED IN ANALYZED BINARY:
 *   Original valid window was Feb 8-20 2026 only.
 *   Three NOP patches (90 90 90 90 90 90) applied at file offsets:
 *     FILE 0x71db  (VA 0x1031db)  JNZ  -- year == 2026 check
 *     FILE 0x71e5  (VA 0x1031e5)  JNZ  -- month == Feb check
 *     FILE 0x720e  (VA 0x10320e)  JNC  -- day in range 8-20 check
 *   Version string patched at FILE 0x128c0d (VA 0x224c0d):
 *     "V1.00 - Pre-Beta" -> "V1.01 Pre-Beta"
 *
 *   NOTE: ELF PT_LOAD maps VA 0x100000 -> file offset 0x4000
 *         Correct offset formula: file_off = (VA - 0x100000) + 0x4000
 */

#include "main.h"
#include "types.h"
#include "logging.h"
#include "utils.h"
#include "config.h"
#include "kernel.h"
#include "install.h"
#include "sentinel.h"
#include "webserver.h"
#include "image_mount.h"
#include "instance.h"
#include "ps5_sdk.h"
#include "launch.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <errno.h>

static pthread_mutex_t g_main_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_main_cond  = PTHREAD_COND_INITIALIZER;
static clockid_t       g_main_clock = CLOCK_REALTIME;
static unsigned        g_main_wake_gen;

static void init_main_cond(void)
{
    pthread_condattr_t attr;

    if (pthread_condattr_init(&attr) != 0)
        return;
#ifdef CLOCK_MONOTONIC
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
        pthread_cond_init(&g_main_cond, &attr) == 0) {
        g_main_clock = CLOCK_MONOTONIC;
    }
#endif
    pthread_condattr_destroy(&attr);
}

void wake_main_loop(void)
{
    pthread_mutex_lock(&g_main_mutex);
    g_main_wake_gen++;
    pthread_cond_broadcast(&g_main_cond);
    pthread_mutex_unlock(&g_main_mutex);
}

static unsigned main_wake_generation(void)
{
    unsigned gen;

    pthread_mutex_lock(&g_main_mutex);
    gen = g_main_wake_gen;
    pthread_mutex_unlock(&g_main_mutex);
    return gen;
}

static void on_shutdown_signal(int sig)
{
    (void)sig;
    atomic_store(&g_running, 0);
}

/* Wait for the scan interval, but return immediately if wake_main_loop()
 * ran after `seen_gen` was sampled. That covers a launch or rescan that
 * arrives while the main thread is scanning and not yet waiting. */
static void wait_main_loop_until(int timeout_ms, unsigned seen_gen)
{
    while (timeout_ms > 0 && atomic_load(&g_running)) {
        struct timespec ts;
        int slice = timeout_ms > 200 ? 200 : timeout_ms;
        int woken;

        clock_gettime(g_main_clock, &ts);
        ts.tv_sec += slice / 1000;
        ts.tv_nsec += (long)(slice % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock(&g_main_mutex);
        woken = 0;
        if (atomic_load(&g_running) && g_main_wake_gen == seen_gen)
            pthread_cond_timedwait(&g_main_cond, &g_main_mutex, &ts);
        if (g_main_wake_gen != seen_gen)
            woken = 1;
        pthread_mutex_unlock(&g_main_mutex);
        if (woken)
            return;
        timeout_ms -= slice;
    }
}

/* ---- init_work_dirs  (0x1004f0) ---- */
/*
 * Ensure the VoidShell working directory tree exists,
 * creating any missing folders with chmod 0777.
 *
 * Directories ensured:
 *   /data/voidshell
 *   /data/voidshell/www
 *   /data/voidshell/logs
 *   /data/voidshell/payloads
 */
int init_work_dirs(void)
{
    struct stat st;

    if (stat("/data/voidshell", &st) != 0)
        mkdir("/data/voidshell", 0777);

    if (stat("/data/voidshell/www", &st) != 0)
        mkdir("/data/voidshell/www", 0777);

    if (stat("/data/voidshell/logs", &st) != 0)
        mkdir("/data/voidshell/logs", 0777);

    if (stat("/data/voidshell/payloads", &st) != 0)
        mkdir("/data/voidshell/payloads", 0777);

    if (stat("/data/voidshell/history", &st) != 0)
        mkdir("/data/voidshell/history", 0777);

    return 1;
}

/* ---- write_pid_file ---- */
void write_pid_file(void)
{
    if (pidfile_write(VOIDSHELL_PID_PATH, (int)getpid()) != 0)
        log_startup("Could not write %s", VOIDSHELL_PID_PATH);
    log_startup("Process Init (PID: %d) - VoidShell %s (Nefarius fork)",
                getpid(), VOIDSHELL_SEMVER);
}

static int instance_list_procs(instance_process_cb cb, void *ctx)
{
    return list_processes((process_cb)cb, ctx);
}

static int instance_kill(int pid, int sig)
{
    return kill((pid_t)pid, sig);
}

static void instance_sleep_ms(int ms)
{
    if (ms > 0)
        usleep((useconds_t)ms * 1000);
}

static void name_this_process(void)
{
#ifdef SYS_thr_set_name
    syscall(SYS_thr_set_name, -1, VOIDSHELL_PROC_NAME);
#endif
}

/* ---- init_mutexes ---- */
void init_mutexes(void)
{
    /* Mutexes are statically initialised in globals.c so load_config()
     * can lock g_config_mutex during startup, before this call. */
}

/* ---- detect_local_ip ---- */
/*
 * Auto-detect the PS5's local IP by opening a UDP socket and connecting
 * to 8.8.8.8:53 (no packets actually sent).  getsockname() then reveals
 * the outbound interface address, which is stored in g_ip_address.
 */
void detect_local_ip(void)
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock >= 0) {
        struct sockaddr_in dns;
        memset(&dns, 0, sizeof(dns));
        dns.sin_family      = AF_INET;
        dns.sin_port        = htons(53);
        dns.sin_addr.s_addr = inet_addr("8.8.8.8");
        if (connect(sock, (struct sockaddr *)&dns, sizeof(dns)) == 0) {
            struct sockaddr_in local;
            socklen_t local_len = sizeof(local);
            char ip_buf[sizeof(g_ip_address)] = {0};
            if (getsockname(sock, (struct sockaddr *)&local, &local_len) == 0 &&
                inet_ntop(AF_INET, &local.sin_addr, ip_buf, sizeof(ip_buf)) != NULL) {
                pthread_mutex_lock(&g_stats_mutex);
                memcpy(g_ip_address, ip_buf, sizeof(g_ip_address));
                g_ip_address[sizeof(g_ip_address) - 1] = '\0';
                pthread_mutex_unlock(&g_stats_mutex);
            }
        }
        close(sock);
    }
}

static void sleep_interruptible_ms(int ms)
{
    while (ms > 0 && atomic_load(&g_running)) {
        int slice = ms > 100 ? 100 : ms;
        usleep((useconds_t)slice * 1000);
        ms -= slice;
    }
}

/* ---- thread_stats_monitor  (0x102970) ---- */
/*
 * Polls system metrics every 2 seconds:
 *   - CPU temperature via sceKernelGetCpuTemperature()
 *   - SoC temperature via sceKernelGetSocSensorTemperature(0, ...)
 *   - System uptime via sysctl({CTL_KERN=1, KERN_BOOTTIME=21}, ...)
 *     formatted as HH:MM and stored in g_sys_uptime
 *
 * On the first tick, calls check_running_app_state() to detect a
 * game that was already running when VoidShell started.
 *
 * Time-jump detection: if difftime(now, last_time) exceeds a threshold
 * (DAT_0021f0a0, approximately 10-15 s), assumes the system woke from
 * Rest Mode, logs the event, waits 5 s, then calls restart_webserver().
 *
 * sysctl MIB for uptime:
 *   mib[0] = CTL_KERN  (1)
 *   mib[1] = KERN_BOOTTIME (21)   -- returns struct timeval
 */
void *thread_stats_monitor(void *arg)
{
    (void)arg;
    time_t  t_start  = time(NULL);
    int     first    = 1;

    if (!g_running)
        return NULL;

    do {
        int    cpu_temp = 0;
        int    soc_temp = 0;
        char   uptime_str[64] = "Unknown";

        /* Read temperatures */
        sceKernelGetCpuTemperature(&cpu_temp);
        sceKernelGetSocSensorTemperature(0, &soc_temp);

        /* Read boot time via sysctl */
        {
            struct timeval boot_tv;
            size_t tv_len = sizeof(boot_tv);
            int mib[2] = { 1 /* CTL_KERN */, 21 /* KERN_BOOTTIME */ };
            if (sysctl(mib, 2, &boot_tv, &tv_len, NULL, 0) != -1) {
                time_t now_t = time(NULL);
                long   up_s  = (long)(now_t - boot_tv.tv_sec);
                long   up_m;
                long   up_h;
                if (up_s < 0)
                    up_s = 0;
                up_m = up_s / 60;
                up_h = up_m / 60;
                snprintf(uptime_str, sizeof(uptime_str), "%02ld:%02ld",
                         up_h, up_m % 60);
            }
        }

        /* Update shared stats under mutex */
        pthread_mutex_lock(&g_stats_mutex);
        g_temp_cpu = cpu_temp;
        g_temp_soc = soc_temp;
        strncpy(g_sys_uptime, uptime_str, sizeof(g_sys_uptime) - 1);
        g_sys_uptime[sizeof(g_sys_uptime) - 1] = '\0';
        pthread_mutex_unlock(&g_stats_mutex);

        /* First-tick: detect already-running game */
        if (first) {
            check_running_app_state();
            first = 0;
        }

        sleep_interruptible_ms(2000);
        if (!atomic_load(&g_running))
            break;

        /* Time-jump / wake detection */
        time_t t_now = time(NULL);
        double elapsed = difftime(t_now, t_start);
        if (elapsed > 30.0 /* DAT_0021f0a0 threshold */) {
            log_debug("CORE: System time jump detected (Wake?). Restarting services.");
            notify_system("VoidShell: Wake Detected (Time Jump)");
            sleep_interruptible_ms(5000);
            if (atomic_load(&g_running))
                restart_webserver();
            /* Reset baseline after wake handling so a long wake/restart does not
             * trigger a second spurious restart on the next 2 s tick. */
            t_start = time(NULL);
        } else {
            t_start = t_now;
        }

    } while (atomic_load(&g_running));

    return NULL;
}

/* ---- thread_autorun_payloads  (0x105b40) ---- */
/*
 * Runs once at startup after a 3-second initial delay.
 * Iterates g_autopayloads[] (count = g_autopayload_count).
 * For each entry with the enabled flag set:
 *   1. Waits entry->delay_ms * 1000 microseconds
 *   2. Calls send_payload(entry->filename) to inject via port 15651
 *   3. Logs success / failure
 *
 * Payload struct layout (0x48 bytes each):
 *   +0x00  char filename[0x40]   -- payload filename (in /data/voidshell/payloads/)
 *   +0x40  int  delay_ms         -- delay before sending, in milliseconds
 *   +0x44  char enabled          -- non-zero = enabled
 */
void *thread_autorun_payloads(void *arg)
{
    autorun_payload_t items[MAX_AUTOPAYLOADS];
    int count;

    (void)arg;
    sleep_interruptible_ms(3000);
    if (!atomic_load(&g_running))
        return NULL;

    pthread_mutex_lock(&g_config_mutex);
    count = g_autopayload_count;
    if (count < 0)
        count = 0;
    if (count > MAX_AUTOPAYLOADS)
        count = MAX_AUTOPAYLOADS;
    if (count > 0)
        memcpy(items, g_autopayloads, (size_t)count * sizeof(items[0]));
    pthread_mutex_unlock(&g_config_mutex);

    for (int i = 0; i < count && atomic_load(&g_running); i++) {
        autorun_payload_t *p = &items[i];
        if (!p->enabled)
            continue;
        log_debug("AUTORUN: Waiting %dms for %s", p->delayMs, p->filename);
        sleep_interruptible_ms(p->delayMs);
        if (!atomic_load(&g_running))
            break;
        if (send_payload(p->filename))
            log_debug("AUTORUN: %s injected", p->filename);
    }

    return NULL;
}

/* ---- thread_image_scan_loop ---- */
/*
 * Dedicated thread that periodically scans configured paths for image files
 * (.exfat, .ffpkg, .ffpfs) and mounts them via the image_mount engine.
 * Interval is driven by g_img_scan_interval (from [ImageMount] config).
 */
static void *thread_image_scan_loop(void *arg)
{
    (void)arg;
    image_mount_init();
    while (atomic_load(&g_running)) {
        if (!atomic_load(&g_paused))
            image_mount_scan();
        {
            int interval;
            pthread_mutex_lock(&g_config_mutex);
            interval = g_img_scan_interval;
            pthread_mutex_unlock(&g_config_mutex);
            if (interval < 1)
                interval = 1;
            sleep_interruptible_ms(interval * 1000);
        }
    }
    return NULL;
}

/* ---- main  (0x103180) ---- */
/*
 * VoidShell daemon entry point.
 *
 * STARTUP SEQUENCE:
 *   1. Privilege escalation: setuid(0) + kernel_set_ucred_authid
 *   2. check_integrity()          -- ensure /data/voidshell dirs exist
 *   3. Date expiry check          -- beta gate, patched out in analyzed binary
 *   4. init_kernel_offsets()      -- firmware detection + kstuff init
 *   5. load_config()              -- parse /data/voidshell/config.ini
 *   6. Stop any running VoidShell, bind port 7007, then write the PID file
 *   7. Initialize mutexes: g_lib_mutex, g_sentinel_mutex, g_stats_mutex
 *   8. Auto-detect local IP via UDP socket to 8.8.8.8:53 + getsockname
 *   9. Spawn thread_web_server    -- port 7007 (if g_enable_web_server)
 *  10. Spawn thread_stats_monitor, thread_autorun_payloads
 *  11. Sleep 5 s
 *  12. Show startup notification
 *  13. refresh_library()
 *  14. Initial scan of all paths
 *  15. Spawn thread_klog_monitor, thread_sentinel_logic
 *  16. mkdir /user/data/void_tmp
 *  17. Spawn thread_pkg_server
 *  18. Enter main scan loop
 *
 * MAIN LOOP:
 *   - If g_cmd_rescan: refresh_library(), clear path cache
 *   - If g_cmd_launch_id set: call sceSystemServiceLaunchApp
 *   - If g_library_dirty: refresh_library()
 *   - Scan all default + custom paths via process_path()
 *   - Sleep g_scan_interval * 1000000 us (config-driven, or 1 s if paused)
 */
int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_shutdown_signal);
    signal(SIGINT, on_shutdown_signal);

    /* --- 1. Privilege escalation --- */
    setuid(0);
    /* setgid(0) omitted — not exported by ps5-payload-sdk libkernel_sys;
     * actual privilege escalation is performed by kernel_set_ucred_authid. */
    kernel_set_ucred_authid(0xffffffff, 0x4801000000000013ULL);

    /* --- 2. Ensure directory tree exists --- */
    init_work_dirs();

    /* --- 4. Kernel / kstuff init --- */
    if (!init_kernel_offsets()) {
        log_startup("SENTINEL: Kernel init failed. Kstuff interactions disabled.");
    }

    /* --- 5. Load configuration --- */
    load_config();

    /* --- 6. Replace a running copy, bind port 7007, then write the PID file --- */
    if (instance_terminate_existing(VOIDSHELL_PID_PATH, VOIDSHELL_PROC_NAME,
                                    (int)getpid(), instance_list_procs, instance_kill,
                                    instance_sleep_ms) != 0) {
        log_startup("Could not stop a running VoidShell instance.");
        return 1;
    }

    if (g_enable_web_server && webserver_bind() != 0) {
        log_startup("REST: bind port %d failed (%s). Another copy may still hold the port.",
                    WEBSERVER_PORT, strerror(errno));
        return 1;
    }

    name_this_process();
    write_pid_file();

    /* --- 7. Initialize mutexes and monotonic condvar --- */
    init_mutexes();
    init_main_cond();

    /* Background threads joined cleanly on shutdown so teardown cannot race
     * with restart_webserver(), image_mount_scan(), or autorun payloads. */
    pthread_t tid_img, tid_stats, tid_autorun, tid_klog, tid_sentinel;
    int img_started      = 0;
    int stats_started    = 0;
    int autorun_started  = 0;
    int klog_started     = 0;
    int sentinel_started = 0;

    /* --- 7b. Spawn image scanner thread --- */
    if (pthread_create(&tid_img, NULL, thread_image_scan_loop, NULL) == 0)
        img_started = 1;

    /* --- 8. Auto-detect local IP via UDP connect trick --- */
    detect_local_ip();

    /* --- 9. Initial library refresh so /api/library is ready when HTTP starts --- */
    refresh_library();

    /* --- 10. Spawn web server thread (if enabled) --- */
    if (g_enable_web_server) {
        webserver_start_rest();
    }

    /* --- 11. Spawn stats and autorun threads --- */
    if (pthread_create(&tid_stats, NULL, thread_stats_monitor, NULL) == 0)
        stats_started = 1;
    if (pthread_create(&tid_autorun, NULL, thread_autorun_payloads, NULL) == 0)
        autorun_started = 1;

    /* --- 12. Startup notification --- */
    {
        char ip_copy[sizeof(g_ip_address)];
        pthread_mutex_lock(&g_stats_mutex);
        memcpy(ip_copy, g_ip_address, sizeof(ip_copy));
        ip_copy[sizeof(ip_copy) - 1] = '\0';
        pthread_mutex_unlock(&g_stats_mutex);
        notify_system("VoidShell %s Loaded\nNefarius fork (original: VoidWhisper)\nhttp://%s:%d",
                      VOIDSHELL_SEMVER, ip_copy, WEBSERVER_PORT);
    }

    /* --- 14. Initial scan of all paths --- */
    scan_all_paths();

    /* --- 15. Spawn klog monitor and sentinel threads --- */
    if (pthread_create(&tid_klog, NULL, thread_klog_monitor, NULL) == 0)
        klog_started = 1;
    if (pthread_create(&tid_sentinel, NULL, thread_sentinel_logic, NULL) == 0)
        sentinel_started = 1;

    /* --- 16. Create PKG temp upload directory --- */
    mkdir("/user/data/void_tmp", 0777);

    /* --- 17. Spawn PKG install server --- */
    webserver_start_pkg();

    /* --- 18. Main scan loop --- */
    while (atomic_load(&g_running)) {
        int sleep_ms = 1000;  /* default: 1 s (used when paused) */
        char launch_id[0x20];
        unsigned wake_gen = main_wake_generation();

        /* Launch is accepted even while the scanner is paused. */
        pthread_mutex_lock(&g_cmd_mutex);
        memcpy(launch_id, g_cmd_launch_id, sizeof(launch_id));
        if (launch_id[0] != '\0')
            memset(g_cmd_launch_id, 0, sizeof(g_cmd_launch_id));
        pthread_mutex_unlock(&g_cmd_mutex);

        if (launch_id[0] != '\0') {
            int foreground_user_id = -1;
            int user_rc = ps5_get_foreground_user(&foreground_user_id);
            const char *error = launch_foreground_user_error(user_rc, foreground_user_id);
            if (error) {
                log_debug("LAUNCH: %s for %s (rc=0x%x)",
                          error, launch_id, (unsigned int)user_rc);
            } else {
                int rc = launch_app_ps5(launch_id, (unsigned int)foreground_user_id);
                if (rc < 0)
                    log_debug("LAUNCH: sceSystemServiceLaunchApp(%s) failed (rc=0x%x)",
                              launch_id, rc);
            }
        }

        if (!atomic_load(&g_paused)) {
            /* Handle explicit rescan command */
            if (atomic_exchange(&g_cmd_rescan, 0)) {
                notify_system("Rescan Requested");
                refresh_library();
                for (int ci = 0; ci < PATH_CACHE_SLOTS; ci++)
                    path_cache[ci].valid = 0;
            }

            /* Refresh library if dirty flag set by another thread */
            if (atomic_exchange(&g_library_dirty, 0)) {
                refresh_library();
            }

            /* Scan all homebrew paths */
            scan_all_paths();

            /* Use config-driven scan interval */
            pthread_mutex_lock(&g_config_mutex);
            sleep_ms = g_scan_interval * 1000;
            pthread_mutex_unlock(&g_config_mutex);
        }

        wait_main_loop_until(sleep_ms, wake_gen);
    }

    webserver_request_stop();
    if (stats_started)
        pthread_join(tid_stats, NULL);
    if (klog_started)
        pthread_join(tid_klog, NULL);
    if (sentinel_started)
        pthread_join(tid_sentinel, NULL);
    if (autorun_started)
        pthread_join(tid_autorun, NULL);
    if (img_started)
        pthread_join(tid_img, NULL);

    webserver_shutdown();
    ps5_launch_shutdown();
    image_mount_shutdown();
    pidfile_remove_if_owned(VOIDSHELL_PID_PATH, (int)getpid());
    return 0;
}
