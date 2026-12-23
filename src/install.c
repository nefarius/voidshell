/* install.c -- VoidShell homebrew installation pipeline */
#include "install.h"
#include "types.h"
#include "logging.h"
#include "utils.h"
#include "kernel.h"
#include "ps5_sdk.h"
#include "sqlite3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <pthread.h>

void pkg_log(const char *fmt, ...); /* defined in webserver.c */

static pthread_mutex_t g_install_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t  g_install_title_dir_once = PTHREAD_ONCE_INIT;

/* ---- app_install_title_dir ----
 * sceAppInstUtilAppInstallTitleDir is resolved lazily: some firmware (e.g. 13.40)
 * does not export it, and importing it statically would stop the whole payload
 * from loading. When unavailable we return 0 so the install flow carries on
 * without the explicit registration call. */
typedef int (*install_title_dir_fn)(const char *, const char *, int);

static install_title_dir_fn g_install_title_dir_fn = NULL;

static void resolve_install_title_dir(void)
{
    int h = sceKernelLoadStartModule(
                "/system/common/lib/libSceAppInstUtil.sprx",
                0, NULL, 0, NULL, NULL);
    void *sym = NULL;
    if (h > 0 &&
        sceKernelDlsym(h, "sceAppInstUtilAppInstallTitleDir", &sym) == 0 && sym)
        g_install_title_dir_fn = (install_title_dir_fn)sym;
    else
        pkg_log("sceAppInstUtilAppInstallTitleDir unavailable on this firmware; skipping");
}

static int app_install_title_dir(const char *tid, const char *base)
{
    pthread_once(&g_install_title_dir_once, resolve_install_title_dir);
    return g_install_title_dir_fn ? g_install_title_dir_fn(tid, base, 0) : 0;
}

#ifndef MNT_NULLFS
#define MNT_NULLFS 1
#endif

/* ---- copy_file  (0x1005b0) ---- */
int copy_file(const char *src, const char *dst)
{
    char  *buf;
    FILE  *fin, *fout;
    size_t n;

    buf = malloc(0x20000);
    if (!buf) return -1;
    fin = fopen(src, "rb");
    if (!fin) { free(buf); return -1; }
    fout = fopen(dst, "wb");
    if (!fout) { fclose(fin); free(buf); return -1; }
    while ((n = fread(buf, 1, 0x20000, fin)) > 0) {
        if (fwrite(buf, 1, n, fout) != n) {
            fclose(fout); fclose(fin); free(buf);
            return -1;
        }
    }
    if (ferror(fin) || ferror(fout)) {
        fclose(fout); fclose(fin); free(buf);
        return -1;
    }
    fclose(fout); fclose(fin); free(buf);
    return 0;
}

/* ---- fix_permissions  (0x1006c0) ---- */
void fix_permissions(const char *dir)
{
    char path[1024];
    chmod(dir, 0777);
    snprintf(path, sizeof(path), "%s/icon0.png", dir); chmod(path, 0777);
    snprintf(path, sizeof(path), "%s/snd0.at9",  dir); chmod(path, 0777);
    snprintf(path, sizeof(path), "%s/pic0.png",  dir); chmod(path, 0777);
}

/* ---- copy_assets_to_appmeta  (0x100770) ---- */
void copy_assets_to_appmeta(const char *src_dir, const char *title_id)
{
    char appmeta[1024], src[1024], dst[1024];
    snprintf(appmeta, sizeof(appmeta), "/user/appmeta/%s", title_id);
    mkdir(appmeta, 0777); chmod(appmeta, 0777);
    snprintf(src,sizeof(src),"%s/icon0.png",src_dir); snprintf(dst,sizeof(dst),"%s/icon0.png",appmeta); copy_file(src,dst);
    snprintf(src,sizeof(src),"%s/pic0.png", src_dir); snprintf(dst,sizeof(dst),"%s/pic0.png", appmeta); copy_file(src,dst);
    snprintf(src,sizeof(src),"%s/snd0.at9", src_dir); snprintf(dst,sizeof(dst),"%s/snd0.at9", appmeta); copy_file(src,dst);
    chmod(appmeta,0777);
    snprintf(dst,sizeof(dst),"%s/icon0.png",appmeta); chmod(dst,0777);
    snprintf(dst,sizeof(dst),"%s/snd0.at9", appmeta); chmod(dst,0777);
    snprintf(dst,sizeof(dst),"%s/pic0.png", appmeta); chmod(dst,0777);
}

/* ---- copy_dir  (0x101ea0) ---- */
static void copy_dir_depth(const char *src, const char *dst, int depth)
{
    DIR *dir; struct dirent *entry; struct stat st; char sp[1024], dp[1024];
    if (depth <= 0 || atomic_load(&g_paused) || !atomic_load(&g_running)) return;
    mkdir(dst, 0777);
    dir = opendir(src); if (!dir) return;
    while (!atomic_load(&g_paused) && atomic_load(&g_running) &&
           (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name,".")==0 || strcmp(entry->d_name,"..")==0) continue;
        snprintf(sp,sizeof(sp),"%s/%s",src,entry->d_name);
        snprintf(dp,sizeof(dp),"%s/%s",dst,entry->d_name);
        if (lstat(sp,&st)!=0) continue;
        if (S_ISLNK(st.st_mode)) continue;
        if (S_ISDIR(st.st_mode)) copy_dir_depth(sp,dp,depth-1);
        else if (S_ISREG(st.st_mode)) copy_file(sp,dp);
    }
    closedir(dir);
}

void copy_dir(const char *src, const char *dst)
{
    copy_dir_depth(src, dst, 16);
}

/* ---- get_game_info_extended  (0x101370) ---- */
int get_game_info_extended(const char *app_path, void *info_out)
{
    game_info_t *info = (game_info_t *)info_out;
    char pp[1024]; FILE *fp; long sz; size_t nread; char *buf; const char *ts;

    snprintf(pp, sizeof(pp), "%s/sce_sys/param.json", app_path);
    fp = fopen(pp, "rb"); if (!fp) return -1;
    if (fseek(fp,0,SEEK_END)!=0) { fclose(fp); return -1; }
    sz=ftell(fp);
    if (sz<=0||sz>0x4FFFFF || fseek(fp,0,SEEK_SET)!=0) { fclose(fp); return -1; }
    buf = malloc((size_t)sz+1); if (!buf) { fclose(fp); return -1; }
    nread = fread(buf,1,(size_t)sz,fp);
    fclose(fp);
    if (nread == 0) { free(buf); return -1; }
    buf[nread]='\0';

    if (extract_json_string(buf,"titleId",   info->titleId,   0x20)!=0)
        extract_json_string(buf,"title_id",  info->titleId,   0x20);
    ts = strstr(buf,"\"en-US\""); if (!ts) ts=buf;
    if (extract_json_string(ts, "titleName", info->titleName, 0x100)!=0)
        extract_json_string(buf,"titleName", info->titleName, 0x100);
    if (extract_json_string(buf,"contentVersion",info->contentVersion,0x10)!=0)
        if (extract_json_string(buf,"masterVersion",info->contentVersion,0x10)!=0)
            snprintf(info->contentVersion, 0x10, "01.00");
    if (strlen(info->titleId)>=4) { memcpy(info->regionCode,info->titleId,4); info->regionCode[4]='\0'; }
    else snprintf(info->regionCode, sizeof(info->regionCode), "UNKN");
    free(buf);
    return (info->titleId[0]!='\0') ? 0 : -1;
}

/* ---- get_game_info  (0x101670) ---- */
int get_game_info(const char *app_path, char *tid, char *tname)
{
    game_info_t info; int rc;
    memset(&info,0,sizeof(info));
    rc = get_game_info_extended(app_path,&info);
    if (rc==0) {
        strncpy(tid, info.titleId, 0x1f); tid[0x1f] = '\0';
        strncpy(tname, info.titleName, 0xff); tname[0xff] = '\0';
    }
    return rc;
}

static int valid_concepticon_table(const char *name)
{
    const char *p;
    if (!name || strncmp(name, "tbl_concepticoninfo_", 20) != 0)
        return 0;
    p = name + 20;
    if (*p == '\0')
        return 0;
    for (; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return 0;
    }
    return 1;
}

static int exec_bound_update(sqlite3 *db, const char *sql, const char *tid)
{
    sqlite3_stmt *stmt = NULL;
    int rc;
    char meta[128], snd[160], icon[160], pic[160];

    snprintf(meta, sizeof(meta), "/user/appmeta/%s", tid);
    snprintf(snd,  sizeof(snd),  "/user/appmeta/%s/snd0.at9", tid);
    snprintf(icon, sizeof(icon), "/user/appmeta/%s/icon0.png", tid);
    snprintf(pic,  sizeof(pic),  "/user/appmeta/%s/pic0.png", tid);

    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, NULL);
    if (rc != SQLITE_OK)
        return rc;
    sqlite3_bind_text(stmt, 1, meta, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, snd,  -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, icon, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 4, pic,  -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 5, tid,  -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? SQLITE_OK : rc;
}

/* ---- update_app_db  (0x101770) ---- */
void update_app_db(const char *tid)
{
    sqlite3 *db = NULL;
    sqlite3_stmt *stmt = NULL;
    char tables[10][0x100];
    int table_count = 0;
    int i;

    if (!g_enable_db_patch || !tid || tid[0] == '\0')
        return;
    if (sqlite3_open_v2("/system_data/priv/mms/app.db", &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return;
    }
    sqlite3_busy_timeout(db, 3000);

    sqlite3_exec(db, "BEGIN TRANSACTION;", NULL, NULL, NULL);
    exec_bound_update(db,
        "UPDATE tbl_contentinfo SET "
        "metaDataPath=?, snd0Info=?, icon0Info=?, pic0Info=? "
        "WHERE titleId=?;",
        tid);
    sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);

    if (sqlite3_prepare_v2(db,
            "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'tbl_concepticoninfo_%';",
            -1, &stmt, NULL) == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW && table_count < 10) {
            const char *name = (const char *)sqlite3_column_text(stmt, 0);
            if (!valid_concepticon_table(name))
                continue;
            strncpy(tables[table_count], name, 0xff);
            tables[table_count][0xff] = '\0';
            table_count++;
        }
        sqlite3_finalize(stmt);
    }

    for (i = 0; i < table_count; i++) {
        char sql[512];
        snprintf(sql, sizeof(sql),
                 "UPDATE %s SET metaDataPath=?, snd0Info=?, icon0Info=?, pic0Info=? "
                 "WHERE primaryTitleId=?;",
                 tables[i]);
        sqlite3_exec(db, "BEGIN TRANSACTION;", NULL, NULL, NULL);
        exec_bound_update(db, sql, tid);
        sqlite3_exec(db, "COMMIT;", NULL, NULL, NULL);
    }
    sqlite3_close(db);
}

/* ---- mount helpers ---- */
void mount_nullfs(const char *src, const char *dst)
{
    struct iovec iov[6];
    iov[0].iov_base="fstype"; iov[0].iov_len=7;
    iov[1].iov_base="nullfs"; iov[1].iov_len=7;
    iov[2].iov_base="from";   iov[2].iov_len=5;
    iov[3].iov_base=(void*)src; iov[3].iov_len=strlen(src)+1;
    iov[4].iov_base="fspath"; iov[4].iov_len=7;
    iov[5].iov_base=(void*)dst; iov[5].iov_len=strlen(dst)+1;
    nmount(iov,6,MNT_NULLFS);
}

void remount_system_ex(void)
{
    /* TODO: decompile addr 0x101960 — recover full iovec from data segment */
    struct iovec iov[4];
    iov[0].iov_base="fstype";     iov[0].iov_len=7;
    iov[1].iov_base="exfatfs";    iov[1].iov_len=8;
    iov[2].iov_base="fspath";     iov[2].iov_len=7;
    iov[3].iov_base="/system_ex"; iov[3].iov_len=11;
    nmount(iov,4,0x10000);
}

/* ---- has_been_fixed / mark_as_fixed ---- */
bool has_been_fixed(const char *title_id)
{
    char m[1024]; snprintf(m,sizeof(m),"/data/voidshell/history/%s",title_id);
    return (access(m,F_OK)==0);
}
void mark_as_fixed(const char *title_id, const char *content)
{
    char m[1024]; FILE *fp;
    snprintf(m,sizeof(m),"/data/voidshell/history/%s",title_id);
    fp=fopen(m,"w"); if(!fp) return;
    fputs(content,fp); fclose(fp);
}

/* ---- is_data_mounted / is_installed ---- */
bool is_data_mounted(const char *tid)
{
    char p[1024]; snprintf(p,sizeof(p),"/system_ex/app/%s/sce_sys/param.json",tid);
    return (access(p,F_OK)==0);
}
bool is_installed(const char *tid)
{
    char p[1024]; struct stat st; snprintf(p,sizeof(p),"/user/app/%s",tid);
    return (stat(p,&st)==0);
}

/* ---- mount_and_install  (0x101ad0) ---- */
void mount_and_install(const char *src_path, const char *tid,
                       const char *display_name, int skip_sce_sys)
{
    char sys_ex[1024],ua[1024],ss[1024],sd[1024],is[1024],id2[1024],hist[1024];
    struct iovec iov[6]; int rc;

    if (g_security_trip) return;
    snprintf(sys_ex,sizeof(sys_ex),"/system_ex/app/%s",tid);
    mkdir(sys_ex,0777);
    remount_system_ex();
    unmount(sys_ex,0);

    iov[0].iov_base="fstype"; iov[0].iov_len=7;
    iov[1].iov_base="nullfs"; iov[1].iov_len=7;
    iov[2].iov_base="from";   iov[2].iov_len=5;
    iov[3].iov_base=(void*)src_path; iov[3].iov_len=strlen(src_path)+1;
    iov[4].iov_base="fspath"; iov[4].iov_len=7;
    iov[5].iov_base=sys_ex;   iov[5].iov_len=strlen(sys_ex)+1;
    rc=nmount(iov,6,MNT_NULLFS);
    if (rc<0) return;

    if (!skip_sce_sys) {
        snprintf(ua, sizeof(ua), "/user/app/%s",          tid);
        snprintf(sd, sizeof(sd), "%s/sce_sys",            ua);
        snprintf(ss, sizeof(ss), "%s/sce_sys",            src_path);
        snprintf(is, sizeof(is), "%s/sce_sys/icon0.png",  src_path);
        snprintf(id2,sizeof(id2),"%s/icon0.png",          ua);
        mkdir(ua,0777); mkdir(sd,0777);
        copy_dir(ss,sd); copy_file(is,id2);
        copy_assets_to_appmeta(ss,tid);
        rc=app_install_title_dir(tid,"/user/app/");
        sceKernelUsleep(200000);
        if (rc!=0 && rc!=(int)0x80870002) return;
        notify_system("Installed: %s",display_name);
        pthread_mutex_lock(&g_session_mutex);
        if (g_session_count<200) {
            strncpy(g_session_installed[g_session_count], tid, 0x1f);
            g_session_installed[g_session_count][0x1f] = '\0';
            g_session_count++;
        }
        pthread_mutex_unlock(&g_session_mutex);
    }
    snprintf(hist,sizeof(hist),"/data/voidshell/history/%s",tid);
    if (access(hist,F_OK)!=0) {
        for (int w = 0; w < 20 && atomic_load(&g_running); w++)
            usleep(100000);
        if (!atomic_load(&g_running))
            return;
        update_app_db(tid);
        FILE *fp=fopen(hist,"w");
        if(fp){fputs(src_path,fp);fclose(fp);}
    }
    atomic_store(&g_library_dirty, 1);
}

/* ---- thread_installer_worker  (0x105e80) ---- */
void *thread_installer_worker(void *arg)
{
    char  *pkg_path=(char*)arg;
    char   base[256];
    const char *bn;
    char  *p;
    int    rc;
    char   info_buf[0x2700];
    struct { const char *path; char pad[0x18]; } params;
    char   prog[0x18];

    if (!pkg_path) return NULL;
    p=strrchr(pkg_path,'/'); bn=p?p+1:pkg_path;
    strncpy(base,bn,sizeof(base)-1); base[sizeof(base)-1]='\0';

    pthread_mutex_lock(&g_install_mutex);

    pkg_log("Worker: Starting install for %s",base);
    if (strncmp(pkg_path, "http://", 7) != 0 && strncmp(pkg_path, "https://", 8) != 0)
        chmod(pkg_path,0777);
    pkg_log("Loading AppInst Module...");
    sceSysmoduleLoadModule(0x80A);
    sceAppInstUtilInitialize();
    memset(&params,0,sizeof(params)); memset(info_buf,0,sizeof(info_buf)); memset(prog,0,sizeof(prog));
    params.path=pkg_path;
    pkg_log("Installing from Path: %s",pkg_path);
    notify_system("Installation Started: %s",base);
    rc=sceAppInstUtilInstallByPackage(&params,prog,info_buf);
    if (rc==0) { pkg_log("Success! Added to Downloads."); notify_system("Install Queued Successfully"); }
    else { pkg_log("Install Failed: Error 0x%X",rc); notify_system("Install Failed: 0x%X",rc); }
    sceAppInstUtilTerminate();
    sceSysmoduleUnloadModule(0x80A);

    pthread_mutex_unlock(&g_install_mutex);
    free(pkg_path);
    return NULL;
}
