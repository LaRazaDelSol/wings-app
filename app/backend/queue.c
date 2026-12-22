/* Wings native backend - persistent download queue and worker orchestration.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "queue.h"
#include "backend.h"
#include "config.h"
#include "debrid.h"
#include "download.h"
#include "extract.h"
#include "http_client.h"
#include "pkg_install.h"
#include "resolver.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define WB_QUEUE_MAX_JOBS 128
#define WB_QUEUE_MAX_ATTEMPTS 3

typedef enum
{
    WB_JOB_QUEUED = 0,
    WB_JOB_STARTING,
    WB_JOB_DOWNLOADING,
    WB_JOB_MERGING,
    WB_JOB_EXTRACTING,
    WB_JOB_FINALIZING,
    WB_JOB_WAITING_PASSWORD,
    WB_JOB_WAITING_CHOICE,
    WB_JOB_PAUSING,
    WB_JOB_CANCELLING,
    WB_JOB_PAUSED,
    WB_JOB_COMPLETED,
    WB_JOB_FAILED,
    WB_JOB_CANCELLED
} wb_job_status_t;

typedef struct
{
    bool in_use;
    int64_t id;
    int64_t package_id;
    int64_t link_index;
    char link_name[256];
    char title[256];
    char title_id[32];
    char version[64];
    char source_name[128];
    char file_name[256];

    char url[2048];
    char source_url[2048];
    char cookie[4096];
    char referer[2048];
    char user_agent[512];
    int debrid_service; /* WB_QUEUE_DEBRID_NONE or wb_debrid_service_t */

    wb_job_status_t status;
    char detail[256];
    char error[256];
    char destination_path[512];
    char content_kind[32];
    char archive_format[16];
    char archive_mode[32];
    char archive_password[128];
    bool archive_password_required;
    bool stream_mode;
    bool download_complete;

    int64_t size_bytes;
    int64_t bytes_done;
    int64_t speed_bps;
    int64_t eta_seconds;
    double progress;

    char phase[32];
    double phase_progress;
    int64_t phase_bytes_done;
    int64_t phase_total_bytes;
    int64_t phase_speed_bps;

    int64_t extracted_bytes_done;
    int64_t extracted_total_bytes;
    int64_t current_entry_bytes_done;
    int64_t current_entry_size;
    char current_entry[256];

    int attempts;
    int max_attempts;
    bool supports_resume;
    bool resumed;

    int64_t created_at;
    int64_t started_at;
    int64_t updated_at;
    int64_t finished_at;

    bool pause_requested;
    bool cancel_requested;
} wb_job_t;

static pthread_mutex_t g_q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_cond = PTHREAD_COND_INITIALIZER;
static wb_job_t *g_jobs = NULL;
static int64_t g_next_job_id = 1;
static bool g_q_running = false;
static bool g_q_stop = false;
static pthread_t g_q_thread;

static void copy_str(char *dst, size_t sz, const char *src)
{
    if (!dst || sz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, sz, "%s", src);
}

static void set_err(char *err, size_t err_sz, const char *msg)
{
    if (err && err_sz > 0)
        snprintf(err, err_sz, "%s", msg ? msg : "");
}

static const char *status_to_str(wb_job_status_t st)
{
    switch (st)
    {
    case WB_JOB_QUEUED:           return "queued";
    case WB_JOB_STARTING:         return "starting";
    case WB_JOB_DOWNLOADING:      return "downloading";
    case WB_JOB_MERGING:          return "merging";
    case WB_JOB_EXTRACTING:       return "extracting";
    case WB_JOB_FINALIZING:       return "finalizing";
    case WB_JOB_WAITING_PASSWORD: return "waiting-password";
    case WB_JOB_WAITING_CHOICE:   return "waiting-choice";
    case WB_JOB_PAUSING:          return "pausing";
    case WB_JOB_CANCELLING:       return "cancelling";
    case WB_JOB_PAUSED:           return "paused";
    case WB_JOB_COMPLETED:        return "completed";
    case WB_JOB_FAILED:           return "failed";
    case WB_JOB_CANCELLED:        return "cancelled";
    default:                      return "queued";
    }
}

static wb_job_status_t status_from_str(const char *s)
{
    if (!s)
        return WB_JOB_PAUSED;
    if (strcmp(s, "queued") == 0)           return WB_JOB_QUEUED;
    if (strcmp(s, "completed") == 0)        return WB_JOB_COMPLETED;
    if (strcmp(s, "failed") == 0)           return WB_JOB_FAILED;
    if (strcmp(s, "cancelled") == 0)        return WB_JOB_CANCELLED;
    if (strcmp(s, "waiting-password") == 0) return WB_JOB_WAITING_PASSWORD;
    if (strcmp(s, "waiting-choice") == 0)   return WB_JOB_WAITING_CHOICE;
    return WB_JOB_PAUSED;
}

static void sanitize_filename(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz < 2)
        return;
    if (!in || !*in)
    {
        snprintf(out, out_sz, "download.bin");
        return;
    }
    size_t w = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && w + 1 < out_sz; p++)
    {
        unsigned char c = *p;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|' || c < 0x20)
        {
            out[w++] = '_';
        }
        else
        {
            out[w++] = (char)c;
        }
    }
    while (w > 0 && (out[w - 1] == ' ' || out[w - 1] == '.'))
        w--;
    out[w] = '\0';
    if (w == 0 || strcmp(out, ".") == 0 || strcmp(out, "..") == 0)
        snprintf(out, out_sz, "download.bin");
}

static void detect_content_kind(wb_job_t *j)
{
    wb_archive_format_t fmt = wb_archive_detect_format(j->file_name);
    if (fmt != WB_ARCH_FMT_NONE)
    {
        copy_str(j->content_kind, sizeof j->content_kind, "archive");
        copy_str(j->archive_format, sizeof j->archive_format, wb_archive_format_name(fmt));
        copy_str(j->archive_mode, sizeof j->archive_mode, "extract");
        return;
    }
    size_t n = strlen(j->file_name);
    if ((n > 4 && strcasecmp(j->file_name + n - 4, ".pkg") == 0) ||
        (n > 5 && strcasecmp(j->file_name + n - 5, ".fpkg") == 0) ||
        (n > 6 && strcasecmp(j->file_name + n - 6, ".ffpkg") == 0))
    {
        copy_str(j->content_kind, sizeof j->content_kind, "pkg");
    }
    else
    {
        copy_str(j->content_kind, sizeof j->content_kind, "file");
    }
    j->archive_format[0] = '\0';
    j->archive_mode[0] = '\0';
}

static wb_job_t *find_job_locked(int64_t id)
{
    if (!g_jobs || id <= 0)
        return NULL;
    for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
    {
        if (g_jobs[i].in_use && g_jobs[i].id == id)
            return &g_jobs[i];
    }
    return NULL;
}

static cJSON *job_to_json_locked(const wb_job_t *j)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    cJSON_AddNumberToObject(o, "id", (double)j->id);
    cJSON_AddNumberToObject(o, "packageId", (double)j->package_id);
    cJSON_AddNumberToObject(o, "downloadLinkIndex", (double)j->link_index);
    cJSON_AddStringToObject(o, "downloadLinkName", j->link_name);
    cJSON_AddStringToObject(o, "title", j->title);
    cJSON_AddStringToObject(o, "titleId", j->title_id);
    cJSON_AddStringToObject(o, "version", j->version);
    cJSON_AddStringToObject(o, "sourceName", j->source_name);
    cJSON_AddStringToObject(o, "fileName", j->file_name);
    cJSON_AddStringToObject(o, "status", status_to_str(j->status));
    cJSON_AddStringToObject(o, "detail", j->detail);
    cJSON_AddStringToObject(o, "error", j->error);
    cJSON_AddStringToObject(o, "destinationPath", j->destination_path);
    cJSON_AddStringToObject(o, "contentKind", j->content_kind);
    cJSON_AddStringToObject(o, "archiveFormat", j->archive_format);
    cJSON_AddStringToObject(o, "archiveMode", j->archive_mode);
    cJSON_AddBoolToObject(o, "streamMode", j->stream_mode);
    cJSON_AddNumberToObject(o, "extractedBytesDone", (double)j->extracted_bytes_done);
    cJSON_AddNumberToObject(o, "extractedTotalBytes", (double)j->extracted_total_bytes);
    cJSON_AddNumberToObject(o, "currentArchiveEntryBytesDone", (double)j->current_entry_bytes_done);
    cJSON_AddStringToObject(o, "currentArchiveEntry", j->current_entry);
    cJSON_AddNumberToObject(o, "currentArchiveEntrySize", (double)j->current_entry_size);
    cJSON_AddBoolToObject(o, "archivePasswordRequired", j->archive_password_required);
    cJSON_AddNumberToObject(o, "sizeBytes", (double)j->size_bytes);
    cJSON_AddNumberToObject(o, "bytesDone", (double)j->bytes_done);
    cJSON_AddNumberToObject(o, "speedBps", (double)j->speed_bps);
    cJSON_AddNumberToObject(o, "etaSeconds", (double)j->eta_seconds);
    cJSON_AddNumberToObject(o, "progress", j->progress);
    cJSON_AddStringToObject(o, "phase", j->phase);
    cJSON_AddNumberToObject(o, "phaseProgress", j->phase_progress);
    cJSON_AddNumberToObject(o, "phaseBytesDone", (double)j->phase_bytes_done);
    cJSON_AddNumberToObject(o, "phaseTotalBytes", (double)j->phase_total_bytes);
    cJSON_AddNumberToObject(o, "phaseSpeedBps", (double)j->phase_speed_bps);
    cJSON_AddNumberToObject(o, "attempts", j->attempts);
    cJSON_AddNumberToObject(o, "maxAttempts", j->max_attempts);
    cJSON_AddBoolToObject(o, "supportsResume", j->supports_resume);
    cJSON_AddBoolToObject(o, "resumed", j->resumed);
    cJSON_AddNumberToObject(o, "createdAt", (double)j->created_at);
    cJSON_AddNumberToObject(o, "startedAt", (double)j->started_at);
    cJSON_AddNumberToObject(o, "updatedAt", (double)j->updated_at);
    cJSON_AddNumberToObject(o, "finishedAt", (double)j->finished_at);
    cJSON_AddItemToObject(o, "archiveCandidates", cJSON_CreateArray());
    return o;
}

static cJSON *build_snapshot_locked(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *summary = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !summary || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(summary);
        cJSON_Delete(arr);
        return NULL;
    }

    int total = 0, queued = 0, starting = 0, downloading = 0, merging = 0;
    int extracting = 0, finalizing = 0, waiting_pw = 0, waiting_ch = 0;
    int pausing = 0, cancelling = 0, paused = 0, completed = 0, failed = 0, cancelled = 0;
    int64_t total_eta = 0;

    if (g_jobs)
    {
        for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
        {
            const wb_job_t *j = &g_jobs[i];
            if (!j->in_use)
                continue;
            total++;
            switch (j->status)
            {
            case WB_JOB_QUEUED:           queued++; break;
            case WB_JOB_STARTING:         starting++; break;
            case WB_JOB_DOWNLOADING:      downloading++; if (j->eta_seconds > 0) total_eta += j->eta_seconds; break;
            case WB_JOB_MERGING:          merging++; break;
            case WB_JOB_EXTRACTING:       extracting++; break;
            case WB_JOB_FINALIZING:       finalizing++; break;
            case WB_JOB_WAITING_PASSWORD: waiting_pw++; break;
            case WB_JOB_WAITING_CHOICE:   waiting_ch++; break;
            case WB_JOB_PAUSING:          pausing++; break;
            case WB_JOB_CANCELLING:       cancelling++; break;
            case WB_JOB_PAUSED:           paused++; break;
            case WB_JOB_COMPLETED:        completed++; break;
            case WB_JOB_FAILED:           failed++; break;
            case WB_JOB_CANCELLED:        cancelled++; break;
            }
            cJSON *jo = job_to_json_locked(j);
            if (jo)
                cJSON_AddItemToArray(arr, jo);
        }
    }

    cJSON_AddNumberToObject(summary, "total", total);
    cJSON_AddNumberToObject(summary, "queued", queued);
    cJSON_AddNumberToObject(summary, "starting", starting);
    cJSON_AddNumberToObject(summary, "downloading", downloading);
    cJSON_AddNumberToObject(summary, "merging", merging);
    cJSON_AddNumberToObject(summary, "extracting", extracting);
    cJSON_AddNumberToObject(summary, "finalizing", finalizing);
    cJSON_AddNumberToObject(summary, "waitingPassword", waiting_pw);
    cJSON_AddNumberToObject(summary, "waitingChoice", waiting_ch);
    cJSON_AddNumberToObject(summary, "pausing", pausing);
    cJSON_AddNumberToObject(summary, "cancelling", cancelling);
    cJSON_AddNumberToObject(summary, "paused", paused);
    cJSON_AddNumberToObject(summary, "completed", completed);
    cJSON_AddNumberToObject(summary, "failed", failed);
    cJSON_AddNumberToObject(summary, "cancelled", cancelled);
    cJSON_AddNumberToObject(summary, "etaSeconds", (double)total_eta);

    cJSON_AddItemToObject(root, "summary", summary);
    cJSON_AddItemToObject(root, "jobs", arr);
    return root;
}

static void queue_save_locked(void)
{
    if (!g_jobs)
        return;
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return;
    }
    cJSON_AddNumberToObject(root, "nextJobId", (double)g_next_job_id);
    for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
    {
        const wb_job_t *j = &g_jobs[i];
        if (!j->in_use)
            continue;
        cJSON *o = job_to_json_locked(j);
        if (!o)
            continue;
        cJSON_AddStringToObject(o, "_url", j->url);
        cJSON_AddStringToObject(o, "_sourceUrl", j->source_url);
        cJSON_AddNumberToObject(o, "_debridService", j->debrid_service);
        cJSON_AddBoolToObject(o, "_downloadComplete", j->download_complete);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "jobs", arr);

    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!txt)
        return;

    char path[512];
    snprintf(path, sizeof path, "%s/queue.json", wb_data_dir());
    char ignore[128];
    wb_write_file_atomic(path, txt, strlen(txt), ignore, sizeof ignore);
    free(txt);
}

static void queue_load_locked(void)
{
    char path[512];
    snprintf(path, sizeof path, "%s/queue.json", wb_data_dir());
    size_t len = 0;
    char ignore[128];
    char *raw = wb_read_file_bounded(path, 4u * 1024u * 1024u, &len, ignore, sizeof ignore);
    if (!raw)
        return;
    cJSON *root = cJSON_ParseWithLength(raw, len);
    free(raw);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return;
    }
    const cJSON *nid = cJSON_GetObjectItemCaseSensitive(root, "nextJobId");
    if (cJSON_IsNumber(nid) && nid->valuedouble >= 1)
        g_next_job_id = (int64_t)nid->valuedouble;

    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "jobs");
    int idx = 0;
    if (cJSON_IsArray(arr))
    {
        const cJSON *item = NULL;
        cJSON_ArrayForEach(item, arr)
        {
            if (idx >= WB_QUEUE_MAX_JOBS || !cJSON_IsObject(item))
                break;
            wb_job_t *j = &g_jobs[idx++];
            memset(j, 0, sizeof *j);
            j->in_use = true;
            j->id = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "id"));
            if (j->id <= 0)
                j->id = g_next_job_id++;
            if (j->id >= g_next_job_id)
                g_next_job_id = j->id + 1;
            j->package_id = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "packageId"));
            j->link_index = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "downloadLinkIndex"));
            copy_str(j->link_name, sizeof j->link_name, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "downloadLinkName")));
            copy_str(j->title, sizeof j->title, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "title")));
            copy_str(j->title_id, sizeof j->title_id, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "titleId")));
            copy_str(j->version, sizeof j->version, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "version")));
            copy_str(j->source_name, sizeof j->source_name, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "sourceName")));
            copy_str(j->file_name, sizeof j->file_name, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "fileName")));
            copy_str(j->url, sizeof j->url, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "_url")));
            copy_str(j->source_url, sizeof j->source_url, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "_sourceUrl")));
            const cJSON *ds = cJSON_GetObjectItemCaseSensitive(item, "_debridService");
            j->debrid_service = cJSON_IsNumber(ds) ? (int)ds->valuedouble : WB_QUEUE_DEBRID_NONE;
            const cJSON *dc = cJSON_GetObjectItemCaseSensitive(item, "_downloadComplete");
            j->download_complete = cJSON_IsBool(dc) && cJSON_IsTrue(dc);
            copy_str(j->destination_path, sizeof j->destination_path, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "destinationPath")));
            copy_str(j->detail, sizeof j->detail, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "detail")));
            copy_str(j->error, sizeof j->error, cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "error")));
            j->size_bytes = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "sizeBytes"));
            j->bytes_done = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "bytesDone"));
            j->progress = cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "progress"));
            j->attempts = (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "attempts"));
            j->max_attempts = (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "maxAttempts"));
            if (j->max_attempts <= 0)
                j->max_attempts = WB_QUEUE_MAX_ATTEMPTS;
            j->created_at = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "createdAt"));
            j->updated_at = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "updatedAt"));
            j->finished_at = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(item, "finishedAt"));
            j->status = status_from_str(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(item, "status")));
            if (j->status == WB_JOB_WAITING_PASSWORD)
                j->archive_password_required = true;
            detect_content_kind(j);
        }
    }
    cJSON_Delete(root);
}

/* ---- Worker callbacks ---- */

typedef struct
{
    int64_t job_id;
    int debrid_service;
    char source_url[2048];
    char cookie[4096];
    char user_agent[512];
    int64_t last_extract_ms;
    int64_t last_extract_bytes;
} wb_worker_ctx_t;

static bool dl_control_cb(void *userdata, bool *out_paused, bool *out_cancelled)
{
    wb_worker_ctx_t *ctx = (wb_worker_ctx_t *)userdata;
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(ctx->job_id);
    bool pause = (!j) || j->pause_requested || g_q_stop;
    bool cancel = (!j) || j->cancel_requested;
    pthread_mutex_unlock(&g_q_lock);
    if (out_paused)
        *out_paused = pause;
    if (out_cancelled)
        *out_cancelled = cancel;
    return pause || cancel;
}

static void dl_progress_cb(const wb_dl_progress_t *p, void *userdata)
{
    wb_worker_ctx_t *ctx = (wb_worker_ctx_t *)userdata;
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(ctx->job_id);
    if (j)
    {
        j->bytes_done = p->bytes_done;
        if (p->total_bytes > 0)
            j->size_bytes = p->total_bytes;
        j->speed_bps = p->speed_bps;
        j->eta_seconds = p->eta_seconds;
        j->supports_resume = p->supports_resume;
        j->resumed = p->resumed;
        j->phase_bytes_done = p->bytes_done;
        j->phase_total_bytes = j->size_bytes;
        j->phase_speed_bps = p->speed_bps;
        if (j->size_bytes > 0)
        {
            double pct = (double)j->bytes_done / (double)j->size_bytes;
            if (pct > 1.0) pct = 1.0;
            j->progress = pct;
            j->phase_progress = pct;
        }
        j->updated_at = wb_now_sec();
    }
    pthread_mutex_unlock(&g_q_lock);
}

static int dl_refresh_cb(void *userdata, char *new_url, size_t new_url_sz,
                         char *new_cookie, size_t new_cookie_sz,
                         char *new_referer, size_t new_referer_sz)
{
    wb_worker_ctx_t *ctx = (wb_worker_ctx_t *)userdata;
    if (!ctx->source_url[0])
        return -1;

    char rerr[256] = {0};
    if (ctx->debrid_service == (int)WB_DEBRID_REAL_DEBRID ||
        ctx->debrid_service == (int)WB_DEBRID_TORBOX)
    {
        wb_debrid_resolved_t res;
        if (wb_debrid_unrestrict_url((wb_debrid_service_t)ctx->debrid_service,
                                     ctx->source_url, &res, rerr, sizeof rerr) == 0 &&
            res.url[0])
        {
            copy_str(new_url, new_url_sz, res.url);
            pthread_mutex_lock(&g_q_lock);
            wb_job_t *j = find_job_locked(ctx->job_id);
            if (j)
                copy_str(j->url, sizeof j->url, res.url);
            pthread_mutex_unlock(&g_q_lock);
            wb_log("info", "queue", "Job %lld refreshed debrid URL", (long long)ctx->job_id);
            return 0;
        }
        return -1;
    }

    if (wb_resolver_is_supported_url(ctx->source_url))
    {
        wb_resolved_link_t res;
        if (wb_resolver_resolve_url(ctx->source_url, ctx->cookie, ctx->user_agent,
                                    &res, rerr, sizeof rerr) == 0 &&
            res.download_url[0])
        {
            copy_str(new_url, new_url_sz, res.download_url);
            if (new_cookie && new_cookie_sz > 0)
                copy_str(new_cookie, new_cookie_sz, res.cookie);
            if (new_referer && new_referer_sz > 0)
                copy_str(new_referer, new_referer_sz, res.referer);
            pthread_mutex_lock(&g_q_lock);
            wb_job_t *j = find_job_locked(ctx->job_id);
            if (j)
            {
                copy_str(j->url, sizeof j->url, res.download_url);
                if (res.cookie[0])
                    copy_str(j->cookie, sizeof j->cookie, res.cookie);
                if (res.referer[0])
                    copy_str(j->referer, sizeof j->referer, res.referer);
            }
            pthread_mutex_unlock(&g_q_lock);
            wb_log("info", "queue", "Job %lld refreshed %s URL", (long long)ctx->job_id, res.provider_name);
            return 0;
        }
    }
    return -1;
}

static bool extract_cancel_cb(void *userdata)
{
    wb_worker_ctx_t *ctx = (wb_worker_ctx_t *)userdata;
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(ctx->job_id);
    bool stop = (!j) || j->cancel_requested || g_q_stop;
    pthread_mutex_unlock(&g_q_lock);
    return stop;
}

static void extract_progress_cb(const wb_archive_progress_t *p, void *userdata)
{
    wb_worker_ctx_t *ctx = (wb_worker_ctx_t *)userdata;
    int64_t now = wb_mono_ms();
    int64_t speed = 0;
    if (ctx->last_extract_ms > 0 && now > ctx->last_extract_ms)
    {
        int64_t db = p->extracted_bytes_done - ctx->last_extract_bytes;
        if (db > 0)
            speed = (db * 1000) / (now - ctx->last_extract_ms);
    }
    ctx->last_extract_ms = now;
    ctx->last_extract_bytes = p->extracted_bytes_done;

    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(ctx->job_id);
    if (j)
    {
        j->extracted_bytes_done = p->extracted_bytes_done;
        j->extracted_total_bytes = p->extracted_total_bytes;
        j->current_entry_bytes_done = p->current_entry_bytes_done;
        j->current_entry_size = p->current_entry_size;
        copy_str(j->current_entry, sizeof j->current_entry, p->current_entry);
        j->phase_bytes_done = p->extracted_bytes_done;
        j->phase_total_bytes = p->extracted_total_bytes;
        j->phase_speed_bps = speed;
        j->speed_bps = speed;
        if (p->extracted_total_bytes > 0)
        {
            double pct = (double)p->extracted_bytes_done / (double)p->extracted_total_bytes;
            if (pct > 1.0) pct = 1.0;
            j->phase_progress = pct;
            j->progress = pct;
        }
        j->updated_at = wb_now_sec();
    }
    pthread_mutex_unlock(&g_q_lock);
}

/* ---- Worker loop ---- */

static void run_job(int64_t job_id)
{
    wb_settings_snapshot_t cfg;
    wb_config_snapshot(&cfg);

    wb_worker_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.job_id = job_id;

    char url[2048], dest[512], cookie[4096], referer[2048], ua[512], pw[128];
    int64_t expected_size = 0;
    bool already_downloaded = false;

    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(job_id);
    if (!j || j->status != WB_JOB_QUEUED)
    {
        pthread_mutex_unlock(&g_q_lock);
        return;
    }
    j->status = WB_JOB_STARTING;
    j->attempts++;
    j->error[0] = '\0';
    j->pause_requested = false;
    j->cancel_requested = false;
    if (j->started_at == 0)
        j->started_at = wb_now_sec();
    j->updated_at = wb_now_sec();
    copy_str(j->detail, sizeof j->detail, "Starting...");

    copy_str(url, sizeof url, j->url);
    copy_str(dest, sizeof dest, j->destination_path);
    copy_str(cookie, sizeof cookie, j->cookie);
    copy_str(referer, sizeof referer, j->referer);
    copy_str(ua, sizeof ua, j->user_agent);
    copy_str(pw, sizeof pw, j->archive_password);
    expected_size = j->size_bytes;
    already_downloaded = j->download_complete;
    ctx.debrid_service = j->debrid_service;
    copy_str(ctx.source_url, sizeof ctx.source_url, j->source_url);
    copy_str(ctx.cookie, sizeof ctx.cookie, j->cookie);
    copy_str(ctx.user_agent, sizeof ctx.user_agent, j->user_agent);
    pthread_mutex_unlock(&g_q_lock);

    /* Step 1: Download if not already downloaded on disk. */
    if (!already_downloaded)
    {
        /* Resolve dynamic hoster URL just-in-time if queued directly from a supported hoster. */
        if (ctx.debrid_service == WB_QUEUE_DEBRID_NONE && wb_resolver_is_supported_url(url))
        {
            wb_resolved_link_t res;
            char rerr[256] = {0};
            if (wb_resolver_resolve_url(url, cookie, ua, &res, rerr, sizeof rerr) == 0 && res.download_url[0])
            {
                copy_str(url, sizeof url, res.download_url);
                if (res.cookie[0]) copy_str(cookie, sizeof cookie, res.cookie);
                if (res.referer[0]) copy_str(referer, sizeof referer, res.referer);
                if (res.user_agent[0]) copy_str(ua, sizeof ua, res.user_agent);
                pthread_mutex_lock(&g_q_lock);
                j = find_job_locked(job_id);
                if (j)
                {
                    copy_str(j->url, sizeof j->url, url);
                    if (res.filename[0] && (strcmp(j->file_name, "download.bin") == 0 || !j->file_name[0]))
                    {
                        sanitize_filename(res.filename, j->file_name, sizeof j->file_name);
                        snprintf(j->destination_path, sizeof j->destination_path, "%s/%s",
                                 cfg.download_root, j->file_name);
                        copy_str(dest, sizeof dest, j->destination_path);
                        detect_content_kind(j);
                    }
                }
                pthread_mutex_unlock(&g_q_lock);
            }
        }

        /* Try ~1.01x-disk HTTP-to-libarchive streaming extraction for single archives first. */
        if (wb_archive_detect_format(dest) != WB_ARCH_FMT_NONE &&
            !wb_archive_is_multipart_name(dest, NULL))
        {
            pthread_mutex_lock(&g_q_lock);
            j = find_job_locked(job_id);
            if (j)
            {
                j->stream_mode = true;
                j->status = WB_JOB_EXTRACTING;
                j->archive_password_required = false;
                copy_str(j->phase, sizeof j->phase, "extract");
                copy_str(j->detail, sizeof j->detail, "Streaming archive...");
                j->progress = 0.0;
                j->phase_progress = 0.0;
                j->updated_at = wb_now_sec();
                copy_str(pw, sizeof pw, j->archive_password);
            }
            pthread_mutex_unlock(&g_q_lock);

            char extract_dir[512];
            copy_str(extract_dir, sizeof extract_dir, dest);
            char *slash = strrchr(extract_dir, '/');
            if (slash && slash != extract_dir)
                *slash = '\0';
            else
                copy_str(extract_dir, sizeof extract_dir, cfg.download_root);

            wb_archive_stream_req_t sreq;
            memset(&sreq, 0, sizeof sreq);
            sreq.url = url;
            sreq.filename = dest;
            sreq.dest_dir = extract_dir;
            sreq.cookie = cookie[0] ? cookie : NULL;
            sreq.referer = referer[0] ? referer : NULL;
            sreq.user_agent = ua[0] ? ua : NULL;
            sreq.password = pw[0] ? pw : NULL;
            sreq.expected_size = expected_size;
            sreq.collision = WB_COLLISION_OVERWRITE;
            sreq.stage_atomic = true;
            sreq.cancel_cb = extract_cancel_cb;
            sreq.progress_cb = extract_progress_cb;
            sreq.userdata = &ctx;

            wb_archive_extract_out_t sout;
            wb_archive_result_t src = wb_archive_extract_stream(&sreq, &sout);
            if (src == WB_ARCH_OK)
            {
                pthread_mutex_lock(&g_q_lock);
                j = find_job_locked(job_id);
                if (j)
                {
                    if (sout.output_path[0])
                        copy_str(j->destination_path, sizeof j->destination_path, sout.output_path);
                    j->download_complete = true;
                    j->bytes_done = sout.bytes_extracted;
                    if (j->size_bytes <= 0)
                        j->size_bytes = sout.bytes_extracted;
                    j->status = WB_JOB_COMPLETED;
                    j->progress = 1.0;
                    j->phase_progress = 1.0;
                    j->speed_bps = 0;
                    j->phase_speed_bps = 0;
                    copy_str(j->phase, sizeof j->phase, "finalize");
                    copy_str(j->detail, sizeof j->detail, "Stream-extracted");
                    j->finished_at = wb_now_sec();
                    j->updated_at = j->finished_at;
                    queue_save_locked();
                }
                pthread_mutex_unlock(&g_q_lock);
                wb_log("info", "queue", "Job %lld stream-extracted (%lld files)",
                       (long long)job_id, (long long)sout.files_extracted);
                return;
            }
            if (src == WB_ARCH_NEED_PASSWORD)
            {
                pthread_mutex_lock(&g_q_lock);
                j = find_job_locked(job_id);
                if (j)
                {
                    j->status = WB_JOB_WAITING_PASSWORD;
                    j->archive_password_required = true;
                    j->speed_bps = 0;
                    j->phase_speed_bps = 0;
                    copy_str(j->detail, sizeof j->detail, "Archive password required");
                    copy_str(j->error, sizeof j->error, sout.error);
                    j->updated_at = wb_now_sec();
                    queue_save_locked();
                }
                pthread_mutex_unlock(&g_q_lock);
                return;
            }
            if (src == WB_ARCH_CANCELLED)
            {
                pthread_mutex_lock(&g_q_lock);
                j = find_job_locked(job_id);
                if (j)
                {
                    j->status = WB_JOB_CANCELLED;
                    j->speed_bps = 0;
                    j->phase_speed_bps = 0;
                    copy_str(j->detail, sizeof j->detail, "Extraction cancelled");
                    j->finished_at = wb_now_sec();
                    j->updated_at = j->finished_at;
                    queue_save_locked();
                }
                pthread_mutex_unlock(&g_q_lock);
                return;
            }
            pthread_mutex_lock(&g_q_lock);
            j = find_job_locked(job_id);
            if (j)
                j->stream_mode = false;
            pthread_mutex_unlock(&g_q_lock);
            wb_log("info", "queue", "Job %lld falling back to disk download (%s)",
                   (long long)job_id, sout.error[0] ? sout.error : "stream unsupported");
        }

        pthread_mutex_lock(&g_q_lock);
        j = find_job_locked(job_id);
        if (j)
        {
            j->status = WB_JOB_DOWNLOADING;
            copy_str(j->phase, sizeof j->phase, "download");
            copy_str(j->detail, sizeof j->detail, "Downloading");
            j->updated_at = wb_now_sec();
        }
        pthread_mutex_unlock(&g_q_lock);

        wb_dl_request_t dreq;
        memset(&dreq, 0, sizeof dreq);
        dreq.url = url;
        dreq.dest_path = dest;
        dreq.cookie = cookie[0] ? cookie : NULL;
        dreq.referer = referer[0] ? referer : NULL;
        dreq.user_agent = ua[0] ? ua : NULL;
        dreq.connections = cfg.download_connections > 0 ? cfg.download_connections : WINGS_BACKEND_DEFAULT_CONNECTIONS;
        dreq.expected_size = expected_size;
        dreq.control_cb = dl_control_cb;
        dreq.progress_cb = dl_progress_cb;
        dreq.refresh_cb = dl_refresh_cb;
        dreq.userdata = &ctx;

        wb_dl_outcome_t dout;
        wb_dl_result_t drc = wb_download_run(&dreq, &dout);

        pthread_mutex_lock(&g_q_lock);
        j = find_job_locked(job_id);
        if (!j)
        {
            pthread_mutex_unlock(&g_q_lock);
            return;
        }
        j->speed_bps = 0;
        j->phase_speed_bps = 0;
        j->eta_seconds = 0;
        j->updated_at = wb_now_sec();
        if (dout.total_bytes > 0)
            j->size_bytes = dout.total_bytes;
        if (dout.bytes_done > 0)
            j->bytes_done = dout.bytes_done;

        if (drc == WB_DL_PAUSED)
        {
            j->status = WB_JOB_PAUSED;
            copy_str(j->detail, sizeof j->detail, "Paused");
            queue_save_locked();
            pthread_mutex_unlock(&g_q_lock);
            return;
        }
        if (drc == WB_DL_CANCELLED)
        {
            j->status = WB_JOB_CANCELLED;
            copy_str(j->detail, sizeof j->detail, "Cancelled");
            j->finished_at = wb_now_sec();
            queue_save_locked();
            pthread_mutex_unlock(&g_q_lock);
            return;
        }
        if (drc != WB_DL_OK)
        {
            j->status = WB_JOB_FAILED;
            copy_str(j->error, sizeof j->error, dout.error[0] ? dout.error : "Download failed");
            copy_str(j->detail, sizeof j->detail, j->error);
            j->finished_at = wb_now_sec();
            queue_save_locked();
            pthread_mutex_unlock(&g_q_lock);
            wb_log("error", "queue", "Job %lld download failed: %s", (long long)job_id, j->error);
            return;
        }
        j->download_complete = true;
        j->progress = 1.0;
        j->phase_progress = 1.0;
        detect_content_kind(j);
        queue_save_locked();
        pthread_mutex_unlock(&g_q_lock);
    }

    /* Step 2: Extract automatically if the downloaded file is an archive. */
    wb_archive_format_t afmt = wb_archive_detect_format(dest);
    if (afmt != WB_ARCH_FMT_NONE)
    {
        pthread_mutex_lock(&g_q_lock);
        j = find_job_locked(job_id);
        if (j)
        {
            j->status = WB_JOB_EXTRACTING;
            j->archive_password_required = false;
            copy_str(j->phase, sizeof j->phase, "extract");
            copy_str(j->detail, sizeof j->detail, "Extracting archive...");
            j->progress = 0.0;
            j->phase_progress = 0.0;
            j->updated_at = wb_now_sec();
            copy_str(pw, sizeof pw, j->archive_password);
        }
        pthread_mutex_unlock(&g_q_lock);

        char extract_dir[512];
        copy_str(extract_dir, sizeof extract_dir, dest);
        char *slash = strrchr(extract_dir, '/');
        if (slash && slash != extract_dir)
            *slash = '\0';
        else
            copy_str(extract_dir, sizeof extract_dir, cfg.download_root);

        wb_archive_extract_req_t ereq;
        memset(&ereq, 0, sizeof ereq);
        ereq.archive_path = dest;
        ereq.dest_dir = extract_dir;
        ereq.password = pw[0] ? pw : NULL;
        ereq.collision = WB_COLLISION_OVERWRITE;
        ereq.stage_atomic = true;
        ereq.cancel_cb = extract_cancel_cb;
        ereq.progress_cb = extract_progress_cb;
        ereq.userdata = &ctx;

        wb_archive_extract_out_t eout;
        wb_archive_result_t erc = wb_archive_extract(&ereq, &eout);

        pthread_mutex_lock(&g_q_lock);
        j = find_job_locked(job_id);
        if (!j)
        {
            pthread_mutex_unlock(&g_q_lock);
            return;
        }
        j->speed_bps = 0;
        j->phase_speed_bps = 0;
        j->updated_at = wb_now_sec();

        if (erc == WB_ARCH_NEED_PASSWORD)
        {
            j->status = WB_JOB_WAITING_PASSWORD;
            j->archive_password_required = true;
            copy_str(j->detail, sizeof j->detail, "Archive password required");
            copy_str(j->error, sizeof j->error, eout.error);
            queue_save_locked();
            pthread_mutex_unlock(&g_q_lock);
            return;
        }
        if (erc == WB_ARCH_CANCELLED)
        {
            j->status = WB_JOB_CANCELLED;
            copy_str(j->detail, sizeof j->detail, "Extraction cancelled");
            j->finished_at = wb_now_sec();
            queue_save_locked();
            pthread_mutex_unlock(&g_q_lock);
            return;
        }
        if (erc != WB_ARCH_OK)
        {
            j->status = WB_JOB_FAILED;
            copy_str(j->error, sizeof j->error, eout.error[0] ? eout.error : "Extraction failed");
            copy_str(j->detail, sizeof j->detail, j->error);
            j->finished_at = wb_now_sec();
            queue_save_locked();
            pthread_mutex_unlock(&g_q_lock);
            wb_log("error", "queue", "Job %lld extract failed: %s", (long long)job_id, j->error);
            return;
        }

        /* Remove the downloaded archive now that atomic extraction succeeded. */
        unlink(dest);
        if (eout.output_path[0])
            copy_str(j->destination_path, sizeof j->destination_path, eout.output_path);
        j->status = WB_JOB_COMPLETED;
        j->progress = 1.0;
        j->phase_progress = 1.0;
        copy_str(j->phase, sizeof j->phase, "finalize");
        copy_str(j->detail, sizeof j->detail, "Extracted");
        j->finished_at = wb_now_sec();
        queue_save_locked();
        pthread_mutex_unlock(&g_q_lock);
        wb_log("info", "queue", "Job %lld completed (extracted %lld files)",
               (long long)job_id, (long long)eout.files_extracted);
        return;
    }

    /* Plain file / PKG complete. */
    pthread_mutex_lock(&g_q_lock);
    j = find_job_locked(job_id);
    if (j)
    {
        j->status = WB_JOB_COMPLETED;
        j->progress = 1.0;
        j->phase_progress = 1.0;
        copy_str(j->phase, sizeof j->phase, "finalize");
        copy_str(j->detail, sizeof j->detail, "Completed");
        j->finished_at = wb_now_sec();
        j->updated_at = wb_now_sec();
        queue_save_locked();
    }
    pthread_mutex_unlock(&g_q_lock);
    wb_log("info", "queue", "Job %lld completed -> %s", (long long)job_id, dest);
}

static void *queue_worker_main(void *arg)
{
    (void)arg;
    for (;;)
    {
        pthread_mutex_lock(&g_q_lock);
        int64_t next_id = 0;
        while (!g_q_stop)
        {
            for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
            {
                if (g_jobs[i].in_use && g_jobs[i].status == WB_JOB_QUEUED)
                {
                    next_id = g_jobs[i].id;
                    break;
                }
            }
            if (next_id > 0)
                break;
            pthread_cond_wait(&g_q_cond, &g_q_lock);
        }
        bool stopping = g_q_stop;
        pthread_mutex_unlock(&g_q_lock);
        if (stopping)
            break;
        if (next_id > 0)
            run_job(next_id);
    }
    return NULL;
}

/* ---- Public Queue API ---- */

int wb_queue_init(void)
{
    pthread_mutex_lock(&g_q_lock);
    if (g_q_running)
    {
        pthread_mutex_unlock(&g_q_lock);
        return 0;
    }
    g_jobs = (wb_job_t *)calloc(WB_QUEUE_MAX_JOBS, sizeof *g_jobs);
    if (!g_jobs)
    {
        pthread_mutex_unlock(&g_q_lock);
        return -1;
    }
    g_next_job_id = 1;
    g_q_stop = false;
    queue_load_locked();
    if (pthread_create(&g_q_thread, NULL, queue_worker_main, NULL) != 0)
    {
        free(g_jobs);
        g_jobs = NULL;
        pthread_mutex_unlock(&g_q_lock);
        return -1;
    }
    g_q_running = true;
    pthread_mutex_unlock(&g_q_lock);
    return 0;
}

void wb_queue_shutdown(void)
{
    pthread_mutex_lock(&g_q_lock);
    if (!g_q_running)
    {
        pthread_mutex_unlock(&g_q_lock);
        return;
    }
    g_q_stop = true;
    pthread_cond_broadcast(&g_q_cond);
    pthread_mutex_unlock(&g_q_lock);

    pthread_join(g_q_thread, NULL);

    pthread_mutex_lock(&g_q_lock);
    queue_save_locked();
    free(g_jobs);
    g_jobs = NULL;
    g_q_running = false;
    g_q_stop = false;
    pthread_mutex_unlock(&g_q_lock);
}

cJSON *wb_queue_snapshot_json(void)
{
    pthread_mutex_lock(&g_q_lock);
    cJSON *j = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    return j;
}

int wb_queue_enqueue_resolved(const wb_package_link_info_t *pkg,
                              const char *direct_url,
                              const char *filename,
                              const char *cookie,
                              const char *referer,
                              const char *user_agent,
                              int64_t expected_size,
                              int debrid_service,
                              const char *source_url,
                              int64_t *out_job_id,
                              char *err, size_t err_sz)
{
    char norm_url[2048];
    if (!wb_normalize_download_url(direct_url, norm_url, sizeof norm_url))
    {
        set_err(err, err_sz, "Only http:// and https:// download URLs are supported");
        return -1;
    }
    char norm_source[2048];
    if (!source_url || !*source_url || !wb_normalize_download_url(source_url, norm_source, sizeof norm_source))
        copy_str(norm_source, sizeof norm_source, norm_url);

    wb_settings_snapshot_t cfg;
    wb_config_snapshot(&cfg);
    if (!cfg.download_root[0])
        copy_str(cfg.download_root, sizeof cfg.download_root, WINGS_BACKEND_DEFAULT_DOWNLOAD_ROOT);

    char raw_name[256] = {0};
    if (filename && *filename)
        copy_str(raw_name, sizeof raw_name, filename);
    else if (!wb_http_filename_from_headers(NULL, norm_url, raw_name, sizeof raw_name))
        copy_str(raw_name, sizeof raw_name, "download.bin");

    char clean_name[256];
    sanitize_filename(raw_name, clean_name, sizeof clean_name);

    pthread_mutex_lock(&g_q_lock);
    if (!g_jobs)
    {
        pthread_mutex_unlock(&g_q_lock);
        set_err(err, err_sz, "Download queue is not initialized");
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
    {
        if (!g_jobs[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        /* Evict oldest completed/cancelled/failed slot. */
        int64_t oldest_id = INT64_MAX;
        for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
        {
            wb_job_status_t st = g_jobs[i].status;
            if ((st == WB_JOB_COMPLETED || st == WB_JOB_CANCELLED || st == WB_JOB_FAILED) &&
                g_jobs[i].id < oldest_id)
            {
                oldest_id = g_jobs[i].id;
                slot = i;
            }
        }
    }
    if (slot < 0)
    {
        pthread_mutex_unlock(&g_q_lock);
        set_err(err, err_sz, "Download queue is full");
        return -1;
    }

    wb_job_t *j = &g_jobs[slot];
    memset(j, 0, sizeof *j);
    j->in_use = true;
    j->id = g_next_job_id++;
    j->status = WB_JOB_QUEUED;
    j->max_attempts = WB_QUEUE_MAX_ATTEMPTS;
    j->debrid_service = debrid_service;
    j->size_bytes = expected_size > 0 ? expected_size : 0;
    j->created_at = wb_now_sec();
    j->updated_at = j->created_at;
    copy_str(j->phase, sizeof j->phase, "download");
    copy_str(j->detail, sizeof j->detail, "Queued");
    copy_str(j->url, sizeof j->url, norm_url);
    copy_str(j->source_url, sizeof j->source_url, norm_source);
    copy_str(j->file_name, sizeof j->file_name, clean_name);
    if (cookie) copy_str(j->cookie, sizeof j->cookie, cookie);
    if (referer) copy_str(j->referer, sizeof j->referer, referer);
    if (user_agent) copy_str(j->user_agent, sizeof j->user_agent, user_agent);

    if (pkg)
    {
        j->package_id = pkg->package_id;
        j->link_index = pkg->link_index;
        copy_str(j->link_name, sizeof j->link_name, pkg->link_name);
        copy_str(j->title, sizeof j->title, pkg->title[0] ? pkg->title : clean_name);
        copy_str(j->title_id, sizeof j->title_id, pkg->title_id);
        copy_str(j->version, sizeof j->version, pkg->version);
        copy_str(j->source_name, sizeof j->source_name, pkg->source_name);
        if (j->size_bytes == 0 && pkg->size_bytes > 0)
            j->size_bytes = pkg->size_bytes;
    }
    else
    {
        copy_str(j->title, sizeof j->title, clean_name);
    }

    snprintf(j->destination_path, sizeof j->destination_path, "%s/%s", cfg.download_root, j->file_name);
    detect_content_kind(j);
    int64_t jid = j->id;
    queue_save_locked();
    pthread_cond_signal(&g_q_cond);
    pthread_mutex_unlock(&g_q_lock);

    if (out_job_id)
        *out_job_id = jid;
    wb_log("info", "queue", "Queued job %lld (%s)", (long long)jid, clean_name);
    return 0;
}

static cJSON *make_dispatch_reply_kind(const char *kind, bool ok, int64_t job_id, const char *title,
                                       const char *content_id, const char *filename, const char *msg)
{
    cJSON *resp = wb_queue_snapshot_json();
    if (!resp)
        resp = cJSON_CreateObject();
    cJSON *dr = cJSON_CreateObject();
    if (dr)
    {
        cJSON_AddBoolToObject(dr, "ok", ok);
        cJSON_AddStringToObject(dr, "kind", kind);
        cJSON_AddBoolToObject(dr, "accepted", ok);
        cJSON_AddStringToObject(dr, "title", title ? title : "");
        cJSON_AddStringToObject(dr, "message", msg ? msg : (ok ? "Queued download" : "Failed"));
        cJSON_AddStringToObject(dr, "contentId", content_id ? content_id : "");
        cJSON_AddNumberToObject(dr, "jobId", (double)job_id);
        cJSON_AddStringToObject(dr, "fileName", filename ? filename : "");
        if (!ok && msg)
            cJSON_AddStringToObject(dr, "error", msg);
        cJSON_AddItemToObject(resp, "dispatchResult", dr);
    }
    return resp;
}

static cJSON *make_dispatch_reply(bool ok, int64_t job_id, const char *title,
                                  const char *content_id, const char *filename, const char *msg)
{
    return make_dispatch_reply_kind("queued", ok, job_id, title, content_id, filename, msg);
}

static bool name_ends_pkg(const char *s)
{
    size_t n = s ? strlen(s) : 0;
    return n >= 4 && strcasecmp(s + n - 4, ".pkg") == 0;
}

cJSON *wb_queue_enqueue_package(int64_t package_id, int64_t link_index,
                                int *out_status, char *err, size_t err_sz)
{
    wb_package_link_info_t pkg;
    if (!wb_catalog_find_link(package_id, link_index, &pkg))
    {
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Package download link not found");
        return NULL;
    }
    char norm_url[2048];
    if (!wb_normalize_download_url(pkg.url, norm_url, sizeof norm_url))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Only http:// and https:// download URLs are supported");
        return NULL;
    }
    /* Plain .pkg links go to the PS5's own Downloads (same as Pegasus DL); Wings asks for
     * "<Title>.fpkg" via /api/queue/direct when it wants the fast queue + local install. */
    if (wb_pkg_url_is_native_pkg(norm_url) || name_ends_pkg(pkg.link_name))
    {
        char cid[64] = {0};
        char herr[256] = {0};
        int rc = wb_pkg_handoff_url(norm_url, pkg.title, NULL, cid, sizeof cid, herr, sizeof herr);
        if (out_status) *out_status = 200;
        return make_dispatch_reply_kind("native-pkg", rc == 0, 0, pkg.title, cid[0] ? cid : pkg.title_id,
                                        pkg.link_name,
                                        rc == 0 ? "Sent to the PS5 Downloads" : herr);
    }
    int64_t job_id = 0;
    char qerr[256] = {0};
    if (wb_queue_enqueue_resolved(&pkg, norm_url, NULL, NULL, NULL, NULL, pkg.size_bytes,
                                  WB_QUEUE_DEBRID_NONE, norm_url, &job_id, qerr, sizeof qerr) != 0)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, qerr);
        return NULL;
    }
    if (out_status) *out_status = 200;
    return make_dispatch_reply(true, job_id, pkg.title, pkg.title_id, pkg.link_name, "Queued download");
}

cJSON *wb_queue_enqueue_direct(const char *url, const char *filename, const char *content_type,
                               int *out_status, char *err, size_t err_sz)
{
    (void)content_type;
    int64_t job_id = 0;
    char qerr[256] = {0};
    if (wb_queue_enqueue_resolved(NULL, url, filename, NULL, NULL, NULL, 0,
                                  WB_QUEUE_DEBRID_NONE, url, &job_id, qerr, sizeof qerr) != 0)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, qerr);
        return NULL;
    }
    if (out_status) *out_status = 200;
    return make_dispatch_reply(true, job_id, filename && *filename ? filename : url, "", filename ? filename : "", "Queued download");
}

cJSON *wb_queue_pause(int64_t job_id, int *out_status, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(job_id);
    if (!j)
    {
        pthread_mutex_unlock(&g_q_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Job not found");
        return NULL;
    }
    if (j->status == WB_JOB_QUEUED)
    {
        j->status = WB_JOB_PAUSED;
        copy_str(j->detail, sizeof j->detail, "Paused");
    }
    else if (j->status == WB_JOB_STARTING || j->status == WB_JOB_DOWNLOADING)
    {
        j->pause_requested = true;
        j->status = WB_JOB_PAUSING;
        copy_str(j->detail, sizeof j->detail, "Pausing...");
    }
    j->updated_at = wb_now_sec();
    queue_save_locked();
    cJSON *snap = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    if (out_status) *out_status = 200;
    return snap;
}

cJSON *wb_queue_resume(int64_t job_id, int *out_status, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(job_id);
    if (!j)
    {
        pthread_mutex_unlock(&g_q_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Job not found");
        return NULL;
    }
    if (j->status == WB_JOB_PAUSED || j->status == WB_JOB_FAILED || j->status == WB_JOB_CANCELLED)
    {
        j->pause_requested = false;
        j->cancel_requested = false;
        j->error[0] = '\0';
        j->status = WB_JOB_QUEUED;
        copy_str(j->detail, sizeof j->detail, "Queued");
        j->updated_at = wb_now_sec();
        queue_save_locked();
        pthread_cond_signal(&g_q_cond);
    }
    cJSON *snap = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    if (out_status) *out_status = 200;
    return snap;
}

cJSON *wb_queue_cancel(int64_t job_id, int *out_status, char *err, size_t err_sz)
{
    char cleanup_path[512] = {0};
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(job_id);
    if (!j)
    {
        pthread_mutex_unlock(&g_q_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Job not found");
        return NULL;
    }
    if (j->status == WB_JOB_QUEUED || j->status == WB_JOB_PAUSED || j->status == WB_JOB_WAITING_PASSWORD)
    {
        j->status = WB_JOB_CANCELLED;
        j->archive_password_required = false;
        copy_str(j->detail, sizeof j->detail, "Cancelled");
        j->finished_at = wb_now_sec();
        copy_str(cleanup_path, sizeof cleanup_path, j->destination_path);
    }
    else if (j->status == WB_JOB_STARTING || j->status == WB_JOB_DOWNLOADING || j->status == WB_JOB_EXTRACTING)
    {
        j->cancel_requested = true;
        j->status = WB_JOB_CANCELLING;
        copy_str(j->detail, sizeof j->detail, "Cancelling...");
    }
    j->updated_at = wb_now_sec();
    queue_save_locked();
    cJSON *snap = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    if (cleanup_path[0])
        wb_download_cleanup_partial(cleanup_path);
    if (out_status) *out_status = 200;
    return snap;
}

cJSON *wb_queue_retry(int64_t job_id, int *out_status, char *err, size_t err_sz)
{
    return wb_queue_resume(job_id, out_status, err, err_sz);
}

cJSON *wb_queue_clear_finished(void)
{
    pthread_mutex_lock(&g_q_lock);
    if (g_jobs)
    {
        for (int i = 0; i < WB_QUEUE_MAX_JOBS; i++)
        {
            if (!g_jobs[i].in_use)
                continue;
            wb_job_status_t st = g_jobs[i].status;
            if (st == WB_JOB_COMPLETED || st == WB_JOB_FAILED || st == WB_JOB_CANCELLED)
                g_jobs[i].in_use = false;
        }
        queue_save_locked();
    }
    cJSON *snap = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    return snap;
}

cJSON *wb_queue_submit_archive_password(int64_t job_id, const char *password,
                                        int *out_status, char *err, size_t err_sz)
{
    if (!password || !*password)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Archive password is required");
        return NULL;
    }
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(job_id);
    if (!j)
    {
        pthread_mutex_unlock(&g_q_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Job not found");
        return NULL;
    }
    copy_str(j->archive_password, sizeof j->archive_password, password);
    j->archive_password_required = false;
    j->error[0] = '\0';
    j->status = WB_JOB_QUEUED;
    copy_str(j->detail, sizeof j->detail, "Queued for extraction");
    j->updated_at = wb_now_sec();
    queue_save_locked();
    pthread_cond_signal(&g_q_cond);
    cJSON *snap = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    if (out_status) *out_status = 200;
    return snap;
}

cJSON *wb_queue_submit_archive_choice(int64_t job_id, int64_t candidate_index,
                                      int *out_status, char *err, size_t err_sz)
{
    (void)candidate_index;
    pthread_mutex_lock(&g_q_lock);
    wb_job_t *j = find_job_locked(job_id);
    if (!j)
    {
        pthread_mutex_unlock(&g_q_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Job not found");
        return NULL;
    }
    j->status = WB_JOB_QUEUED;
    j->updated_at = wb_now_sec();
    queue_save_locked();
    pthread_cond_signal(&g_q_cond);
    cJSON *snap = build_snapshot_locked();
    pthread_mutex_unlock(&g_q_lock);
    if (out_status) *out_status = 200;
    return snap;
}
