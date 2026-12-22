/* Wings native backend - persistent settings and debrid credentials.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "config.h"
#include "backend.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static pthread_mutex_t g_cfg_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_settings_snapshot_t g_cfg;
static wb_debrid_status_t g_rd_status;
static wb_debrid_status_t g_tb_status;

static char *dup_str(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strlen(s) + 1;
    char *out = malloc(n);
    if (out)
        memcpy(out, s, n);
    return out;
}

static void trim_copy(const char *src, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    while (*src && isspace((unsigned char)*src))
        src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1]))
        len--;
    if (len >= dst_sz)
        len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

void wb_debrid_status_free(wb_debrid_status_t *st)
{
    if (!st)
        return;
    if (st->domains)
    {
        for (size_t i = 0; i < st->domains_len; i++)
            free(st->domains[i]);
        free(st->domains);
    }
    memset(st, 0, sizeof *st);
}

static void debrid_status_copy(wb_debrid_status_t *dst, const wb_debrid_status_t *src)
{
    wb_debrid_status_free(dst);
    if (!src)
        return;
    dst->configured = src->configured;
    dst->valid = src->valid;
    dst->premium = src->premium;
    snprintf(dst->account_type, sizeof dst->account_type, "%s", src->account_type);
    dst->hoster_count = src->hoster_count;
    dst->domain_count = src->domain_count;
    dst->last_checked_at = src->last_checked_at;
    snprintf(dst->error, sizeof dst->error, "%s", src->error);
    if (src->domains && src->domains_len > 0)
    {
        dst->domains = calloc(src->domains_len, sizeof(char *));
        if (dst->domains)
        {
            size_t count = 0;
            for (size_t i = 0; i < src->domains_len; i++)
            {
                if (!src->domains[i])
                    continue;
                char *copy = dup_str(src->domains[i]);
                if (!copy)
                    break;
                dst->domains[count++] = copy;
            }
            dst->domains_len = count;
        }
    }
}

static void settings_file_path(char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/settings.json", wb_data_dir());
}

static int save_locked(char *err, size_t err_sz)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    cJSON_AddStringToObject(root, "downloadRoot", g_cfg.download_root);
    cJSON_AddNumberToObject(root, "downloadConnections", g_cfg.download_connections);
    cJSON_AddStringToObject(root, "realDebridToken", g_cfg.real_debrid_token);
    cJSON_AddStringToObject(root, "torBoxToken", g_cfg.torbox_token);
    cJSON_AddBoolToObject(root, "lanAccess", g_cfg.lan_access);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Could not serialize settings");
        return -1;
    }

    char path[640];
    settings_file_path(path, sizeof path);
    int rc = wb_write_file_atomic(path, json, strlen(json), err, err_sz);
    free(json);
    return rc;
}

/* Fields shared by our settings.json and Pegasus DL's config.json (same names). */
static void apply_settings_object(const cJSON *root)
{
    const cJSON *dr = cJSON_GetObjectItemCaseSensitive(root, "downloadRoot");
    if (cJSON_IsString(dr) && dr->valuestring && dr->valuestring[0])
    {
        char norm[512];
        if (wb_normalize_path(dr->valuestring, norm, sizeof norm))
            snprintf(g_cfg.download_root, sizeof g_cfg.download_root, "%s", norm);
    }
    const cJSON *dc = cJSON_GetObjectItemCaseSensitive(root, "downloadConnections");
    if (!cJSON_IsNumber(dc))
        dc = cJSON_GetObjectItemCaseSensitive(root, "concurrency");
    if (cJSON_IsNumber(dc))
    {
        int v = (int)dc->valuedouble;
        if (v >= 1 && v <= WINGS_BACKEND_MAX_CONNECTIONS)
            g_cfg.download_connections = v;
    }
    const cJSON *rd = cJSON_GetObjectItemCaseSensitive(root, "realDebridToken");
    if (cJSON_IsString(rd) && rd->valuestring)
        trim_copy(rd->valuestring, g_cfg.real_debrid_token, sizeof g_cfg.real_debrid_token);
    const cJSON *tb = cJSON_GetObjectItemCaseSensitive(root, "torBoxToken");
    if (cJSON_IsString(tb) && tb->valuestring)
        trim_copy(tb->valuestring, g_cfg.torbox_token, sizeof g_cfg.torbox_token);
    const cJSON *la = cJSON_GetObjectItemCaseSensitive(root, "lanAccess");
    if (cJSON_IsBool(la))
        g_cfg.lan_access = cJSON_IsTrue(la);
}

/* First start without settings.json: take download folder, connections and debrid tokens from a
 * Pegasus DL install on this console, once, so switching backends keeps them. */
static bool import_pegasus_settings_locked(void)
{
    const char *env = getenv("WINGS_BACKEND_PEGASUS_CONFIG");
    const char *path = (env && *env) ? env : WINGS_BACKEND_PEGASUS_CONFIG;
    size_t len = 0;
    char *raw = wb_read_file_bounded(path, 4u * 1024u * 1024u, &len, NULL, 0);
    if (!raw)
        return false;
    cJSON *root = cJSON_ParseWithLength(raw, len);
    free(raw);
    bool ok = cJSON_IsObject(root);
    if (ok)
    {
        apply_settings_object(root);
        g_cfg.lan_access = true; /* not a Pegasus setting */
    }
    cJSON_Delete(root);
    return ok;
}

int wb_config_init(void)
{
    pthread_mutex_lock(&g_cfg_lock);
    memset(&g_cfg, 0, sizeof g_cfg);
    wb_debrid_status_free(&g_rd_status);
    wb_debrid_status_free(&g_tb_status);

    snprintf(g_cfg.download_root, sizeof g_cfg.download_root, "%s", WINGS_BACKEND_DEFAULT_DOWNLOAD_ROOT);
    g_cfg.download_connections = WINGS_BACKEND_DEFAULT_CONNECTIONS;
    g_cfg.lan_access = true;

    wb_mkdir_p(wb_data_dir(), 0755);

    char path[640];
    settings_file_path(path, sizeof path);
    size_t len = 0;
    char *raw = wb_read_file_bounded(path, 256u * 1024u, &len, NULL, 0);
    if (raw)
    {
        cJSON *root = cJSON_Parse(raw);
        free(raw);
        if (cJSON_IsObject(root))
            apply_settings_object(root);
        cJSON_Delete(root);
    }
    else if (import_pegasus_settings_locked())
    {
        save_locked(NULL, 0);
    }

    g_rd_status.configured = g_cfg.real_debrid_token[0] != '\0';
    g_tb_status.configured = g_cfg.torbox_token[0] != '\0';
    pthread_mutex_unlock(&g_cfg_lock);
    return 0;
}

void wb_config_shutdown(void)
{
    pthread_mutex_lock(&g_cfg_lock);
    wb_debrid_status_free(&g_rd_status);
    wb_debrid_status_free(&g_tb_status);
    pthread_mutex_unlock(&g_cfg_lock);
}

void wb_config_snapshot(wb_settings_snapshot_t *out)
{
    if (!out)
        return;
    pthread_mutex_lock(&g_cfg_lock);
    *out = g_cfg;
    pthread_mutex_unlock(&g_cfg_lock);
}

void wb_config_set_debrid_status(bool is_torbox, const wb_debrid_status_t *status)
{
    pthread_mutex_lock(&g_cfg_lock);
    wb_debrid_status_t *slot = is_torbox ? &g_tb_status : &g_rd_status;
    debrid_status_copy(slot, status);
    slot->configured = is_torbox ? (g_cfg.torbox_token[0] != '\0') : (g_cfg.real_debrid_token[0] != '\0');
    pthread_mutex_unlock(&g_cfg_lock);
}

void wb_config_debrid_check_info(bool is_torbox, bool *configured, bool *valid, int64_t *last_checked_at)
{
    pthread_mutex_lock(&g_cfg_lock);
    const wb_debrid_status_t *slot = is_torbox ? &g_tb_status : &g_rd_status;
    if (configured)
        *configured = is_torbox ? (g_cfg.torbox_token[0] != '\0') : (g_cfg.real_debrid_token[0] != '\0');
    if (valid)
        *valid = slot->valid;
    if (last_checked_at)
        *last_checked_at = slot->last_checked_at;
    pthread_mutex_unlock(&g_cfg_lock);
}

static cJSON *debrid_status_to_json(const wb_debrid_status_t *st)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    cJSON_AddBoolToObject(o, "configured", st->configured);
    cJSON_AddBoolToObject(o, "valid", st->valid);
    cJSON_AddBoolToObject(o, "premium", st->premium);
    cJSON_AddStringToObject(o, "accountType", st->account_type);
    cJSON_AddNumberToObject(o, "hosterCount", (double)st->hoster_count);
    cJSON_AddNumberToObject(o, "domainCount", (double)st->domain_count);
    cJSON_AddNumberToObject(o, "lastCheckedAt", (double)st->last_checked_at);
    cJSON_AddStringToObject(o, "error", st->error);
    cJSON *arr = cJSON_CreateArray();
    if (arr)
    {
        for (size_t i = 0; i < st->domains_len; i++)
        {
            if (st->domains[i])
                cJSON_AddItemToArray(arr, cJSON_CreateString(st->domains[i]));
        }
        cJSON_AddItemToObject(o, "domains", arr);
    }
    return o;
}

cJSON *wb_config_settings_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return NULL;

    pthread_mutex_lock(&g_cfg_lock);
    cJSON_AddStringToObject(root, "downloadRoot", g_cfg.download_root);
    cJSON_AddNumberToObject(root, "downloadConnections", g_cfg.download_connections);
    cJSON_AddNumberToObject(root, "concurrency", g_cfg.download_connections);
    cJSON_AddBoolToObject(root, "downloadOnly", false);
    cJSON_AddBoolToObject(root, "nativePkgHandoff", true);
    cJSON_AddBoolToObject(root, "lanAccess", g_cfg.lan_access);
    cJSON_AddBoolToObject(root, "queuePersists", true);
    cJSON_AddBoolToObject(root, "rangeResume", true);

    cJSON *dns = cJSON_CreateObject();
    if (dns)
    {
        cJSON_AddBoolToObject(dns, "available", false);
        cJSON_AddBoolToObject(dns, "nanodnsRunning", false);
        cJSON_AddBoolToObject(dns, "managed", false);
        cJSON_AddBoolToObject(dns, "autostartAttempted", false);
        cJSON_AddStringToObject(dns, "startError", "");
        cJSON_AddStringToObject(dns, "recommendedPrimaryDns", "");
        cJSON_AddItemToObject(root, "dnsHelper", dns);
    }

    cJSON *rd = debrid_status_to_json(&g_rd_status);
    if (rd)
        cJSON_AddItemToObject(root, "realDebrid", rd);
    cJSON *tb = debrid_status_to_json(&g_tb_status);
    if (tb)
        cJSON_AddItemToObject(root, "torBox", tb);
    pthread_mutex_unlock(&g_cfg_lock);
    return root;
}

int wb_config_apply_json(const cJSON *body, char *err, size_t err_sz)
{
    if (!cJSON_IsObject(body))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Request body must be a JSON object");
        return -1;
    }

    bool changed = false;
    pthread_mutex_lock(&g_cfg_lock);

    const cJSON *dr = cJSON_GetObjectItemCaseSensitive(body, "downloadRoot");
    if (dr != NULL)
    {
        if (!cJSON_IsString(dr) || !dr->valuestring || !dr->valuestring[0])
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "downloadRoot must be a non-empty path");
            return -1;
        }
        char norm[512];
        if (!wb_normalize_path(dr->valuestring, norm, sizeof norm) || norm[0] != '/')
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "Invalid downloadRoot path");
            return -1;
        }
        wb_mkdir_p(norm, 0755);
        snprintf(g_cfg.download_root, sizeof g_cfg.download_root, "%s", norm);
        changed = true;
    }

    const cJSON *dc = cJSON_GetObjectItemCaseSensitive(body, "downloadConnections");
    if (dc == NULL)
        dc = cJSON_GetObjectItemCaseSensitive(body, "concurrency");
    if (dc != NULL)
    {
        if (!cJSON_IsNumber(dc))
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "downloadConnections must be a number");
            return -1;
        }
        int v = (int)dc->valuedouble;
        if (v < 1 || v > WINGS_BACKEND_MAX_CONNECTIONS)
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "downloadConnections must be between 1 and %d",
                         WINGS_BACKEND_MAX_CONNECTIONS);
            return -1;
        }
        g_cfg.download_connections = v;
        changed = true;
    }

    const cJSON *rd = cJSON_GetObjectItemCaseSensitive(body, "realDebridToken");
    if (rd != NULL)
    {
        if (!cJSON_IsString(rd) || !rd->valuestring)
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "realDebridToken must be a string");
            return -1;
        }
        trim_copy(rd->valuestring, g_cfg.real_debrid_token, sizeof g_cfg.real_debrid_token);
        wb_debrid_status_free(&g_rd_status);
        g_rd_status.configured = g_cfg.real_debrid_token[0] != '\0';
        changed = true;
    }

    const cJSON *tb = cJSON_GetObjectItemCaseSensitive(body, "torBoxToken");
    if (tb != NULL)
    {
        if (!cJSON_IsString(tb) || !tb->valuestring)
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "torBoxToken must be a string");
            return -1;
        }
        trim_copy(tb->valuestring, g_cfg.torbox_token, sizeof g_cfg.torbox_token);
        wb_debrid_status_free(&g_tb_status);
        g_tb_status.configured = g_cfg.torbox_token[0] != '\0';
        changed = true;
    }

    const cJSON *la = cJSON_GetObjectItemCaseSensitive(body, "lanAccess");
    if (la != NULL)
    {
        if (!cJSON_IsBool(la))
        {
            pthread_mutex_unlock(&g_cfg_lock);
            if (err && err_sz)
                snprintf(err, err_sz, "lanAccess must be true or false");
            return -1;
        }
        g_cfg.lan_access = cJSON_IsTrue(la);
        changed = true;
    }

    int rc = 0;
    if (changed)
    {
        rc = save_locked(err, err_sz);
        if (rc == 0)
            wb_log("info", "config", "Settings updated (root=%s, connections=%d)",
                   g_cfg.download_root, g_cfg.download_connections);
    }
    pthread_mutex_unlock(&g_cfg_lock);
    return rc;
}
