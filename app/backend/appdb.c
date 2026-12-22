/* Wings native backend - installed PS5 titles (/appdb) and art serving.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "appdb.h"
#include "backend.h"
#include "server.h"
#include "pkg_install.h"
#include <pthread.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define WB_APPDB_PATH "/system_data/priv/mms/app.db"

static bool valid_title_id(const char *id)
{
    if (!id || !*id)
        return false;
    size_t len = strlen(id);
    if (len < 4 || len > 31)
        return false;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '_' && c != '-')
            return false;
    }
    return true;
}

static bool table_exists(sqlite3 *db, const char *table)
{
    sqlite3_stmt *stmt = NULL;
    const char *sql = "SELECT name FROM sqlite_master WHERE type='table' AND name=?1;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return false;
    sqlite3_bind_text(stmt, 1, table, -1, SQLITE_STATIC);
    bool exists = (sqlite3_step(stmt) == SQLITE_ROW);
    sqlite3_finalize(stmt);
    return exists;
}

static bool table_has_column(sqlite3 *db, const char *table, const char *col)
{
    char sql[128];
    snprintf(sql, sizeof sql, "PRAGMA table_info(%s);", table);
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
        return false;
    bool found = false;
    while (sqlite3_step(stmt) == SQLITE_ROW)
    {
        const unsigned char *name = sqlite3_column_text(stmt, 1);
        if (name && strcasecmp((const char *)name, col) == 0)
        {
            found = true;
            break;
        }
    }
    sqlite3_finalize(stmt);
    return found;
}

static bool file_exists(const char *path)
{
    struct stat st;
    return path && *path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static bool find_art_path(const char *title_id, bool is_pic0, char *out, size_t out_sz)
{
    const char *const names_icon[] = {"icon0.png", "icon0.jpg", "icon0.webp", NULL};
    const char *const names_pic0[] = {"pic0.png", "pic0.jpg", "pic0.webp", "pic1.png", NULL};
    const char *const *names = is_pic0 ? names_pic0 : names_icon;
    const char *const roots[] = {"/user/appmeta", "/user/app", "/system_ex/app", NULL};

    for (int r = 0; roots[r]; r++)
    {
        for (int n = 0; names[n]; n++)
        {
            int len = snprintf(out, out_sz, "%s/%s/%s", roots[r], title_id, names[n]);
            if (len > 0 && (size_t)len < out_sz && file_exists(out))
                return true;
            len = snprintf(out, out_sz, "%s/%s/sce_sys/%s", roots[r], title_id, names[n]);
            if (len > 0 && (size_t)len < out_sz && file_exists(out))
                return true;
        }
    }
    if (out && out_sz > 0)
        out[0] = '\0';
    return false;
}

static const char *mime_for_art(const char *path)
{
    size_t n = strlen(path);
    if (n > 5 && strcasecmp(path + n - 5, ".webp") == 0)
        return "image/webp";
    if (n > 4 && strcasecmp(path + n - 4, ".jpg") == 0)
        return "image/jpeg";
    return "image/png";
}

static void read_param_json(const char *title_id, cJSON *obj)
{
    char path[256];
    const char *const candidates[] = {
        "/user/appmeta/%s/param.json",
        "/user/app/%s/sce_sys/param.json",
        "/system_ex/app/%s/sce_sys/param.json",
        NULL
    };
    char *raw = NULL;
    size_t raw_len = 0;
    char ignore[64];
    for (int i = 0; candidates[i]; i++)
    {
        snprintf(path, sizeof path, candidates[i], title_id);
        raw = wb_read_file_bounded(path, 256u * 1024u, &raw_len, ignore, sizeof ignore);
        if (raw)
            break;
    }
    if (!raw)
        return;

    cJSON *p = cJSON_ParseWithLength(raw, raw_len);
    free(raw);
    if (!cJSON_IsObject(p))
    {
        cJSON_Delete(p);
        return;
    }

    const cJSON *cid = cJSON_GetObjectItemCaseSensitive(p, "contentId");
    const cJSON *cver = cJSON_GetObjectItemCaseSensitive(p, "contentVersion");
    const cJSON *mver = cJSON_GetObjectItemCaseSensitive(p, "masterVersion");
    const cJSON *over = cJSON_GetObjectItemCaseSensitive(p, "originContentVersion");
    const cJSON *sdk = cJSON_GetObjectItemCaseSensitive(p, "sdkVersion");
    const cJSON *reqfw = cJSON_GetObjectItemCaseSensitive(p, "requiredSystemSoftwareVersion");
    if (cJSON_IsString(cid)) cJSON_AddStringToObject(obj, "contentId", cid->valuestring);
    if (cJSON_IsString(cver))
    {
        cJSON_AddStringToObject(obj, "contentVersion", cver->valuestring);
        cJSON_AddStringToObject(obj, "version", cver->valuestring);
    }
    if (cJSON_IsString(mver)) cJSON_AddStringToObject(obj, "masterVersion", mver->valuestring);
    if (cJSON_IsString(over)) cJSON_AddStringToObject(obj, "originContentVersion", over->valuestring);
    if (cJSON_IsString(sdk)) cJSON_AddStringToObject(obj, "sdkVersion", sdk->valuestring);
    if (cJSON_IsString(reqfw)) cJSON_AddStringToObject(obj, "requiredSystemSoftwareVersion", reqfw->valuestring);
    cJSON_AddStringToObject(obj, "metadataPath", path);
    cJSON_Delete(p);
}

static void add_title_entry(cJSON *titles, const char *title_id, const char *title_name, int64_t sort_priority)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return;
    cJSON_AddStringToObject(o, "titleId", title_id);
    const char *disp = (title_name && *title_name) ? title_name : title_id;
    cJSON_AddStringToObject(o, "titleName", disp);
    cJSON_AddStringToObject(o, "title", disp);
    cJSON_AddNumberToObject(o, "sortPriority", (double)sort_priority);

    char art_path[256];
    bool has_icon = find_art_path(title_id, false, art_path, sizeof art_path);
    bool has_pic0 = find_art_path(title_id, true, art_path, sizeof art_path);
    cJSON_AddBoolToObject(o, "hasIcon", has_icon);
    cJSON_AddBoolToObject(o, "hasPic0", has_pic0);

    char url[128];
    snprintf(url, sizeof url, "/appdb/icon?id=%s", title_id);
    cJSON_AddStringToObject(o, "iconUrl", url);
    snprintf(url, sizeof url, "/appdb/pic0?id=%s", title_id);
    cJSON_AddStringToObject(o, "pic0Url", url);

    char install_path[128];
    snprintf(install_path, sizeof install_path, "/user/app/%s", title_id);
    struct stat st;
    if (stat(install_path, &st) == 0)
        cJSON_AddStringToObject(o, "installPath", install_path);
    else
    {
        snprintf(install_path, sizeof install_path, "/system_ex/app/%s", title_id);
        cJSON_AddStringToObject(o, "installPath", install_path);
    }
    cJSON_AddStringToObject(o, "storageKind", "internal");
    cJSON_AddStringToObject(o, "format", "app");
    read_param_json(title_id, o);
    cJSON_AddItemToArray(titles, o);
}

cJSON *wb_appdb_list_json(void)
{
    int64_t t0 = wb_mono_ms();
    cJSON *root = cJSON_CreateObject();
    cJSON *titles = cJSON_CreateArray();
    if (!root || !titles)
    {
        cJSON_Delete(root);
        cJSON_Delete(titles);
        return NULL;
    }

    sqlite3 *db = NULL;
    int rc = sqlite3_open_v2(WB_APPDB_PATH, &db, SQLITE_OPEN_READONLY, NULL);
    if (rc != SQLITE_OK)
    {
        cJSON_AddBoolToObject(root, "databaseAvailable", false);
        cJSON_AddStringToObject(root, "databaseError",
                                db ? sqlite3_errmsg(db) : "Could not open app.db");
        cJSON_AddStringToObject(root, "error", "Unable to read the PS5 app database.");
        cJSON_AddNumberToObject(root, "count", 0);
        cJSON_AddNumberToObject(root, "elapsedMs", (double)(wb_mono_ms() - t0));
        cJSON_AddItemToObject(root, "titles", titles);
        if (db)
            sqlite3_close(db);
        return root;
    }

    bool has_appbrowse = table_exists(db, "tbl_appbrowse");
    bool has_contentinfo = table_exists(db, "tbl_contentinfo");
    bool has_ci_name = has_contentinfo && table_has_column(db, "tbl_contentinfo", "titleName");
    bool has_ab_name = has_appbrowse && table_has_column(db, "tbl_appbrowse", "titleName");
    bool has_ab_sort = has_appbrowse && table_has_column(db, "tbl_appbrowse", "sortPriority");

    char sql[1024];
    const char *id_filter = "substr(titleId,1,4) IN ('CUSA','PPSA','ULUS','ULES','ULJS','ULKS','SLUS','SCUS','SLES','SCES','SLPS','SLPM','SCED','SLED','SCPS')";
    if (has_appbrowse && has_contentinfo)
    {
        snprintf(sql, sizeof sql,
                 "SELECT titleId, MAX(n) AS n, MAX(p) AS p FROM ("
                 "SELECT titleId, %s AS n, %s AS p FROM tbl_appbrowse WHERE titleId IS NOT NULL AND titleId != '' AND %s "
                 "UNION ALL "
                 "SELECT titleId, %s AS n, 0 AS p FROM tbl_contentinfo WHERE titleId IS NOT NULL AND titleId != '' AND %s"
                 ") GROUP BY titleId ORDER BY n COLLATE NOCASE, titleId;",
                 has_ab_name ? "titleName" : "titleId",
                 has_ab_sort ? "sortPriority" : "0",
                 id_filter,
                 has_ci_name ? "titleName" : "titleId",
                 id_filter);
    }
    else if (has_contentinfo)
    {
        snprintf(sql, sizeof sql,
                 "SELECT DISTINCT titleId, %s AS n, 0 AS p FROM tbl_contentinfo "
                 "WHERE titleId IS NOT NULL AND titleId != '' AND %s ORDER BY n COLLATE NOCASE, titleId;",
                 has_ci_name ? "titleName" : "titleId",
                 id_filter);
    }
    else if (has_appbrowse)
    {
        snprintf(sql, sizeof sql,
                 "SELECT DISTINCT titleId, %s AS n, %s AS p FROM tbl_appbrowse "
                 "WHERE titleId IS NOT NULL AND titleId != '' AND %s ORDER BY n COLLATE NOCASE, titleId;",
                 has_ab_name ? "titleName" : "titleId",
                 has_ab_sort ? "sortPriority" : "0",
                 id_filter);
    }
    else
    {
        sqlite3_close(db);
        cJSON_AddBoolToObject(root, "databaseAvailable", false);
        cJSON_AddStringToObject(root, "databaseError", "app.db schema is not recognized");
        cJSON_AddNumberToObject(root, "count", 0);
        cJSON_AddNumberToObject(root, "elapsedMs", (double)(wb_mono_ms() - t0));
        cJSON_AddItemToObject(root, "titles", titles);
        return root;
    }

    sqlite3_stmt *stmt = NULL;
    int64_t count = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) == SQLITE_OK)
    {
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const unsigned char *tid = sqlite3_column_text(stmt, 0);
            const unsigned char *tname = sqlite3_column_text(stmt, 1);
            int64_t prio = sqlite3_column_int64(stmt, 2);
            if (tid && valid_title_id((const char *)tid))
            {
                add_title_entry(titles, (const char *)tid, tname ? (const char *)tname : "", prio);
                count++;
            }
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);

    int64_t elapsed = wb_mono_ms() - t0;
    wb_log("info", "appdb", "Indexed %lld titles in %lld ms", (long long)count, (long long)elapsed);
    cJSON_AddBoolToObject(root, "databaseAvailable", true);
    cJSON_AddNumberToObject(root, "count", (double)count);
    cJSON_AddNumberToObject(root, "elapsedMs", (double)elapsed);
    cJSON_AddItemToObject(root, "titles", titles);
    return root;
}

bool wb_appdb_serve_art(int fd, const char *path, const char *query)
{
    bool is_pic0 = false;
    if (strcmp(path, "/appdb/icon") == 0)
        is_pic0 = false;
    else if (strcmp(path, "/appdb/pic0") == 0)
        is_pic0 = true;
    else
        return false;

    char title_id[64] = {0};
    if (!wb_query_param(query, "id", title_id, sizeof title_id) || !valid_title_id(title_id))
    {
        wb_http_send_error(fd, 400, "Invalid titleId");
        return true;
    }
    char art_path[256];
    if (!find_art_path(title_id, is_pic0, art_path, sizeof art_path))
    {
        wb_http_send_error(fd, 404, "Artwork not found");
        return true;
    }
    wb_http_send_file(fd, art_path, mime_for_art(art_path), NULL);
    return true;
}

cJSON *wb_appdb_apr_versions_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;
    cJSON_AddStringToObject(root, "latestReleaseId", "");
    cJSON_AddItemToObject(root, "versions", cJSON_CreateArray());
    return root;
}

cJSON *wb_appdb_apr_update_start(const char *title_id, const char *version_id,
                                 int *out_status, char *err, size_t err_sz)
{
    (void)title_id;
    (void)version_id;
    if (out_status)
        *out_status = 501;
    if (err && err_sz > 0)
        snprintf(err, err_sz, "APR Emu updates are not supported by wings-backend");
    return NULL;
}

cJSON *wb_appdb_apr_status_json(const char *query, int *out_status, char *err, size_t err_sz)
{
    (void)query;
    if (out_status)
        *out_status = 404;
    if (err && err_sz > 0)
        snprintf(err, err_sz, "No APR Emu job found");
    return NULL;
}

/* ---- installed game delete: one job at a time, the PS5 uninstaller does the work. ---- */
typedef struct
{
    int64_t job_id;
    char title_id[16];
    char status[16]; /* running | completed | failed */
    char error[256];
} wb_delete_job_t;

static pthread_mutex_t g_del_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_delete_job_t g_del_job;
static int64_t g_del_next_id = 1;

static cJSON *delete_job_json_locked(void)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    char id[32];
    snprintf(id, sizeof id, "%lld", (long long)g_del_job.job_id);
    cJSON_AddStringToObject(o, "jobId", id);
    cJSON_AddStringToObject(o, "titleId", g_del_job.title_id);
    cJSON_AddStringToObject(o, "status", g_del_job.status);
    cJSON_AddNumberToObject(o, "filesDeleted", 0);
    cJSON_AddStringToObject(o, "detail", strcmp(g_del_job.status, "running") == 0 ? "Uninstalling" : "");
    cJSON_AddStringToObject(o, "error", g_del_job.error);
    return o;
}

static void *delete_worker(void *arg)
{
    int64_t job_id = (int64_t)(intptr_t)arg;
    char tid[16];
    pthread_mutex_lock(&g_del_lock);
    snprintf(tid, sizeof tid, "%s", g_del_job.title_id);
    pthread_mutex_unlock(&g_del_lock);

    char err[256] = {0};
    int rc = wb_pkg_uninstall(tid, err, sizeof err);

    pthread_mutex_lock(&g_del_lock);
    if (g_del_job.job_id == job_id)
    {
        snprintf(g_del_job.status, sizeof g_del_job.status, "%s", rc == 0 ? "completed" : "failed");
        snprintf(g_del_job.error, sizeof g_del_job.error, "%s", rc == 0 ? "" : err);
    }
    pthread_mutex_unlock(&g_del_lock);
    return NULL;
}

cJSON *wb_appdb_delete_game_start(const char *title_id, int *out_status, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_del_lock);
    if (g_del_job.job_id != 0 && strcmp(g_del_job.status, "running") == 0)
    {
        pthread_mutex_unlock(&g_del_lock);
        if (out_status) *out_status = 409;
        if (err && err_sz > 0) snprintf(err, err_sz, "Another delete is still running");
        return NULL;
    }
    memset(&g_del_job, 0, sizeof g_del_job);
    g_del_job.job_id = g_del_next_id++;
    snprintf(g_del_job.title_id, sizeof g_del_job.title_id, "%s", title_id);
    snprintf(g_del_job.status, sizeof g_del_job.status, "running");
    int64_t job_id = g_del_job.job_id;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int prc = pthread_create(&th, &attr, delete_worker, (void *)(intptr_t)job_id);
    pthread_attr_destroy(&attr);
    if (prc != 0)
    {
        snprintf(g_del_job.status, sizeof g_del_job.status, "failed");
        snprintf(g_del_job.error, sizeof g_del_job.error, "Could not start delete worker");
    }
    cJSON *o = delete_job_json_locked();
    pthread_mutex_unlock(&g_del_lock);
    if (out_status) *out_status = o ? 200 : 500;
    if (!o && err && err_sz > 0) snprintf(err, err_sz, "Out of memory");
    return o;
}

cJSON *wb_appdb_delete_game_status(const char *query, int *out_status, char *err, size_t err_sz)
{
    char jid[32] = {0}, tid[32] = {0};
    wb_query_param(query, "jobId", jid, sizeof jid);
    wb_query_param(query, "titleId", tid, sizeof tid);
    pthread_mutex_lock(&g_del_lock);
    bool match = g_del_job.job_id != 0 &&
                 ((jid[0] && strtoll(jid, NULL, 10) == g_del_job.job_id) ||
                  (!jid[0] && tid[0] && strcmp(tid, g_del_job.title_id) == 0));
    cJSON *o = match ? delete_job_json_locked() : NULL;
    pthread_mutex_unlock(&g_del_lock);
    if (!o)
    {
        if (out_status) *out_status = 404;
        if (err && err_sz > 0) snprintf(err, err_sz, "No delete job found");
        return NULL;
    }
    if (out_status) *out_status = 200;
    return o;
}
