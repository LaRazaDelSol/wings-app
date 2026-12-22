/* Wings native backend - Real-Debrid and TorBox API integration.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "debrid.h"
#include "backend.h"
#include "catalog.h"
#include "config.h"
#include "http_client.h"
#include "queue.h"

#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define WB_RD_API_BASE "https://api.real-debrid.com/rest/1.0"
#define WB_TB_API_BASE "https://api.torbox.app"
#define WB_DEBRID_MAX_OPTIONS 128
#define WB_DEBRID_MAX_SELECTIONS 16
#define WB_DEBRID_SELECTION_TTL_SEC 900
#define WB_TB_POLL_MAX_ATTEMPTS 20
#define WB_TB_POLL_INTERVAL_US 1000000

typedef struct
{
    int index;
    char download[2048]; /* Direct URL for RD, or file_id string for TorBox */
    char filename[256];
    char host[128];
    int64_t filesize;
    int64_t web_id;      /* TorBox webdl ID */
    int64_t file_id;     /* TorBox file ID */
} wb_debrid_option_t;

typedef struct
{
    bool in_use;
    char selection_id[64];
    wb_debrid_service_t service;
    wb_package_link_info_t pkg_info;
    int64_t created_at;
    wb_debrid_option_t options[WB_DEBRID_MAX_OPTIONS];
    size_t option_count;
} wb_debrid_selection_t;

static pthread_mutex_t g_debrid_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_debrid_selection_t g_selections[WB_DEBRID_MAX_SELECTIONS];
static uint64_t g_selection_seq = 1;

/* ----------------------------------------------------------- string util -- */

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz)
        n = dst_sz - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static char *dup_str(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (p)
        memcpy(p, s, n);
    return p;
}

static char *url_encode_str(const char *s)
{
    if (!s)
        return dup_str("");
    CURL *eh = curl_easy_init();
    if (!eh)
        return NULL;
    char *esc = curl_easy_escape(eh, s, 0);
    char *out = esc ? dup_str(esc) : NULL;
    if (esc)
        curl_free(esc);
    curl_easy_cleanup(eh);
    return out;
}

static const char *strip_bearer(const char *token)
{
    if (!token)
        return "";
    while (*token && isspace((unsigned char)*token))
        token++;
    if (strncasecmp(token, "Bearer ", 7) == 0)
    {
        token += 7;
        while (*token && isspace((unsigned char)*token))
            token++;
    }
    return token;
}

static bool get_service_token(wb_debrid_service_t service, char *out, size_t out_sz)
{
    wb_settings_snapshot_t cfg;
    wb_config_snapshot(&cfg);
    const char *raw = (service == WB_DEBRID_TORBOX) ? cfg.torbox_token : cfg.real_debrid_token;
    const char *clean = strip_bearer(raw);
    copy_str(out, out_sz, clean);
    return out[0] != '\0';
}

static int debrid_http_json(const char *base, const char *path, const char *method,
                            const char *token, const char *body, const char *content_type,
                            cJSON **out_json, int *out_http_status, char *err, size_t err_sz)
{
    if (out_json)
        *out_json = NULL;
    if (out_http_status)
        *out_http_status = 0;

    char url[2048];
    int n = snprintf(url, sizeof url, "%s%s", base, path);
    if (n <= 0 || (size_t)n >= sizeof url)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "API URL is too long");
        return -1;
    }

    char auth_hdr[600] = {0};
    const char *hdrs[2];
    size_t hdr_count = 0;
    if (token && *token)
    {
        snprintf(auth_hdr, sizeof auth_hdr, "Authorization: Bearer %s", token);
        hdrs[hdr_count++] = auth_hdr;
    }
    hdrs[hdr_count++] = "Accept: application/json";

    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.method = method;
    opts.body = body;
    opts.body_len = body ? strlen(body) : 0;
    opts.content_type = content_type;
    opts.headers = hdrs;
    opts.header_count = hdr_count;
    opts.follow_redirects = true;
    opts.timeout_sec = 25;
    opts.max_bytes = 4u * 1024u * 1024u;

    wb_http_client_resp_t resp;
    if (wb_http_request(url, &opts, &resp) != 0)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "%s", resp.error[0] ? resp.error : "Debrid request failed");
        wb_http_resp_free(&resp);
        return -1;
    }
    if (out_http_status)
        *out_http_status = resp.status;

    cJSON *parsed = (resp.body && resp.body_len > 0)
                        ? cJSON_ParseWithLength(resp.body, resp.body_len)
                        : NULL;
    if (resp.status < 200 || resp.status >= 300)
    {
        const char *api_err = NULL;
        if (cJSON_IsObject(parsed))
        {
            const cJSON *e = cJSON_GetObjectItemCaseSensitive(parsed, "error");
            if (!cJSON_IsString(e))
                e = cJSON_GetObjectItemCaseSensitive(parsed, "detail");
            if (!cJSON_IsString(e))
                e = cJSON_GetObjectItemCaseSensitive(parsed, "message");
            if (cJSON_IsString(e) && e->valuestring && e->valuestring[0])
                api_err = e->valuestring;
        }
        if (err && err_sz)
        {
            if (api_err)
                snprintf(err, err_sz, "%s", api_err);
            else
                snprintf(err, err_sz, "Debrid API returned HTTP %d", resp.status);
        }
        cJSON_Delete(parsed);
        wb_http_resp_free(&resp);
        return -1;
    }
    wb_http_resp_free(&resp);

    if (!parsed)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Invalid JSON from debrid API");
        return -1;
    }
    if (out_json)
        *out_json = parsed;
    else
        cJSON_Delete(parsed);
    return 0;
}

/* ------------------------------------------------------ init / shutdown -- */

int wb_debrid_init(void)
{
    pthread_mutex_lock(&g_debrid_lock);
    memset(g_selections, 0, sizeof g_selections);
    g_selection_seq = 1;
    pthread_mutex_unlock(&g_debrid_lock);
    return 0;
}

void wb_debrid_shutdown(void)
{
    pthread_mutex_lock(&g_debrid_lock);
    memset(g_selections, 0, sizeof g_selections);
    pthread_mutex_unlock(&g_debrid_lock);
}

bool wb_debrid_parse_service(const char *name, wb_debrid_service_t *out)
{
    if (!name || !*name || !out)
        return false;
    if (strcasecmp(name, "torbox") == 0 || strcasecmp(name, "tor-box") == 0)
    {
        *out = WB_DEBRID_TORBOX;
        return true;
    }
    if (strcasecmp(name, "real-debrid") == 0 || strcasecmp(name, "realdebrid") == 0 ||
        strcasecmp(name, "rd") == 0)
    {
        *out = WB_DEBRID_REAL_DEBRID;
        return true;
    }
    return false;
}

/* ----------------------------------------------------- status / refresh -- */

static cJSON *status_to_json(const wb_debrid_status_t *st)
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

static void add_domain_unique(wb_debrid_status_t *st, const char *domain, size_t *cap)
{
    if (!domain || !*domain)
        return;
    for (size_t i = 0; i < st->domains_len; i++)
    {
        if (st->domains[i] && strcasecmp(st->domains[i], domain) == 0)
            return;
    }
    if (st->domains_len == *cap)
    {
        size_t next = *cap ? (*cap * 2) : 64;
        char **grown = realloc(st->domains, next * sizeof(char *));
        if (!grown)
            return;
        st->domains = grown;
        *cap = next;
    }
    char *copy = dup_str(domain);
    if (copy)
        st->domains[st->domains_len++] = copy;
}

static void refresh_real_debrid(const char *token, wb_debrid_status_t *st)
{
    st->configured = token[0] != '\0';
    st->last_checked_at = wb_now_sec();
    if (!st->configured)
    {
        copy_str(st->error, sizeof st->error, "Real-Debrid token is not configured");
        return;
    }

    cJSON *user = NULL;
    int http_code = 0;
    char err[256] = {0};
    if (debrid_http_json(WB_RD_API_BASE, "/user", "GET", token, NULL, NULL,
                         &user, &http_code, err, sizeof err) != 0)
    {
        copy_str(st->error, sizeof st->error, err[0] ? err : "Real-Debrid authentication failed");
        return;
    }
    st->valid = true;
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(user, "type");
    if (cJSON_IsString(type) && type->valuestring)
    {
        copy_str(st->account_type, sizeof st->account_type, type->valuestring);
        st->premium = (strcasecmp(type->valuestring, "premium") == 0);
    }
    const cJSON *prem = cJSON_GetObjectItemCaseSensitive(user, "premium");
    if (cJSON_IsNumber(prem) && prem->valuedouble > 0.0)
        st->premium = true;
    cJSON_Delete(user);

    cJSON *hosts = NULL;
    if (debrid_http_json(WB_RD_API_BASE, "/hosts", "GET", NULL, NULL, NULL,
                         &hosts, &http_code, NULL, 0) == 0)
    {
        if (cJSON_IsObject(hosts))
            st->hoster_count = cJSON_GetArraySize(hosts);
        cJSON_Delete(hosts);
    }

    cJSON *domains = NULL;
    if (debrid_http_json(WB_RD_API_BASE, "/hosts/domains", "GET", NULL, NULL, NULL,
                         &domains, &http_code, NULL, 0) == 0)
    {
        size_t cap = 0;
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, domains)
        {
            if (cJSON_IsString(item) && item->valuestring)
                add_domain_unique(st, item->valuestring, &cap);
        }
        st->domain_count = (int64_t)st->domains_len;
        cJSON_Delete(domains);
    }
    wb_log("info", "debrid", "Real-Debrid refreshed: valid=%d premium=%d hosters=%lld domains=%lld",
           st->valid, st->premium, (long long)st->hoster_count, (long long)st->domain_count);
}

static void refresh_torbox(const char *token, wb_debrid_status_t *st)
{
    st->configured = token[0] != '\0';
    st->last_checked_at = wb_now_sec();
    if (!st->configured)
    {
        copy_str(st->error, sizeof st->error, "TorBox token is not configured");
        return;
    }

    cJSON *me = NULL;
    int http_code = 0;
    char err[256] = {0};
    if (debrid_http_json(WB_TB_API_BASE, "/v1/api/user/me?settings=false", "GET", token,
                         NULL, NULL, &me, &http_code, err, sizeof err) != 0)
    {
        copy_str(st->error, sizeof st->error, err[0] ? err : "TorBox authentication failed");
        return;
    }
    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(me, "success");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(me, "data");
    if (!cJSON_IsTrue(ok) || !cJSON_IsObject(data))
    {
        const cJSON *detail = cJSON_GetObjectItemCaseSensitive(me, "detail");
        copy_str(st->error, sizeof st->error,
                 (cJSON_IsString(detail) && detail->valuestring) ? detail->valuestring : "TorBox token rejected");
        cJSON_Delete(me);
        return;
    }
    st->valid = true;
    const cJSON *plan = cJSON_GetObjectItemCaseSensitive(data, "plan");
    const cJSON *sub = cJSON_GetObjectItemCaseSensitive(data, "is_subscribed");
    int plan_id = cJSON_IsNumber(plan) ? (int)plan->valuedouble : 0;
    st->premium = (plan_id > 0) || cJSON_IsTrue(sub);
    switch (plan_id)
    {
    case 1: copy_str(st->account_type, sizeof st->account_type, "essential"); break;
    case 2: copy_str(st->account_type, sizeof st->account_type, "pro"); break;
    case 3: copy_str(st->account_type, sizeof st->account_type, "standard"); break;
    default: copy_str(st->account_type, sizeof st->account_type, st->premium ? "paid" : "free"); break;
    }
    cJSON_Delete(me);

    cJSON *hosters = NULL;
    if (debrid_http_json(WB_TB_API_BASE, "/v1/api/webdl/hosters", "GET", token,
                         NULL, NULL, &hosters, &http_code, NULL, 0) == 0)
    {
        const cJSON *hdata = cJSON_GetObjectItemCaseSensitive(hosters, "data");
        size_t cap = 0;
        if (cJSON_IsArray(hdata))
        {
            const cJSON *h = NULL;
            cJSON_ArrayForEach(h, hdata)
            {
                if (!cJSON_IsObject(h))
                    continue;
                const cJSON *hst = cJSON_GetObjectItemCaseSensitive(h, "status");
                if (cJSON_IsBool(hst) && cJSON_IsFalse(hst))
                    continue;
                st->hoster_count++;
                const cJSON *doms = cJSON_GetObjectItemCaseSensitive(h, "domains");
                const cJSON *d = NULL;
                cJSON_ArrayForEach(d, doms)
                {
                    if (cJSON_IsString(d) && d->valuestring)
                        add_domain_unique(st, d->valuestring, &cap);
                }
            }
        }
        st->domain_count = (int64_t)st->domains_len;
        cJSON_Delete(hosters);
    }
    wb_log("info", "debrid", "TorBox refreshed: valid=%d premium=%d hosters=%lld domains=%lld",
           st->valid, st->premium, (long long)st->hoster_count, (long long)st->domain_count);
}

cJSON *wb_debrid_refresh_json(wb_debrid_service_t service, int *out_status, char *err, size_t err_sz)
{
    char token[512] = {0};
    get_service_token(service, token, sizeof token);

    wb_debrid_status_t st;
    memset(&st, 0, sizeof st);
    if (service == WB_DEBRID_TORBOX)
        refresh_torbox(token, &st);
    else
        refresh_real_debrid(token, &st);

    wb_config_set_debrid_status(service == WB_DEBRID_TORBOX, &st);
    cJSON *out = status_to_json(&st);
    wb_debrid_status_free(&st);
    if (!out)
    {
        if (out_status)
            *out_status = 500;
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }
    if (out_status)
        *out_status = 200;
    return out;
}

#define WB_DEBRID_FRESH_SEC (6 * 60 * 60)
#define WB_DEBRID_RETRY_SEC 60

static pthread_mutex_t g_fresh_lock = PTHREAD_MUTEX_INITIALIZER;

void wb_debrid_ensure_fresh(void)
{
    pthread_mutex_lock(&g_fresh_lock); /* one check at a time; later callers see its result */
    for (int i = 0; i < 2; i++)
    {
        const bool is_tb = i == 1;
        bool configured = false, valid = false;
        int64_t checked = 0;
        wb_config_debrid_check_info(is_tb, &configured, &valid, &checked);
        if (!configured)
            continue;
        const int64_t age = wb_now_sec() - checked;
        if (checked > 0 && age >= 0 && age < (valid ? WB_DEBRID_FRESH_SEC : WB_DEBRID_RETRY_SEC))
            continue;
        int status = 0;
        cJSON *res = wb_debrid_refresh_json(is_tb ? WB_DEBRID_TORBOX : WB_DEBRID_REAL_DEBRID, &status, NULL, 0);
        cJSON_Delete(res);
    }
    pthread_mutex_unlock(&g_fresh_lock);
}

/* ------------------------------------------------ unrestrict / resolution -- */

static int rd_unrestrict_options(const char *token, const char *link_url,
                                 wb_debrid_option_t *opts, size_t *out_count,
                                 char *err, size_t err_sz)
{
    *out_count = 0;
    char *enc = url_encode_str(link_url);
    if (!enc)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    size_t blen = strlen(enc) + 16;
    char *post_body = malloc(blen);
    if (!post_body)
    {
        free(enc);
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    snprintf(post_body, blen, "link=%s", enc);
    free(enc);

    cJSON *root = NULL;
    int http_code = 0;
    int rc = debrid_http_json(WB_RD_API_BASE, "/unrestrict/link", "POST", token,
                              post_body, "application/x-www-form-urlencoded",
                              &root, &http_code, err, err_sz);
    free(post_body);
    if (rc != 0)
        return -1;

    const cJSON *dl = cJSON_GetObjectItemCaseSensitive(root, "download");
    if (cJSON_IsString(dl) && dl->valuestring && dl->valuestring[0])
    {
        wb_debrid_option_t *o = &opts[0];
        memset(o, 0, sizeof *o);
        o->index = 0;
        copy_str(o->download, sizeof o->download, dl->valuestring);
        const cJSON *fn = cJSON_GetObjectItemCaseSensitive(root, "filename");
        if (cJSON_IsString(fn) && fn->valuestring && fn->valuestring[0])
            copy_str(o->filename, sizeof o->filename, fn->valuestring);
        else
            wb_http_filename_from_headers(NULL, o->download, o->filename, sizeof o->filename);
        const cJSON *host = cJSON_GetObjectItemCaseSensitive(root, "host");
        copy_str(o->host, sizeof o->host,
                 (cJSON_IsString(host) && host->valuestring) ? host->valuestring : "Real-Debrid");
        const cJSON *fs = cJSON_GetObjectItemCaseSensitive(root, "filesize");
        if (cJSON_IsNumber(fs) && fs->valuedouble > 0.0)
            o->filesize = (int64_t)fs->valuedouble;
        *out_count = 1;
    }
    cJSON_Delete(root);

    if (*out_count == 0)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Real-Debrid did not return a download URL");
        return -1;
    }
    return 0;
}

static int tb_request_dl_url(const char *token, int64_t web_id, int64_t file_id,
                             char *out_url, size_t out_url_sz, char *err, size_t err_sz)
{
    char *enc_tok = url_encode_str(token);
    if (!enc_tok)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    char path[1024];
    snprintf(path, sizeof path,
             "/v1/api/webdl/requestdl?token=%s&web_id=%lld&file_id=%lld&redirect=false&append_name=true",
             enc_tok, (long long)web_id, (long long)file_id);
    free(enc_tok);

    cJSON *root = NULL;
    int http_code = 0;
    if (debrid_http_json(WB_TB_API_BASE, path, "GET", token, NULL, NULL,
                         &root, &http_code, err, err_sz) != 0)
        return -1;

    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(root, "success");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (cJSON_IsTrue(ok) && cJSON_IsString(data) && data->valuestring && data->valuestring[0])
    {
        copy_str(out_url, out_url_sz, data->valuestring);
        cJSON_Delete(root);
        return 0;
    }
    const cJSON *detail = cJSON_GetObjectItemCaseSensitive(root, "detail");
    if (err && err_sz)
        snprintf(err, err_sz, "%s",
                 (cJSON_IsString(detail) && detail->valuestring) ? detail->valuestring : "TorBox did not return a download link");
    cJSON_Delete(root);
    return -1;
}

static int tb_create_and_poll_options(const char *token, const char *link_url,
                                      wb_debrid_option_t *opts, size_t *out_count,
                                      char *err, size_t err_sz)
{
    *out_count = 0;
    char *enc = url_encode_str(link_url);
    if (!enc)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    size_t blen = strlen(enc) + 16;
    char *post_body = malloc(blen);
    if (!post_body)
    {
        free(enc);
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    snprintf(post_body, blen, "link=%s", enc);
    free(enc);

    cJSON *created = NULL;
    int http_code = 0;
    int rc = debrid_http_json(WB_TB_API_BASE, "/v1/api/webdl/createwebdownload", "POST", token,
                              post_body, "application/x-www-form-urlencoded",
                              &created, &http_code, err, err_sz);
    free(post_body);
    if (rc != 0)
        return -1;

    const cJSON *ok = cJSON_GetObjectItemCaseSensitive(created, "success");
    const cJSON *data = cJSON_GetObjectItemCaseSensitive(created, "data");
    int64_t web_id = 0;
    if (cJSON_IsTrue(ok) && cJSON_IsObject(data))
    {
        const cJSON *wid = cJSON_GetObjectItemCaseSensitive(data, "webdownload_id");
        if (!cJSON_IsNumber(wid))
            wid = cJSON_GetObjectItemCaseSensitive(data, "id");
        if (cJSON_IsNumber(wid))
            web_id = (int64_t)wid->valuedouble;
    }
    if (web_id <= 0)
    {
        const cJSON *detail = cJSON_GetObjectItemCaseSensitive(created, "detail");
        if (err && err_sz)
            snprintf(err, err_sz, "%s",
                     (cJSON_IsString(detail) && detail->valuestring) ? detail->valuestring : "TorBox could not create web download");
        cJSON_Delete(created);
        return -1;
    }
    cJSON_Delete(created);

    /* Poll /v1/api/webdl/mylist?id=<web_id>&bypass_cache=true until files are ready. */
    char poll_path[192];
    snprintf(poll_path, sizeof poll_path, "/v1/api/webdl/mylist?id=%lld&bypass_cache=true",
             (long long)web_id);

    for (int attempt = 0; attempt < WB_TB_POLL_MAX_ATTEMPTS; attempt++)
    {
        cJSON *info = NULL;
        if (debrid_http_json(WB_TB_API_BASE, poll_path, "GET", token, NULL, NULL,
                             &info, &http_code, err, err_sz) == 0)
        {
            const cJSON *item = cJSON_GetObjectItemCaseSensitive(info, "data");
            if (cJSON_IsArray(item))
                item = cJSON_GetArrayItem(item, 0);
            if (cJSON_IsObject(item))
            {
                const cJSON *ready = cJSON_GetObjectItemCaseSensitive(item, "download_present");
                const cJSON *files = cJSON_GetObjectItemCaseSensitive(item, "files");
                if (cJSON_IsTrue(ready) || (cJSON_IsArray(files) && cJSON_GetArraySize(files) > 0))
                {
                    if (cJSON_IsArray(files) && cJSON_GetArraySize(files) > 0)
                    {
                        size_t count = 0;
                        const cJSON *f = NULL;
                        cJSON_ArrayForEach(f, files)
                        {
                            if (!cJSON_IsObject(f) || count >= WB_DEBRID_MAX_OPTIONS)
                                continue;
                            const cJSON *fid = cJSON_GetObjectItemCaseSensitive(f, "id");
                            const cJSON *fn = cJSON_GetObjectItemCaseSensitive(f, "short_name");
                            if (!cJSON_IsString(fn) || !fn->valuestring || !fn->valuestring[0])
                                fn = cJSON_GetObjectItemCaseSensitive(f, "name");
                            const cJSON *fs = cJSON_GetObjectItemCaseSensitive(f, "size");
                            wb_debrid_option_t *o = &opts[count];
                            memset(o, 0, sizeof *o);
                            o->index = (int)count;
                            o->web_id = web_id;
                            o->file_id = cJSON_IsNumber(fid) ? (int64_t)fid->valuedouble : 0;
                            snprintf(o->download, sizeof o->download, "%lld", (long long)o->file_id);
                            copy_str(o->filename, sizeof o->filename,
                                     (cJSON_IsString(fn) && fn->valuestring) ? fn->valuestring : "download.bin");
                            copy_str(o->host, sizeof o->host, "TorBox");
                            o->filesize = cJSON_IsNumber(fs) ? (int64_t)fs->valuedouble : 0;
                            count++;
                        }
                        *out_count = count;
                    }
                    else
                    {
                        const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
                        const cJSON *sz = cJSON_GetObjectItemCaseSensitive(item, "size");
                        wb_debrid_option_t *o = &opts[0];
                        memset(o, 0, sizeof *o);
                        o->index = 0;
                        o->web_id = web_id;
                        o->file_id = 0;
                        copy_str(o->download, sizeof o->download, "0");
                        copy_str(o->filename, sizeof o->filename,
                                 (cJSON_IsString(name) && name->valuestring) ? name->valuestring : "download.bin");
                        copy_str(o->host, sizeof o->host, "TorBox");
                        o->filesize = cJSON_IsNumber(sz) ? (int64_t)sz->valuedouble : 0;
                        *out_count = 1;
                    }
                    cJSON_Delete(info);
                    return 0;
                }
            }
            cJSON_Delete(info);
        }
        usleep(WB_TB_POLL_INTERVAL_US);
    }
    if (err && err_sz)
        snprintf(err, err_sz, "Timed out waiting for TorBox to prepare download");
    return -1;
}

int wb_debrid_unrestrict_url(wb_debrid_service_t service, const char *link_url,
                             wb_debrid_resolved_t *out, char *err, size_t err_sz)
{
    if (!out || !link_url || !*link_url)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Link URL is required");
        return -1;
    }
    memset(out, 0, sizeof *out);

    char norm_url[2048];
    if (!wb_normalize_download_url(link_url, norm_url, sizeof norm_url))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Only http:// and https:// download URLs are supported");
        return -1;
    }

    char token[512] = {0};
    if (!get_service_token(service, token, sizeof token))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "%s token is not configured",
                     service == WB_DEBRID_TORBOX ? "TorBox" : "Real-Debrid");
        return -1;
    }

    wb_debrid_option_t *opts = calloc(WB_DEBRID_MAX_OPTIONS, sizeof *opts);
    if (!opts)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    size_t count = 0;
    int rc = (service == WB_DEBRID_TORBOX)
                 ? tb_create_and_poll_options(token, norm_url, opts, &count, err, err_sz)
                 : rd_unrestrict_options(token, norm_url, opts, &count, err, err_sz);
    if (rc != 0 || count == 0)
    {
        free(opts);
        return -1;
    }
    if (service == WB_DEBRID_TORBOX)
    {
        if (tb_request_dl_url(token, opts[0].web_id, opts[0].file_id,
                              out->url, sizeof out->url, err, err_sz) != 0)
        {
            free(opts);
            return -1;
        }
    }
    else
    {
        copy_str(out->url, sizeof out->url, opts[0].download);
    }
    copy_str(out->filename, sizeof out->filename, opts[0].filename);
    copy_str(out->host, sizeof out->host, opts[0].host);
    out->filesize = opts[0].filesize;
    free(opts);
    return 0;
}

/* -------------------------------------------------- selection + queueing -- */

static void store_selection(wb_debrid_service_t service, const wb_package_link_info_t *pkg,
                            const wb_debrid_option_t *opts, size_t count,
                            char *out_id, size_t out_id_sz)
{
    int64_t now = wb_now_sec();
    pthread_mutex_lock(&g_debrid_lock);
    size_t slot = 0;
    int64_t oldest = INT64_MAX;
    for (size_t i = 0; i < WB_DEBRID_MAX_SELECTIONS; i++)
    {
        if (!g_selections[i].in_use || now - g_selections[i].created_at > WB_DEBRID_SELECTION_TTL_SEC)
        {
            slot = i;
            break;
        }
        if (g_selections[i].created_at < oldest)
        {
            oldest = g_selections[i].created_at;
            slot = i;
        }
    }
    wb_debrid_selection_t *sel = &g_selections[slot];
    memset(sel, 0, sizeof *sel);
    sel->in_use = true;
    snprintf(sel->selection_id, sizeof sel->selection_id, "sel-%llu-%lld",
             (unsigned long long)g_selection_seq++, (long long)now);
    sel->service = service;
    sel->pkg_info = *pkg;
    sel->created_at = now;
    if (count > WB_DEBRID_MAX_OPTIONS)
        count = WB_DEBRID_MAX_OPTIONS;
    memcpy(sel->options, opts, count * sizeof *opts);
    sel->option_count = count;
    copy_str(out_id, out_id_sz, sel->selection_id);
    pthread_mutex_unlock(&g_debrid_lock);
}

static bool take_selection(const char *selection_id, wb_debrid_selection_t *out)
{
    if (!selection_id || !*selection_id)
        return false;
    int64_t now = wb_now_sec();
    pthread_mutex_lock(&g_debrid_lock);
    for (size_t i = 0; i < WB_DEBRID_MAX_SELECTIONS; i++)
    {
        if (g_selections[i].in_use && strcmp(g_selections[i].selection_id, selection_id) == 0)
        {
            if (now - g_selections[i].created_at > WB_DEBRID_SELECTION_TTL_SEC)
            {
                g_selections[i].in_use = false;
                pthread_mutex_unlock(&g_debrid_lock);
                return false;
            }
            *out = g_selections[i];
            pthread_mutex_unlock(&g_debrid_lock);
            return true;
        }
    }
    pthread_mutex_unlock(&g_debrid_lock);
    return false;
}

static cJSON *enqueue_option_list(wb_debrid_service_t service, const char *token,
                                  const wb_package_link_info_t *pkg,
                                  const wb_debrid_option_t *opts, const int *indexes,
                                  size_t index_count, int *out_status, char *err, size_t err_sz)
{
    cJSON *dispatch = cJSON_CreateArray();
    if (!dispatch)
    {
        if (out_status)
            *out_status = 500;
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }

    for (size_t i = 0; i < index_count; i++)
    {
        const wb_debrid_option_t *o = &opts[indexes[i]];
        char direct_url[2048] = {0};
        char qerr[256] = {0};
        int rc = 0;
        if (service == WB_DEBRID_TORBOX)
            rc = tb_request_dl_url(token, o->web_id, o->file_id, direct_url, sizeof direct_url, qerr, sizeof qerr);
        else
            copy_str(direct_url, sizeof direct_url, o->download);

        int64_t job_id = 0;
        if (rc == 0)
        {
            rc = wb_queue_enqueue_resolved(pkg, direct_url, o->filename, "", NULL, NULL,
                                           o->filesize, (int)service, pkg->url,
                                           &job_id, qerr, sizeof qerr);
        }

        cJSON *dr = cJSON_CreateObject();
        if (dr)
        {
            cJSON_AddBoolToObject(dr, "ok", rc == 0);
            cJSON_AddStringToObject(dr, "kind", "queued");
            cJSON_AddBoolToObject(dr, "accepted", rc == 0);
            cJSON_AddStringToObject(dr, "title", pkg->title[0] ? pkg->title : o->filename);
            cJSON_AddStringToObject(dr, "message", rc == 0 ? "Queued download" : qerr);
            cJSON_AddStringToObject(dr, "contentId", pkg->title_id);
            cJSON_AddNumberToObject(dr, "jobId", (double)job_id);
            cJSON_AddStringToObject(dr, "fileName", o->filename);
            if (rc != 0)
                cJSON_AddStringToObject(dr, "error", qerr);
            cJSON_AddItemToArray(dispatch, dr);
        }
    }

    cJSON *resp = wb_queue_snapshot_json();
    if (!resp)
        resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "needsSelection", false);
    cJSON_AddItemToObject(resp, "dispatchResults", dispatch);
    if (out_status)
        *out_status = 200;
    return resp;
}

cJSON *wb_debrid_queue_request(const cJSON *body, int *out_status, char *err, size_t err_sz)
{
    if (out_status)
        *out_status = 400;
    if (!cJSON_IsObject(body))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Request body must be a JSON object");
        return NULL;
    }

    const cJSON *svc_item = cJSON_GetObjectItemCaseSensitive(body, "service");
    wb_debrid_service_t service = WB_DEBRID_REAL_DEBRID;
    if (!cJSON_IsString(svc_item) || !wb_debrid_parse_service(svc_item->valuestring, &service))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Unsupported debrid service");
        return NULL;
    }

    char token[512] = {0};
    if (!get_service_token(service, token, sizeof token))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "%s token is not configured",
                     service == WB_DEBRID_TORBOX ? "TorBox" : "Real-Debrid");
        return NULL;
    }

    /* Case 1: completing a previous multi-file selection. */
    const cJSON *sel_item = cJSON_GetObjectItemCaseSensitive(body, "selectionId");
    if (cJSON_IsString(sel_item) && sel_item->valuestring && sel_item->valuestring[0])
    {
        wb_debrid_selection_t *sel = malloc(sizeof *sel);
        if (!sel)
        {
            if (out_status)
                *out_status = 500;
            if (err && err_sz)
                snprintf(err, err_sz, "Out of memory");
            return NULL;
        }
        if (!take_selection(sel_item->valuestring, sel))
        {
            free(sel);
            if (out_status)
                *out_status = 404;
            if (err && err_sz)
                snprintf(err, err_sz, "Debrid selection expired or not found");
            return NULL;
        }
        const cJSON *idx_arr = cJSON_GetObjectItemCaseSensitive(body, "indexes");
        int idxs[WB_DEBRID_MAX_OPTIONS];
        size_t count = 0;
        const cJSON *it = NULL;
        cJSON_ArrayForEach(it, idx_arr)
        {
            if (!cJSON_IsNumber(it))
                continue;
            int v = (int)it->valuedouble;
            if (v >= 0 && (size_t)v < sel->option_count && count < WB_DEBRID_MAX_OPTIONS)
                idxs[count++] = v;
        }
        if (count == 0)
        {
            free(sel);
            if (err && err_sz)
                snprintf(err, err_sz, "Choose at least one valid file index");
            return NULL;
        }
        cJSON *resp = enqueue_option_list(sel->service, token, &sel->pkg_info,
                                          sel->options, idxs, count, out_status, err, err_sz);
        free(sel);
        return resp;
    }

    /* Case 2: initial packageId + linkIndex debrid resolution. */
    const cJSON *pid_item = cJSON_GetObjectItemCaseSensitive(body, "packageId");
    const cJSON *li_item = cJSON_GetObjectItemCaseSensitive(body, "linkIndex");
    if (!cJSON_IsNumber(pid_item) || !cJSON_IsNumber(li_item))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "packageId and linkIndex are required");
        return NULL;
    }
    wb_package_link_info_t pkg;
    if (!wb_catalog_find_link((int64_t)pid_item->valuedouble, (int64_t)li_item->valuedouble, &pkg))
    {
        if (out_status)
            *out_status = 404;
        if (err && err_sz)
            snprintf(err, err_sz, "Package or download link not found");
        return NULL;
    }

    char norm_url[2048];
    if (!wb_normalize_download_url(pkg.url, norm_url, sizeof norm_url))
    {
        if (out_status)
            *out_status = 400;
        if (err && err_sz)
            snprintf(err, err_sz, "Only http:// and https:// download URLs are supported");
        return NULL;
    }
    copy_str(pkg.url, sizeof pkg.url, norm_url);

    wb_debrid_option_t *opts = calloc(WB_DEBRID_MAX_OPTIONS, sizeof *opts);
    if (!opts)
    {
        if (out_status)
            *out_status = 500;
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }
    size_t opt_count = 0;
    int rc = (service == WB_DEBRID_TORBOX)
                 ? tb_create_and_poll_options(token, pkg.url, opts, &opt_count, err, err_sz)
                 : rd_unrestrict_options(token, pkg.url, opts, &opt_count, err, err_sz);
    if (rc != 0 || opt_count == 0)
    {
        free(opts);
        if (out_status)
            *out_status = 502;
        return NULL;
    }

    if (opt_count == 1)
    {
        int only[1] = {0};
        cJSON *resp = enqueue_option_list(service, token, &pkg, opts, only, 1, out_status, err, err_sz);
        free(opts);
        return resp;
    }

    char sel_id[64] = {0};
    store_selection(service, &pkg, opts, opt_count, sel_id, sizeof sel_id);
    cJSON *resp = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!resp || !arr)
    {
        free(opts);
        cJSON_Delete(resp);
        cJSON_Delete(arr);
        if (out_status)
            *out_status = 500;
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddBoolToObject(resp, "needsSelection", true);
    cJSON_AddStringToObject(resp, "selectionId", sel_id);
    for (size_t i = 0; i < opt_count; i++)
    {
        cJSON *o = cJSON_CreateObject();
        if (!o)
            continue;
        cJSON_AddNumberToObject(o, "index", opts[i].index);
        cJSON_AddStringToObject(o, "filename", opts[i].filename);
        cJSON_AddNumberToObject(o, "filesize", (double)opts[i].filesize);
        cJSON_AddStringToObject(o, "host", opts[i].host);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(resp, "options", arr);
    free(opts);
    if (out_status)
        *out_status = 200;
    return resp;
}
