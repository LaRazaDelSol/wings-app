/* Wings native backend - catalog sources, default-sources manifest, and library index.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "catalog.h"
#include "backend.h"
#include "http_client.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define WB_CATALOG_MAX_BYTES (16u * 1024u * 1024u)
#define WB_MANIFEST_MAX_BYTES (256u * 1024u)
#define WB_DEFAULT_MANIFEST_URL \
    "https://raw.githubusercontent.com/pegasus-ps5/pegasus-dl/main/catalogs/default-sources.json"

/* Strings are exact-size heap copies (never NULL once set; see pstr): fixed arrays here cost
 * ~6 KB per package + ~2 KB per link, which pushed a 7k-package catalog past the payload's
 * memory budget on the console. */
typedef struct
{
    char *name;
    char *url;
} wb_dl_link_t;

typedef struct
{
    int64_t id;
    int64_t source_id;
    char *source_name;
    char *title_id;
    char *title;
    char *version;
    char *poster_url;
    char *download_source;
    char *description;
    int64_t size_bytes;
    wb_dl_link_t *links;
    size_t link_count;
} wb_package_t;

static const char *pstr(const char *s)
{
    return s ? s : "";
}

/* Replace *dst with a copy of src (capped at max bytes). Returns false on OOM. */
static bool set_pstr(char **dst, const char *src, size_t max)
{
    size_t n = src ? strnlen(src, max) : 0;
    char *c = malloc(n + 1);
    if (!c)
        return false;
    if (n)
        memcpy(c, src, n);
    c[n] = '\0';
    free(*dst);
    *dst = c;
    return true;
}

typedef struct
{
    int64_t id;
    char name[128];
    char kind[16];
    char url[1024];
    bool enabled;
    bool managed;
    bool deletable;
    bool is_new;
    bool has_catalog;
    char managed_id[64];
    char description[256];
    int64_t last_refresh_at;
    int64_t last_refresh_attempt_at;
    size_t package_count;
    size_t skipped_count;
    char status[160];
} wb_source_t;

typedef struct
{
    char id[64];
    char name[128];
    char description[256];
    char url[1024];
    bool default_enabled;
} wb_default_source_def_t;

typedef struct
{
    bool loaded;
    char status[32];
    int schema_version;
    int revision;
    int onboarding_revision;
    char last_error[256];
    wb_default_source_def_t *sources;
    size_t source_count;
} wb_manifest_t;

typedef struct
{
    char name[128];
    wb_package_t *packages;
    size_t package_count;
    size_t skipped_count;
} wb_parsed_catalog_t;

static pthread_mutex_t g_cat_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_source_t *g_sources = NULL;
static size_t g_source_count = 0;
static size_t g_source_cap = 0;
static wb_package_t *g_packages = NULL;
static size_t g_package_count = 0;
static size_t g_package_cap = 0;
static int64_t g_next_source_id = 1;
static int64_t g_next_package_id = 1;
static int g_accepted_onboarding_rev = 0;
static wb_manifest_t g_manifest;
static char *g_library_cache = NULL;
static size_t g_library_cache_len = 0;
static bool g_library_dirty = true;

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
    size_t len = strlen(src);
    if (len >= dst_sz)
        len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static bool url_is_http(const char *url)
{
    if (!url || !*url)
        return false;
    return strncasecmp(url, "http://", 7) == 0 || strncasecmp(url, "https://", 8) == 0;
}

static bool managed_id_valid(const char *id)
{
    if (!id || !*id)
        return false;
    size_t len = strlen(id);
    if (len == 0 || len >= 64)
        return false;
    if (!isalnum((unsigned char)id[0]) || !isalnum((unsigned char)id[len - 1]))
        return false;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '-' && c != '_')
            return false;
    }
    return true;
}

static const char *manifest_url(void)
{
    const char *env = getenv("WINGS_BACKEND_DEFAULT_SOURCES_URL");
    return (env && *env) ? env : WB_DEFAULT_MANIFEST_URL;
}

static void sources_meta_path(char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/sources.json", wb_data_dir());
}

static void source_cache_path(int64_t source_id, char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/sources/source-%lld.json", wb_data_dir(), (long long)source_id);
}

static void manifest_cache_path(char *out, size_t out_sz)
{
    snprintf(out, out_sz, "%s/cache/default-sources.json", wb_data_dir());
}

static void invalidate_library_cache_locked(void)
{
    free(g_library_cache);
    g_library_cache = NULL;
    g_library_cache_len = 0;
    g_library_dirty = true;
}

static void free_package_fields(wb_package_t *p)
{
    if (!p)
        return;
    free(p->source_name);
    free(p->title_id);
    free(p->title);
    free(p->version);
    free(p->poster_url);
    free(p->download_source);
    free(p->description);
    p->source_name = p->title_id = p->title = p->version = NULL;
    p->poster_url = p->download_source = p->description = NULL;
    for (size_t i = 0; p->links && i < p->link_count; i++)
    {
        free(p->links[i].name);
        free(p->links[i].url);
    }
    free(p->links);
    p->links = NULL;
    p->link_count = 0;
}

static void free_parsed_catalog(wb_parsed_catalog_t *pc)
{
    if (!pc)
        return;
    for (size_t i = 0; i < pc->package_count; i++)
        free_package_fields(&pc->packages[i]);
    free(pc->packages);
    memset(pc, 0, sizeof *pc);
}

static void free_manifest(wb_manifest_t *m)
{
    if (!m)
        return;
    free(m->sources);
    memset(m, 0, sizeof *m);
}

/* -------------------------------------------------------- catalog parser -- */

static int parse_catalog_json(const char *json, size_t len, wb_parsed_catalog_t *out,
                              char *err, size_t err_sz)
{
    memset(out, 0, sizeof *out);
    if (!json || len == 0)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Empty catalog JSON");
        return -1;
    }
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        if (err && err_sz)
            snprintf(err, err_sz, "Catalog root must be a JSON object");
        return -1;
    }
    const cJSON *pkgs = cJSON_GetObjectItemCaseSensitive(root, "packages");
    if (!cJSON_IsArray(pkgs))
    {
        cJSON_Delete(root);
        if (err && err_sz)
            snprintf(err, err_sz, "Catalog must contain a packages array");
        return -1;
    }
    const cJSON *name_item = cJSON_GetObjectItemCaseSensitive(root, "name");
    if (cJSON_IsString(name_item) && name_item->valuestring && name_item->valuestring[0])
        copy_str(out->name, sizeof out->name, name_item->valuestring);

    size_t cap = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, pkgs)
    {
        if (!cJSON_IsObject(item))
        {
            out->skipped_count++;
            continue;
        }
        const cJSON *tid = cJSON_GetObjectItemCaseSensitive(item, "titleId");
        const cJSON *title = cJSON_GetObjectItemCaseSensitive(item, "title");
        if (!cJSON_IsString(tid) || !tid->valuestring || !tid->valuestring[0] ||
            !cJSON_IsString(title) || !title->valuestring || !title->valuestring[0])
        {
            out->skipped_count++;
            continue;
        }
        const cJSON *size_item = cJSON_GetObjectItemCaseSensitive(item, "sizeBytes");
        int64_t size_bytes = 0;
        if (size_item != NULL)
        {
            if (!cJSON_IsNumber(size_item) || size_item->valuedouble < 0.0)
            {
                out->skipped_count++;
                continue;
            }
            size_bytes = (int64_t)size_item->valuedouble;
        }
        const cJSON *links_arr = cJSON_GetObjectItemCaseSensitive(item, "downloadLinks");
        if (links_arr != NULL && !cJSON_IsArray(links_arr))
        {
            out->skipped_count++;
            continue;
        }

        wb_package_t pkg;
        memset(&pkg, 0, sizeof pkg);
        pkg.size_bytes = size_bytes;
        const cJSON *ver = cJSON_GetObjectItemCaseSensitive(item, "version");
        const cJSON *poster = cJSON_GetObjectItemCaseSensitive(item, "posterUrl");
        const cJSON *dsrc = cJSON_GetObjectItemCaseSensitive(item, "downloadSource");
        const cJSON *desc = cJSON_GetObjectItemCaseSensitive(item, "description");
        /* Same caps as the old fixed buffers (minus the terminator), so output is unchanged. */
        bool str_ok = set_pstr(&pkg.title_id, tid->valuestring, 31) &&
                      set_pstr(&pkg.title, title->valuestring, 255) &&
                      set_pstr(&pkg.version, cJSON_IsString(ver) ? ver->valuestring : NULL, 63) &&
                      set_pstr(&pkg.poster_url, cJSON_IsString(poster) ? poster->valuestring : NULL, 511) &&
                      set_pstr(&pkg.download_source, cJSON_IsString(dsrc) ? dsrc->valuestring : NULL, 1023) &&
                      set_pstr(&pkg.description, cJSON_IsString(desc) ? desc->valuestring : NULL, 4095);
        if (!str_ok)
        {
            free_package_fields(&pkg);
            free_parsed_catalog(out);
            cJSON_Delete(root);
            if (err && err_sz)
                snprintf(err, err_sz, "Out of memory");
            return -1;
        }

        if (links_arr)
        {
            size_t lcap = 0;
            const cJSON *li = NULL;
            cJSON_ArrayForEach(li, links_arr)
            {
                if (!cJSON_IsObject(li))
                    continue;
                const cJSON *lu = cJSON_GetObjectItemCaseSensitive(li, "url");
                if (!cJSON_IsString(lu) || !lu->valuestring || !lu->valuestring[0])
                    continue;
                if (pkg.link_count == lcap)
                {
                    size_t next = lcap ? lcap * 2 : 4;
                    wb_dl_link_t *grown = realloc(pkg.links, next * sizeof *grown);
                    if (!grown)
                    {
                        free_package_fields(&pkg);
                        free_parsed_catalog(out);
                        cJSON_Delete(root);
                        if (err && err_sz)
                            snprintf(err, err_sz, "Out of memory");
                        return -1;
                    }
                    pkg.links = grown;
                    lcap = next;
                }
                wb_dl_link_t *dst = &pkg.links[pkg.link_count];
                memset(dst, 0, sizeof *dst);
                pkg.link_count++; /* counted now so free_package_fields owns it on failure */
                const cJSON *ln = cJSON_GetObjectItemCaseSensitive(li, "name");
                char fallback[32];
                snprintf(fallback, sizeof fallback, "Link %zu", pkg.link_count);
                const char *lname = (cJSON_IsString(ln) && ln->valuestring && ln->valuestring[0]) ? ln->valuestring
                                                                                                 : fallback;
                if (!set_pstr(&dst->name, lname, 127) || !set_pstr(&dst->url, lu->valuestring, 2047))
                {
                    free_package_fields(&pkg);
                    free_parsed_catalog(out);
                    cJSON_Delete(root);
                    if (err && err_sz)
                        snprintf(err, err_sz, "Out of memory");
                    return -1;
                }
            }
        }

        if (out->package_count == cap)
        {
            size_t next = cap ? cap * 2 : 64;
            wb_package_t *grown = realloc(out->packages, next * sizeof *grown);
            if (!grown)
            {
                free_package_fields(&pkg);
                free_parsed_catalog(out);
                cJSON_Delete(root);
                if (err && err_sz)
                    snprintf(err, err_sz, "Out of memory");
                return -1;
            }
            out->packages = grown;
            cap = next;
        }
        out->packages[out->package_count++] = pkg;
    }
    cJSON_Delete(root);

    if (out->package_count == 0)
    {
        free_parsed_catalog(out);
        if (err && err_sz)
            snprintf(err, err_sz, "Catalog did not contain valid packages");
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------- persistence helpers -- */

static int save_sources_meta_locked(char *err, size_t err_sz)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return -1;
    }
    cJSON_AddNumberToObject(root, "nextSourceId", (double)g_next_source_id);
    cJSON_AddNumberToObject(root, "acceptedOnboardingRevision", (double)g_accepted_onboarding_rev);
    for (size_t i = 0; i < g_source_count; i++)
    {
        const wb_source_t *s = &g_sources[i];
        cJSON *o = cJSON_CreateObject();
        if (!o)
            continue;
        cJSON_AddNumberToObject(o, "id", (double)s->id);
        cJSON_AddStringToObject(o, "name", s->name);
        cJSON_AddStringToObject(o, "kind", s->kind);
        cJSON_AddStringToObject(o, "url", s->url);
        cJSON_AddBoolToObject(o, "enabled", s->enabled);
        cJSON_AddBoolToObject(o, "managed", s->managed);
        cJSON_AddBoolToObject(o, "deletable", s->deletable);
        cJSON_AddBoolToObject(o, "isNew", s->is_new);
        cJSON_AddBoolToObject(o, "hasCatalog", s->has_catalog);
        cJSON_AddStringToObject(o, "managedId", s->managed_id);
        cJSON_AddStringToObject(o, "description", s->description);
        cJSON_AddNumberToObject(o, "lastRefreshAt", (double)s->last_refresh_at);
        cJSON_AddNumberToObject(o, "lastRefreshAttemptAt", (double)s->last_refresh_attempt_at);
        cJSON_AddNumberToObject(o, "packageCount", (double)s->package_count);
        cJSON_AddNumberToObject(o, "skippedCount", (double)s->skipped_count);
        cJSON_AddStringToObject(o, "status", s->status);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "sources", arr);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Could not serialize sources");
        return -1;
    }
    char path[640];
    sources_meta_path(path, sizeof path);
    int rc = wb_write_file_atomic(path, json, strlen(json), err, err_sz);
    free(json);
    return rc;
}

static wb_source_t *find_source_by_id_locked(int64_t id)
{
    for (size_t i = 0; i < g_source_count; i++)
    {
        if (g_sources[i].id == id)
            return &g_sources[i];
    }
    return NULL;
}

static wb_source_t *find_source_by_managed_id_locked(const char *managed_id)
{
    if (!managed_id || !*managed_id)
        return NULL;
    for (size_t i = 0; i < g_source_count; i++)
    {
        if (g_sources[i].managed && strcmp(g_sources[i].managed_id, managed_id) == 0)
            return &g_sources[i];
    }
    return NULL;
}

static wb_source_t *find_source_by_url_locked(const char *url)
{
    if (!url || !*url)
        return NULL;
    for (size_t i = 0; i < g_source_count; i++)
    {
        if (g_sources[i].url[0] && strcmp(g_sources[i].url, url) == 0)
            return &g_sources[i];
    }
    return NULL;
}

static void remove_packages_for_source_locked(int64_t source_id)
{
    size_t dst = 0;
    for (size_t i = 0; i < g_package_count; i++)
    {
        if (g_packages[i].source_id == source_id)
        {
            free_package_fields(&g_packages[i]);
        }
        else
        {
            if (dst != i)
                g_packages[dst] = g_packages[i];
            dst++;
        }
    }
    g_package_count = dst;
    invalidate_library_cache_locked();
}

static int append_packages_locked(int64_t source_id, const char *source_name,
                                  wb_parsed_catalog_t *parsed, char *err, size_t err_sz)
{
    size_t need = g_package_count + parsed->package_count;
    if (need > g_package_cap)
    {
        size_t next = g_package_cap ? g_package_cap : 128;
        while (next < need)
            next *= 2;
        wb_package_t *grown = realloc(g_packages, next * sizeof *grown);
        if (!grown)
        {
            if (err && err_sz)
                snprintf(err, err_sz, "Out of memory");
            return -1;
        }
        g_packages = grown;
        g_package_cap = next;
    }
    for (size_t i = 0; i < parsed->package_count; i++)
    {
        wb_package_t *p = &parsed->packages[i];
        p->id = g_next_package_id++;
        p->source_id = source_id;
        if (!set_pstr(&p->source_name, source_name, 127))
            set_pstr(&p->source_name, "", 0);
        g_packages[g_package_count++] = *p;
        memset(p, 0, sizeof *p);
    }
    free(parsed->packages);
    parsed->packages = NULL;
    parsed->package_count = 0;
    invalidate_library_cache_locked();
    return 0;
}

static wb_source_t *append_source_slot_locked(char *err, size_t err_sz)
{
    if (g_source_count == g_source_cap)
    {
        size_t next = g_source_cap ? g_source_cap * 2 : 8;
        wb_source_t *grown = realloc(g_sources, next * sizeof *grown);
        if (!grown)
        {
            if (err && err_sz)
                snprintf(err, err_sz, "Out of memory");
            return NULL;
        }
        g_sources = grown;
        g_source_cap = next;
    }
    wb_source_t *slot = &g_sources[g_source_count++];
    memset(slot, 0, sizeof *slot);
    return slot;
}

/* ------------------------------------------------------ init / shutdown -- */

int wb_catalog_init(void)
{
    pthread_mutex_lock(&g_cat_lock);
    g_sources = NULL;
    g_source_count = 0;
    g_source_cap = 0;
    g_packages = NULL;
    g_package_count = 0;
    g_package_cap = 0;
    g_next_source_id = 1;
    g_next_package_id = 1;
    g_accepted_onboarding_rev = 0;
    memset(&g_manifest, 0, sizeof g_manifest);
    invalidate_library_cache_locked();

    char dir[640];
    snprintf(dir, sizeof dir, "%s/sources", wb_data_dir());
    wb_mkdir_p(dir, 0755);

    char meta_path[640];
    sources_meta_path(meta_path, sizeof meta_path);
    size_t len = 0;
    char *raw = wb_read_file_bounded(meta_path, 2u * 1024u * 1024u, &len, NULL, 0);
    if (raw)
    {
        cJSON *root = cJSON_ParseWithLength(raw, len);
        free(raw);
        if (cJSON_IsObject(root))
        {
            const cJSON *nsid = cJSON_GetObjectItemCaseSensitive(root, "nextSourceId");
            if (cJSON_IsNumber(nsid) && nsid->valuedouble >= 1.0)
                g_next_source_id = (int64_t)nsid->valuedouble;
            const cJSON *aor = cJSON_GetObjectItemCaseSensitive(root, "acceptedOnboardingRevision");
            if (cJSON_IsNumber(aor) && aor->valuedouble >= 0.0)
                g_accepted_onboarding_rev = (int)aor->valuedouble;

            const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "sources");
            const cJSON *item = NULL;
            cJSON_ArrayForEach(item, arr)
            {
                if (!cJSON_IsObject(item))
                    continue;
                wb_source_t *s = append_source_slot_locked(NULL, 0);
                if (!s)
                    break;
                const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
                s->id = cJSON_IsNumber(id) ? (int64_t)id->valuedouble : g_next_source_id++;
                if (s->id >= g_next_source_id)
                    g_next_source_id = s->id + 1;

                const cJSON *v = NULL;
                if (cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(item, "name")))) copy_str(s->name, sizeof s->name, v->valuestring);
                if (cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(item, "kind")))) copy_str(s->kind, sizeof s->kind, v->valuestring);
                if (cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(item, "url")))) copy_str(s->url, sizeof s->url, v->valuestring);
                if (cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(item, "managedId")))) copy_str(s->managed_id, sizeof s->managed_id, v->valuestring);
                if (cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(item, "description")))) copy_str(s->description, sizeof s->description, v->valuestring);
                if (cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(item, "status")))) copy_str(s->status, sizeof s->status, v->valuestring);

                s->enabled = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "enabled"));
                s->managed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "managed"));
                const cJSON *del = cJSON_GetObjectItemCaseSensitive(item, "deletable");
                s->deletable = del ? cJSON_IsTrue(del) : !s->managed;
                s->is_new = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "isNew"));
                s->has_catalog = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "hasCatalog"));
                if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(item, "lastRefreshAt")))) s->last_refresh_at = (int64_t)v->valuedouble;
                if (cJSON_IsNumber((v = cJSON_GetObjectItemCaseSensitive(item, "lastRefreshAttemptAt")))) s->last_refresh_attempt_at = (int64_t)v->valuedouble;

                /* Load cached catalog packages if present. */
                char cpath[640];
                source_cache_path(s->id, cpath, sizeof cpath);
                size_t clen = 0;
                char *cjson = wb_read_file_bounded(cpath, WB_CATALOG_MAX_BYTES, &clen, NULL, 0);
                if (cjson)
                {
                    wb_parsed_catalog_t parsed;
                    if (parse_catalog_json(cjson, clen, &parsed, NULL, 0) == 0)
                    {
                        s->package_count = parsed.package_count;
                        s->skipped_count = parsed.skipped_count;
                        s->has_catalog = true;
                        if (!s->name[0] && parsed.name[0])
                            copy_str(s->name, sizeof s->name, parsed.name);
                        append_packages_locked(s->id, s->name, &parsed, NULL, 0);
                    }
                    else
                    {
                        free_parsed_catalog(&parsed);
                        s->has_catalog = false;
                        s->package_count = 0;
                    }
                    free(cjson);
                }
                else
                {
                    s->has_catalog = false;
                    s->package_count = 0;
                }
            }
        }
        cJSON_Delete(root);
    }
    pthread_mutex_unlock(&g_cat_lock);
    return 0;
}

void wb_catalog_shutdown(void)
{
    pthread_mutex_lock(&g_cat_lock);
    for (size_t i = 0; i < g_package_count; i++)
        free_package_fields(&g_packages[i]);
    free(g_packages);
    g_packages = NULL;
    g_package_count = 0;
    g_package_cap = 0;
    free(g_sources);
    g_sources = NULL;
    g_source_count = 0;
    g_source_cap = 0;
    free_manifest(&g_manifest);
    invalidate_library_cache_locked();
    pthread_mutex_unlock(&g_cat_lock);
}

/* ----------------------------------------------------------- sources API -- */

cJSON *wb_catalog_sources_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return NULL;
    }
    pthread_mutex_lock(&g_cat_lock);
    for (size_t i = 0; i < g_source_count; i++)
    {
        const wb_source_t *s = &g_sources[i];
        cJSON *o = cJSON_CreateObject();
        if (!o)
            continue;
        cJSON_AddNumberToObject(o, "id", (double)s->id);
        cJSON_AddStringToObject(o, "name", s->name);
        cJSON_AddStringToObject(o, "kind", s->kind);
        cJSON_AddStringToObject(o, "url", s->url);
        cJSON_AddBoolToObject(o, "enabled", s->enabled);
        cJSON_AddBoolToObject(o, "managed", s->managed);
        cJSON_AddBoolToObject(o, "deletable", s->deletable);
        cJSON_AddBoolToObject(o, "isNew", s->is_new);
        cJSON_AddBoolToObject(o, "hasCatalog", s->has_catalog);
        cJSON_AddStringToObject(o, "managedId", s->managed_id);
        cJSON_AddStringToObject(o, "description", s->description);
        cJSON_AddNumberToObject(o, "lastRefreshAt", (double)s->last_refresh_at);
        cJSON_AddNumberToObject(o, "lastRefreshAttemptAt", (double)s->last_refresh_attempt_at);
        cJSON_AddNumberToObject(o, "packageCount", (double)s->package_count);
        cJSON_AddNumberToObject(o, "skippedCount", (double)s->skipped_count);
        cJSON_AddStringToObject(o, "status", s->status);
        cJSON_AddItemToArray(arr, o);
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_AddItemToObject(root, "sources", arr);
    return root;
}

static int import_catalog_internal(const char *raw_json, size_t raw_len, const char *kind,
                                   const char *url, char *err, size_t err_sz)
{
    wb_parsed_catalog_t parsed;
    if (parse_catalog_json(raw_json, raw_len, &parsed, err, err_sz) != 0)
        return -1;

    pthread_mutex_lock(&g_cat_lock);
    wb_source_t *s = append_source_slot_locked(err, err_sz);
    if (!s)
    {
        pthread_mutex_unlock(&g_cat_lock);
        free_parsed_catalog(&parsed);
        return -1;
    }
    int64_t now = wb_now_sec();
    s->id = g_next_source_id++;
    copy_str(s->kind, sizeof s->kind, kind ? kind : "upload");
    if (url)
        copy_str(s->url, sizeof s->url, url);
    if (parsed.name[0])
        copy_str(s->name, sizeof s->name, parsed.name);
    else
        snprintf(s->name, sizeof s->name, "%s source %lld",
                 strcmp(s->kind, "url") == 0 ? "URL" : "Uploaded", (long long)s->id);
    s->enabled = true;
    s->managed = false;
    s->deletable = true;
    s->is_new = false;
    s->has_catalog = true;
    s->last_refresh_at = now;
    s->last_refresh_attempt_at = now;
    s->package_count = parsed.package_count;
    s->skipped_count = parsed.skipped_count;
    snprintf(s->status, sizeof s->status, "Loaded %zu package%s",
             parsed.package_count, parsed.package_count == 1 ? "" : "s");

    char cpath[640];
    source_cache_path(s->id, cpath, sizeof cpath);
    wb_write_file_atomic(cpath, raw_json, raw_len, NULL, 0);

    if (append_packages_locked(s->id, s->name, &parsed, err, err_sz) != 0)
    {
        g_source_count--;
        pthread_mutex_unlock(&g_cat_lock);
        free_parsed_catalog(&parsed);
        return -1;
    }
    save_sources_meta_locked(NULL, 0);
    wb_log("info", "catalog", "Added source #%lld (%s): %zu packages",
           (long long)s->id, s->name, s->package_count);
    pthread_mutex_unlock(&g_cat_lock);
    return 0;
}

int wb_catalog_add_url(const char *url, char *err, size_t err_sz)
{
    if (!url_is_http(url))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Source URL must start with http:// or https://");
        return -1;
    }
    size_t len = 0;
    char *body = wb_http_get_text(url, WB_CATALOG_MAX_BYTES, &len, err, err_sz);
    if (!body)
        return -1;
    int rc = import_catalog_internal(body, len, "url", url, err, err_sz);
    free(body);
    return rc;
}

int wb_catalog_upload_json(const char *raw_json, size_t raw_len, char *err, size_t err_sz)
{
    return import_catalog_internal(raw_json, raw_len, "upload", NULL, err, err_sz);
}

int wb_catalog_delete_source(int64_t source_id, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_cat_lock);
    size_t idx = g_source_count;
    for (size_t i = 0; i < g_source_count; i++)
    {
        if (g_sources[i].id == source_id)
        {
            idx = i;
            break;
        }
    }
    if (idx == g_source_count)
    {
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "Source not found");
        return -1;
    }
    if (!g_sources[idx].deletable)
    {
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "Managed source cannot be deleted");
        return -1;
    }
    remove_packages_for_source_locked(source_id);
    char cpath[640];
    source_cache_path(source_id, cpath, sizeof cpath);
    unlink(cpath);
    for (size_t i = idx + 1; i < g_source_count; i++)
        g_sources[i - 1] = g_sources[i];
    g_source_count--;
    save_sources_meta_locked(NULL, 0);
    pthread_mutex_unlock(&g_cat_lock);
    return 0;
}

int wb_catalog_refresh_source(int64_t source_id, char *err, size_t err_sz)
{
    char url[1024] = {0};
    pthread_mutex_lock(&g_cat_lock);
    wb_source_t *s = find_source_by_id_locked(source_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "Source not found");
        return -1;
    }
    if (!s->url[0])
    {
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "Uploaded sources cannot be refreshed from URL");
        return -1;
    }
    copy_str(url, sizeof url, s->url);
    s->last_refresh_attempt_at = wb_now_sec();
    pthread_mutex_unlock(&g_cat_lock);

    size_t len = 0;
    char fetch_err[256] = {0};
    char *body = wb_http_get_text(url, WB_CATALOG_MAX_BYTES, &len, fetch_err, sizeof fetch_err);
    if (!body)
    {
        pthread_mutex_lock(&g_cat_lock);
        s = find_source_by_id_locked(source_id);
        if (s)
        {
            snprintf(s->status, sizeof s->status, "Refresh failed: %s", fetch_err);
            save_sources_meta_locked(NULL, 0);
        }
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "%s", fetch_err);
        return -1;
    }

    wb_parsed_catalog_t parsed;
    if (parse_catalog_json(body, len, &parsed, fetch_err, sizeof fetch_err) != 0)
    {
        free(body);
        pthread_mutex_lock(&g_cat_lock);
        s = find_source_by_id_locked(source_id);
        if (s)
        {
            snprintf(s->status, sizeof s->status, "Parse failed: %s", fetch_err);
            save_sources_meta_locked(NULL, 0);
        }
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "%s", fetch_err);
        return -1;
    }

    pthread_mutex_lock(&g_cat_lock);
    s = find_source_by_id_locked(source_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_cat_lock);
        free(body);
        free_parsed_catalog(&parsed);
        if (err && err_sz)
            snprintf(err, err_sz, "Source was removed");
        return -1;
    }
    remove_packages_for_source_locked(source_id);
    if (!s->managed && parsed.name[0])
        copy_str(s->name, sizeof s->name, parsed.name);
    s->has_catalog = true;
    s->last_refresh_at = wb_now_sec();
    s->package_count = parsed.package_count;
    s->skipped_count = parsed.skipped_count;
    snprintf(s->status, sizeof s->status, "Loaded %zu package%s",
             parsed.package_count, parsed.package_count == 1 ? "" : "s");

    char cpath[640];
    source_cache_path(s->id, cpath, sizeof cpath);
    wb_write_file_atomic(cpath, body, len, NULL, 0);
    free(body);

    if (append_packages_locked(s->id, s->name, &parsed, err, err_sz) != 0)
    {
        pthread_mutex_unlock(&g_cat_lock);
        free_parsed_catalog(&parsed);
        return -1;
    }
    save_sources_meta_locked(NULL, 0);
    wb_log("info", "catalog", "Refreshed source #%lld (%s): %zu packages",
           (long long)s->id, s->name, s->package_count);
    pthread_mutex_unlock(&g_cat_lock);
    return 0;
}

int wb_catalog_set_enabled(int64_t source_id, bool enabled, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_cat_lock);
    wb_source_t *s = find_source_by_id_locked(source_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_cat_lock);
        if (err && err_sz)
            snprintf(err, err_sz, "Source not found");
        return -1;
    }
    s->enabled = enabled;
    invalidate_library_cache_locked();
    save_sources_meta_locked(NULL, 0);
    pthread_mutex_unlock(&g_cat_lock);
    return 0;
}

/* --------------------------------------------------- default sources API -- */

static int parse_manifest_json(const char *json, size_t len, wb_manifest_t *out, char *err, size_t err_sz)
{
    memset(out, 0, sizeof *out);
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        if (err && err_sz)
            snprintf(err, err_sz, "Default sources manifest must be a JSON object");
        return -1;
    }
    const cJSON *sv = cJSON_GetObjectItemCaseSensitive(root, "schemaVersion");
    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(root, "revision");
    const cJSON *orev = cJSON_GetObjectItemCaseSensitive(root, "onboardingRevision");
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "sources");
    if (!cJSON_IsArray(arr))
    {
        cJSON_Delete(root);
        if (err && err_sz)
            snprintf(err, err_sz, "Default sources manifest missing sources array");
        return -1;
    }
    out->schema_version = cJSON_IsNumber(sv) ? (int)sv->valuedouble : 1;
    out->revision = cJSON_IsNumber(rev) ? (int)rev->valuedouble : 1;
    out->onboarding_revision = cJSON_IsNumber(orev) ? (int)orev->valuedouble : out->revision;

    size_t cap = 0;
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, arr)
    {
        if (!cJSON_IsObject(item))
            continue;
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
        const cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
        const cJSON *url = cJSON_GetObjectItemCaseSensitive(item, "url");
        if (!cJSON_IsString(id) || !managed_id_valid(id->valuestring) ||
            !cJSON_IsString(url) || !url_is_http(url->valuestring))
            continue;
        if (out->source_count == cap)
        {
            size_t next = cap ? cap * 2 : 8;
            wb_default_source_def_t *grown = realloc(out->sources, next * sizeof *grown);
            if (!grown)
            {
                free_manifest(out);
                cJSON_Delete(root);
                if (err && err_sz)
                    snprintf(err, err_sz, "Out of memory");
                return -1;
            }
            out->sources = grown;
            cap = next;
        }
        wb_default_source_def_t *d = &out->sources[out->source_count++];
        memset(d, 0, sizeof *d);
        copy_str(d->id, sizeof d->id, id->valuestring);
        copy_str(d->name, sizeof d->name,
                 (cJSON_IsString(name) && name->valuestring && name->valuestring[0])
                     ? name->valuestring
                     : id->valuestring);
        const cJSON *desc = cJSON_GetObjectItemCaseSensitive(item, "description");
        if (cJSON_IsString(desc) && desc->valuestring)
            copy_str(d->description, sizeof d->description, desc->valuestring);
        copy_str(d->url, sizeof d->url, url->valuestring);
        const cJSON *de = cJSON_GetObjectItemCaseSensitive(item, "defaultEnabled");
        d->default_enabled = cJSON_IsTrue(de);
    }
    cJSON_Delete(root);
    out->loaded = true;
    return 0;
}

static void reconcile_manifest_locked(void)
{
    bool changed = false;
    for (size_t i = 0; i < g_manifest.source_count; i++)
    {
        const wb_default_source_def_t *def = &g_manifest.sources[i];
        wb_source_t *s = find_source_by_managed_id_locked(def->id);
        if (s)
        {
            if (strcmp(s->name, def->name) != 0 ||
                strcmp(s->description, def->description) != 0 ||
                strcmp(s->url, def->url) != 0)
            {
                copy_str(s->name, sizeof s->name, def->name);
                copy_str(s->description, sizeof s->description, def->description);
                copy_str(s->url, sizeof s->url, def->url);
                changed = true;
            }
            continue;
        }
        wb_source_t *by_url = find_source_by_url_locked(def->url);
        if (by_url && !by_url->managed)
        {
            by_url->managed = true;
            by_url->deletable = false;
            copy_str(by_url->managed_id, sizeof by_url->managed_id, def->id);
            copy_str(by_url->name, sizeof by_url->name, def->name);
            copy_str(by_url->description, sizeof by_url->description, def->description);
            changed = true;
            continue;
        }
        wb_source_t *ns = append_source_slot_locked(NULL, 0);
        if (!ns)
            break;
        ns->id = g_next_source_id++;
        copy_str(ns->name, sizeof ns->name, def->name);
        copy_str(ns->kind, sizeof ns->kind, "url");
        copy_str(ns->url, sizeof ns->url, def->url);
        copy_str(ns->managed_id, sizeof ns->managed_id, def->id);
        copy_str(ns->description, sizeof ns->description, def->description);
        ns->enabled = def->default_enabled;
        ns->managed = true;
        ns->deletable = false;
        ns->is_new = g_accepted_onboarding_rev >= g_manifest.onboarding_revision;
        ns->has_catalog = false;
        copy_str(ns->status, sizeof ns->status, "Not refreshed yet");
        changed = true;
    }
    if (changed)
        save_sources_meta_locked(NULL, 0);
}

static void ensure_manifest_loaded(bool force_refresh)
{
    pthread_mutex_lock(&g_cat_lock);
    bool already = g_manifest.loaded;
    pthread_mutex_unlock(&g_cat_lock);
    if (already && !force_refresh)
        return;

    char fetch_err[256] = {0};
    size_t len = 0;
    char *body = wb_http_get_text(manifest_url(), WB_MANIFEST_MAX_BYTES, &len, fetch_err, sizeof fetch_err);
    wb_manifest_t parsed;
    memset(&parsed, 0, sizeof parsed);
    bool got_remote = false;
    if (body)
    {
        if (parse_manifest_json(body, len, &parsed, fetch_err, sizeof fetch_err) == 0)
        {
            got_remote = true;
            copy_str(parsed.status, sizeof parsed.status, "remote");
            char cpath[640];
            manifest_cache_path(cpath, sizeof cpath);
            wb_write_file_atomic(cpath, body, len, NULL, 0);
        }
        free(body);
    }
    if (!got_remote)
    {
        char cpath[640];
        manifest_cache_path(cpath, sizeof cpath);
        char cache_err[256] = {0};
        size_t clen = 0;
        char *cached = wb_read_file_bounded(cpath, WB_MANIFEST_MAX_BYTES, &clen, cache_err, sizeof cache_err);
        if (cached)
        {
            if (parse_manifest_json(cached, clen, &parsed, cache_err, sizeof cache_err) == 0)
            {
                copy_str(parsed.status, sizeof parsed.status, "cached");
                if (fetch_err[0])
                    copy_str(parsed.last_error, sizeof parsed.last_error, fetch_err);
            }
            free(cached);
        }
    }

    pthread_mutex_lock(&g_cat_lock);
    if (parsed.loaded)
    {
        free_manifest(&g_manifest);
        g_manifest = parsed;
        reconcile_manifest_locked();
    }
    else
    {
        if (!g_manifest.loaded)
            copy_str(g_manifest.status, sizeof g_manifest.status, "unavailable");
        if (fetch_err[0])
            copy_str(g_manifest.last_error, sizeof g_manifest.last_error, fetch_err);
    }
    pthread_mutex_unlock(&g_cat_lock);
}

cJSON *wb_catalog_default_sources_json(bool force_refresh, int *out_status, char *err, size_t err_sz)
{
    ensure_manifest_loaded(force_refresh);
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        if (out_status)
            *out_status = 500;
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }

    pthread_mutex_lock(&g_cat_lock);
    bool has_new = false;
    for (size_t i = 0; i < g_source_count; i++)
    {
        if (g_sources[i].managed && g_sources[i].is_new)
        {
            has_new = true;
            break;
        }
    }
    cJSON_AddStringToObject(root, "status", g_manifest.status[0] ? g_manifest.status : "unavailable");
    cJSON_AddBoolToObject(root, "available", g_manifest.loaded);
    cJSON_AddNumberToObject(root, "schemaVersion", g_manifest.loaded ? g_manifest.schema_version : 0);
    cJSON_AddNumberToObject(root, "revision", g_manifest.loaded ? g_manifest.revision : 0);
    cJSON_AddNumberToObject(root, "onboardingRevision", g_manifest.loaded ? g_manifest.onboarding_revision : 0);
    cJSON_AddNumberToObject(root, "acceptedOnboardingRevision", g_accepted_onboarding_rev);
    cJSON_AddBoolToObject(root, "onboardingRequired",
                          g_manifest.loaded && g_accepted_onboarding_rev < g_manifest.onboarding_revision);
    cJSON_AddBoolToObject(root, "hasNew", has_new);
    if (g_manifest.last_error[0])
        cJSON_AddStringToObject(root, "error", g_manifest.last_error);

    if (g_manifest.loaded)
    {
        for (size_t i = 0; i < g_manifest.source_count; i++)
        {
            const wb_default_source_def_t *d = &g_manifest.sources[i];
            const wb_source_t *s = find_source_by_managed_id_locked(d->id);
            cJSON *o = cJSON_CreateObject();
            if (!o)
                continue;
            cJSON_AddStringToObject(o, "id", d->id);
            cJSON_AddStringToObject(o, "name", d->name);
            cJSON_AddStringToObject(o, "description", d->description);
            cJSON_AddStringToObject(o, "url", d->url);
            cJSON_AddBoolToObject(o, "defaultEnabled", d->default_enabled);
            cJSON_AddBoolToObject(o, "configured", s != NULL);
            cJSON_AddNumberToObject(o, "sourceId", s ? (double)s->id : 0.0);
            cJSON_AddBoolToObject(o, "enabled", s && s->enabled);
            cJSON_AddBoolToObject(o, "isNew", s && s->is_new);
            cJSON_AddBoolToObject(o, "hasCatalog", s && s->has_catalog);
            cJSON_AddNumberToObject(o, "packageCount", s ? (double)s->package_count : 0.0);
            cJSON_AddItemToArray(arr, o);
        }
    }
    pthread_mutex_unlock(&g_cat_lock);
    cJSON_AddItemToObject(root, "sources", arr);
    if (out_status)
        *out_status = 200;
    return root;
}

static bool json_array_contains_str(const cJSON *arr, const char *val)
{
    if (!cJSON_IsArray(arr) || !val)
        return false;
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr)
    {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, val) == 0)
            return true;
    }
    return false;
}

cJSON *wb_catalog_apply_default_sources(int64_t revision, const cJSON *selected_ids,
                                        int *out_status, char *err, size_t err_sz)
{
    ensure_manifest_loaded(false);

    int64_t to_refresh[64];
    char to_refresh_name[64][128];
    char to_refresh_id[64][64];
    size_t refresh_count = 0;

    pthread_mutex_lock(&g_cat_lock);
    if (revision > g_accepted_onboarding_rev)
        g_accepted_onboarding_rev = (int)revision;
    if (g_manifest.loaded && g_manifest.onboarding_revision > g_accepted_onboarding_rev)
        g_accepted_onboarding_rev = g_manifest.onboarding_revision;

    for (size_t i = 0; i < g_source_count; i++)
    {
        wb_source_t *s = &g_sources[i];
        if (!s->managed)
            continue;
        bool want = json_array_contains_str(selected_ids, s->managed_id);
        s->enabled = want;
        s->is_new = false;
        if (want && !s->has_catalog && refresh_count < 64)
        {
            to_refresh[refresh_count] = s->id;
            copy_str(to_refresh_name[refresh_count], sizeof to_refresh_name[refresh_count], s->name);
            copy_str(to_refresh_id[refresh_count], sizeof to_refresh_id[refresh_count], s->managed_id);
            refresh_count++;
        }
    }
    invalidate_library_cache_locked();
    save_sources_meta_locked(NULL, 0);
    pthread_mutex_unlock(&g_cat_lock);

    cJSON *failures = cJSON_CreateArray();
    for (size_t i = 0; i < refresh_count; i++)
    {
        char rerr[256] = {0};
        if (wb_catalog_refresh_source(to_refresh[i], rerr, sizeof rerr) != 0)
        {
            cJSON *f = cJSON_CreateObject();
            if (f)
            {
                cJSON_AddStringToObject(f, "id", to_refresh_id[i]);
                cJSON_AddStringToObject(f, "name", to_refresh_name[i]);
                cJSON_AddStringToObject(f, "error", rerr[0] ? rerr : "Refresh failed");
                cJSON_AddItemToArray(failures, f);
            }
        }
    }

    cJSON *resp = wb_catalog_sources_json();
    if (!resp)
    {
        cJSON_Delete(failures);
        if (out_status)
            *out_status = 500;
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddItemToObject(resp, "failures", failures);
    if (out_status)
        *out_status = 200;
    return resp;
}

void wb_catalog_mark_default_sources_seen(void)
{
    pthread_mutex_lock(&g_cat_lock);
    bool changed = false;
    if (g_manifest.loaded && g_manifest.onboarding_revision > g_accepted_onboarding_rev)
    {
        g_accepted_onboarding_rev = g_manifest.onboarding_revision;
        changed = true;
    }
    for (size_t i = 0; i < g_source_count; i++)
    {
        if (g_sources[i].is_new)
        {
            g_sources[i].is_new = false;
            changed = true;
        }
    }
    if (changed)
        save_sources_meta_locked(NULL, 0);
    pthread_mutex_unlock(&g_cat_lock);
}

/* ----------------------------------------------------------- library API -- */

char *wb_catalog_library_json_str(size_t *out_len)
{
    if (out_len)
        *out_len = 0;
    pthread_mutex_lock(&g_cat_lock);
    if (g_library_dirty || !g_library_cache)
    {
        cJSON *root = cJSON_CreateObject();
        cJSON *arr = cJSON_CreateArray();
        if (root && arr)
        {
            for (size_t i = 0; i < g_package_count; i++)
            {
                const wb_package_t *p = &g_packages[i];
                const wb_source_t *src = find_source_by_id_locked(p->source_id);
                if (!src || !src->enabled)
                    continue;
                cJSON *po = cJSON_CreateObject();
                if (!po)
                    continue;
                cJSON_AddNumberToObject(po, "id", (double)p->id);
                cJSON_AddNumberToObject(po, "sourceId", (double)p->source_id);
                cJSON_AddStringToObject(po, "sourceName", pstr(p->source_name));
                cJSON_AddStringToObject(po, "titleId", pstr(p->title_id));
                cJSON_AddStringToObject(po, "title", pstr(p->title));
                cJSON_AddStringToObject(po, "version", pstr(p->version));
                cJSON_AddStringToObject(po, "posterUrl", pstr(p->poster_url));
                cJSON_AddStringToObject(po, "downloadSource", pstr(p->download_source));
                cJSON_AddStringToObject(po, "description", pstr(p->description));
                cJSON_AddNumberToObject(po, "downloadLinkCount", (double)p->link_count);
                cJSON_AddNumberToObject(po, "sizeBytes", (double)p->size_bytes);
                cJSON *larr = cJSON_CreateArray();
                if (larr)
                {
                    for (size_t j = 0; j < p->link_count; j++)
                    {
                        cJSON *lo = cJSON_CreateObject();
                        if (!lo)
                            continue;
                        cJSON_AddNumberToObject(lo, "index", (double)j);
                        cJSON_AddStringToObject(lo, "name", pstr(p->links[j].name));
                        cJSON_AddStringToObject(lo, "url", pstr(p->links[j].url));
                        cJSON_AddItemToArray(larr, lo);
                    }
                    cJSON_AddItemToObject(po, "downloadLinks", larr);
                }
                cJSON_AddItemToArray(arr, po);
            }
            cJSON_AddItemToObject(root, "packages", arr);
            free(g_library_cache);
            g_library_cache = cJSON_PrintUnformatted(root);
            g_library_cache_len = g_library_cache ? strlen(g_library_cache) : 0;
            g_library_dirty = false;
        }
        cJSON_Delete(root);
    }
    char *copy = NULL;
    if (g_library_cache)
    {
        copy = malloc(g_library_cache_len + 1);
        if (copy)
        {
            memcpy(copy, g_library_cache, g_library_cache_len + 1);
            if (out_len)
                *out_len = g_library_cache_len;
        }
    }
    pthread_mutex_unlock(&g_cat_lock);
    return copy;
}

bool wb_catalog_find_link(int64_t package_id, int64_t link_index, wb_package_link_info_t *out)
{
    if (!out || package_id <= 0 || link_index < 0)
        return false;
    memset(out, 0, sizeof *out);
    pthread_mutex_lock(&g_cat_lock);
    for (size_t i = 0; i < g_package_count; i++)
    {
        const wb_package_t *p = &g_packages[i];
        if (p->id != package_id)
            continue;
        if ((size_t)link_index >= p->link_count)
        {
            pthread_mutex_unlock(&g_cat_lock);
            return false;
        }
        out->package_id = p->id;
        out->link_index = link_index;
        out->source_id = p->source_id;
        copy_str(out->title_id, sizeof out->title_id, pstr(p->title_id));
        copy_str(out->title, sizeof out->title, pstr(p->title));
        copy_str(out->version, sizeof out->version, pstr(p->version));
        copy_str(out->source_name, sizeof out->source_name, pstr(p->source_name));
        copy_str(out->link_name, sizeof out->link_name, pstr(p->links[link_index].name));
        copy_str(out->url, sizeof out->url, pstr(p->links[link_index].url));
        out->size_bytes = p->size_bytes;
        pthread_mutex_unlock(&g_cat_lock);
        return true;
    }
    pthread_mutex_unlock(&g_cat_lock);
    return false;
}
