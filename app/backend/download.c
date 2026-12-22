/* Wings native backend - high-throughput multi-core async download engine.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "download.h"
#include "backend.h"
#include "http_client.h"

#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define WB_DL_ACCUM_SIZE (2u * 1024u * 1024u)
#define WB_DL_MIN_MULTI_BYTES (8LL * 1024LL * 1024LL)
#define WB_DL_MIN_STEAL_BYTES (8LL * 1024LL * 1024LL)
#define WB_DL_ALIGN_BYTES (64LL * 1024LL)
#define WB_DL_MAX_CHUNKS 1024
#define WB_DL_STALL_MS 3000
#define WB_DL_CONNECT_TIMEOUT 10L
#define WB_DL_MAX_RETRIES 6
#define WB_DL_PROGRESS_INTERVAL_MS 250
#define WB_DL_STATE_SAVE_INTERVAL_MS 2000
#define WB_DL_URL_REFRESH_COOLDOWN_MS 5000
#define WB_DL_STATE_MAGIC 0x5742444C4D535431ULL
#define WB_DL_DEFAULT_UA "Mozilla/5.0 (PlayStation; PlayStation 5/13.00) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Safari/605.1.15"

/* -------------------------------------------------------- async writer -- */

typedef struct
{
    uint8_t *data;
    size_t len;
    int64_t offset;
} wb_write_slot_t;

typedef struct
{
    int fd;
    pthread_mutex_t lock;
    pthread_cond_t not_empty;
    pthread_cond_t not_full;
    wb_write_slot_t slots[WB_DL_RING_SLOTS];
    size_t head;
    size_t tail;
    size_t count;
    bool eof;
    bool abort_now;
    int err_no;
    char error[256];
    pthread_t thread;
    bool started;
} wb_writer_t;

static int writer_init(wb_writer_t *w, int fd)
{
    memset(w, 0, sizeof *w);
    w->fd = fd;
    pthread_mutex_init(&w->lock, NULL);
    pthread_cond_init(&w->not_empty, NULL);
    pthread_cond_init(&w->not_full, NULL);
    for (size_t i = 0; i < WB_DL_RING_SLOTS; i++)
    {
        w->slots[i].data = malloc(WB_DL_SLOT_SIZE);
        if (!w->slots[i].data)
        {
            for (size_t j = 0; j < i; j++)
                free(w->slots[j].data);
            pthread_cond_destroy(&w->not_full);
            pthread_cond_destroy(&w->not_empty);
            pthread_mutex_destroy(&w->lock);
            return -1;
        }
    }
    return 0;
}

static void *writer_thread_main(void *arg)
{
    wb_writer_t *w = (wb_writer_t *)arg;
    for (;;)
    {
        pthread_mutex_lock(&w->lock);
        while (w->count == 0 && !w->eof && !w->abort_now)
            pthread_cond_wait(&w->not_empty, &w->lock);
        if (w->abort_now || (w->count == 0 && w->eof))
        {
            pthread_mutex_unlock(&w->lock);
            break;
        }
        size_t idx = w->head;
        uint8_t *buf = w->slots[idx].data;
        size_t len = w->slots[idx].len;
        int64_t off = w->slots[idx].offset;
        pthread_mutex_unlock(&w->lock);

        size_t done = 0;
        int write_err = 0;
        while (done < len)
        {
            ssize_t n = pwrite(w->fd, buf + done, len - done, (off_t)(off + (int64_t)done));
            if (n < 0)
            {
                if (errno == EINTR)
                    continue;
                write_err = errno;
                break;
            }
            if (n == 0)
            {
                write_err = EIO;
                break;
            }
            done += (size_t)n;
        }

        pthread_mutex_lock(&w->lock);
        w->head = (w->head + 1) % WB_DL_RING_SLOTS;
        w->count--;
        if (write_err != 0 && w->err_no == 0)
        {
            w->err_no = write_err;
            snprintf(w->error, sizeof w->error, "Disk write failed: %s", strerror(write_err));
            w->abort_now = true;
        }
        pthread_cond_broadcast(&w->not_full);
        pthread_mutex_unlock(&w->lock);
    }
    return NULL;
}

static int writer_start(wb_writer_t *w)
{
    if (pthread_create(&w->thread, NULL, writer_thread_main, w) != 0)
        return -1;
    w->started = true;
    return 0;
}

static int writer_enqueue(wb_writer_t *w, int64_t offset, const uint8_t *data, size_t len)
{
    if (len == 0)
        return 0;
    size_t pos = 0;
    while (pos < len)
    {
        size_t chunk = len - pos;
        if (chunk > WB_DL_SLOT_SIZE)
            chunk = WB_DL_SLOT_SIZE;

        pthread_mutex_lock(&w->lock);
        while (w->count == WB_DL_RING_SLOTS && !w->abort_now)
            pthread_cond_wait(&w->not_full, &w->lock);
        if (w->abort_now || w->err_no != 0)
        {
            pthread_mutex_unlock(&w->lock);
            return -1;
        }
        size_t idx = w->tail;
        memcpy(w->slots[idx].data, data + pos, chunk);
        w->slots[idx].len = chunk;
        w->slots[idx].offset = offset + (int64_t)pos;
        w->tail = (w->tail + 1) % WB_DL_RING_SLOTS;
        w->count++;
        pthread_cond_signal(&w->not_empty);
        pthread_mutex_unlock(&w->lock);

        pos += chunk;
    }
    return 0;
}

static void writer_finish(wb_writer_t *w, bool abort_now)
{
    pthread_mutex_lock(&w->lock);
    if (abort_now)
        w->abort_now = true;
    w->eof = true;
    pthread_cond_broadcast(&w->not_empty);
    pthread_cond_broadcast(&w->not_full);
    pthread_mutex_unlock(&w->lock);

    if (w->started)
    {
        pthread_join(w->thread, NULL);
        w->started = false;
    }
}

static void writer_destroy(wb_writer_t *w)
{
    for (size_t i = 0; i < WB_DL_RING_SLOTS; i++)
    {
        free(w->slots[i].data);
        w->slots[i].data = NULL;
    }
    pthread_cond_destroy(&w->not_full);
    pthread_cond_destroy(&w->not_empty);
    pthread_mutex_destroy(&w->lock);
}

/* ----------------------------------------------------------- probe helper -- */

typedef struct
{
    int status;
    int64_t total_bytes;
    bool supports_range;
    char final_url[2048];
    char content_type[128];
    char content_disposition[512];
    char error[256];
} wb_probe_t;

static size_t probe_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}

static void trim_hdr(const char *src, size_t len, char *dst, size_t dst_sz)
{
    while (len > 0 && (*src == ' ' || *src == '\t'))
    {
        src++;
        len--;
    }
    while (len > 0 && (src[len - 1] == '\r' || src[len - 1] == '\n' ||
                       src[len - 1] == ' ' || src[len - 1] == '\t'))
    {
        len--;
    }
    if (len >= dst_sz)
        len = dst_sz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static size_t probe_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
    wb_probe_t *p = (wb_probe_t *)userdata;
    size_t total = size * nitems;
    if (!p || total == 0)
        return total;
    if (total >= 5 && strncasecmp(buf, "HTTP/", 5) == 0)
    {
        p->total_bytes = 0;
        p->supports_range = false;
        p->content_type[0] = '\0';
        p->content_disposition[0] = '\0';
        return total;
    }
    char *colon = memchr(buf, ':', total);
    if (!colon)
        return total;
    size_t nlen = (size_t)(colon - buf);
    const char *val = colon + 1;
    size_t vlen = total - nlen - 1;

    if (nlen == 13 && strncasecmp(buf, "Content-Range", 13) == 0)
    {
        char tmp[128];
        trim_hdr(val, vlen, tmp, sizeof tmp);
        const char *slash = strchr(tmp, '/');
        if (slash && slash[1] && slash[1] != '*')
        {
            char *end = NULL;
            long long sz = strtoll(slash + 1, &end, 10);
            if (end && *end == '\0' && sz > 0)
            {
                p->total_bytes = (int64_t)sz;
                p->supports_range = true;
            }
        }
    }
    else if (nlen == 14 && strncasecmp(buf, "Content-Length", 14) == 0)
    {
        if (!p->supports_range)
        {
            char tmp[64];
            trim_hdr(val, vlen, tmp, sizeof tmp);
            char *end = NULL;
            long long sz = strtoll(tmp, &end, 10);
            if (end && *end == '\0' && sz >= 0)
                p->total_bytes = (int64_t)sz;
        }
    }
    else if (nlen == 13 && strncasecmp(buf, "Accept-Ranges", 13) == 0)
    {
        char tmp[64];
        trim_hdr(val, vlen, tmp, sizeof tmp);
        if (strcasecmp(tmp, "bytes") == 0)
            p->supports_range = true;
    }
    else if (nlen == 12 && strncasecmp(buf, "Content-Type", 12) == 0)
    {
        trim_hdr(val, vlen, p->content_type, sizeof p->content_type);
    }
    else if (nlen == 19 && strncasecmp(buf, "Content-Disposition", 19) == 0)
    {
        trim_hdr(val, vlen, p->content_disposition, sizeof p->content_disposition);
    }
    return total;
}

static int probe_url(const wb_dl_request_t *req, const char *url, const char *cookie,
                     const char *referer, wb_probe_t *out)
{
    memset(out, 0, sizeof *out);
    CURL *eh = curl_easy_init();
    if (!eh)
    {
        snprintf(out->error, sizeof out->error, "Could not initialize curl");
        return -1;
    }
    wb_http_apply_tls(eh);
    curl_easy_setopt(eh, CURLOPT_URL, url);
    curl_easy_setopt(eh, CURLOPT_USERAGENT,
                     (req->user_agent && *req->user_agent) ? req->user_agent : WB_DL_DEFAULT_UA);
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, WB_DL_CONNECT_TIMEOUT);
    curl_easy_setopt(eh, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(eh, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, probe_write_cb);
    curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, probe_header_cb);
    curl_easy_setopt(eh, CURLOPT_HEADERDATA, out);
    if (cookie && *cookie)
        curl_easy_setopt(eh, CURLOPT_COOKIE, cookie);
    if (referer && *referer)
        curl_easy_setopt(eh, CURLOPT_REFERER, referer);

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(eh, CURLOPT_ERRORBUFFER, errbuf);
    CURLcode rc = curl_easy_perform(eh);
    if (rc != CURLE_OK)
    {
        snprintf(out->error, sizeof out->error, "%s", errbuf[0] ? errbuf : curl_easy_strerror(rc));
        curl_easy_cleanup(eh);
        return -1;
    }

    long code = 0;
    char *eff = NULL;
    curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(eh, CURLINFO_EFFECTIVE_URL, &eff);
    out->status = (int)code;
    if (code == 206)
        out->supports_range = true;
    if (eff && *eff)
        snprintf(out->final_url, sizeof out->final_url, "%s", eff);
    else
        snprintf(out->final_url, sizeof out->final_url, "%s", url);
    curl_easy_cleanup(eh);
    return 0;
}

/* ----------------------------------------------------------- sockopt cb -- */

static int dl_sockopt_cb(void *clientp, curl_socket_t curlfd, curlsocktype purpose)
{
    (void)clientp;
    if (purpose == CURLSOCKTYPE_IPCXN)
    {
        /* Request 2 MiB receive window (PS5 clamps to 512 KiB cleanly; 8 MiB fails ENOBUFS). */
        int rcvbuf = 2 * 1024 * 1024;
        if (setsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf) != 0)
        {
            rcvbuf = 512 * 1024;
            setsockopt(curlfd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof rcvbuf);
        }
        int nodelay = 1;
        setsockopt(curlfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof nodelay);
    }
    return CURL_SOCKOPT_OK;
}

/* ------------------------------------------------------ chunk scheduler -- */

typedef enum
{
    CHUNK_PENDING = 0,
    CHUNK_ACTIVE = 1,
    CHUNK_DONE = 2
} wb_chunk_state_t;

typedef struct
{
    int64_t start;
    int64_t end;      /* exclusive */
    int64_t next_off; /* next byte offset to fetch */
    wb_chunk_state_t state;
    int retries;
} wb_chunk_t;

typedef struct
{
    uint64_t magic;
    int64_t total_bytes;
    uint32_t chunk_count;
    uint32_t reserved;
} wb_state_hdr_t;

typedef struct
{
    int64_t start;
    int64_t end;
    int64_t next_off;
} wb_state_chunk_t;

typedef struct
{
    const wb_dl_request_t *req;
    wb_writer_t writer;
    char part_path[1088];
    char state_path[1088];

    pthread_mutex_t lock;
    char active_url[2048];
    char active_cookie[4096];
    char active_referer[2048];
    int64_t last_refresh_ms;

    int64_t total_bytes;
    wb_chunk_t chunks[WB_DL_MAX_CHUNKS];
    size_t chunk_count;

    atomic_int_fast64_t bytes_done;
    atomic_int active_conns;
    atomic_bool paused;
    atomic_bool cancelled;
    atomic_bool failed;
    char error[256];

    int64_t speed_sample_ms;
    int64_t speed_sample_bytes;
    double ema_speed_bps;
    int64_t last_progress_ms;
    int64_t last_state_save_ms;
    bool resumed;
} wb_dl_engine_t;

static void engine_set_error(wb_dl_engine_t *eng, const char *msg)
{
    pthread_mutex_lock(&eng->lock);
    if (!atomic_load(&eng->failed))
    {
        snprintf(eng->error, sizeof eng->error, "%s", (msg && *msg) ? msg : "Download failed");
        atomic_store(&eng->failed, true);
    }
    pthread_mutex_unlock(&eng->lock);
}

static void engine_poll_control(wb_dl_engine_t *eng)
{
    if (!eng->req->control_cb)
        return;
    bool p = false, c = false;
    if (eng->req->control_cb(eng->req->userdata, &p, &c))
    {
        if (c)
            atomic_store(&eng->cancelled, true);
        else if (p)
            atomic_store(&eng->paused, true);
    }
}

static bool engine_should_stop(wb_dl_engine_t *eng)
{
    return atomic_load(&eng->paused) || atomic_load(&eng->cancelled) ||
           atomic_load(&eng->failed) || eng->writer.err_no != 0;
}

static void engine_save_state_locked(wb_dl_engine_t *eng)
{
    size_t sz = sizeof(wb_state_hdr_t) + eng->chunk_count * sizeof(wb_state_chunk_t);
    uint8_t *buf = malloc(sz);
    if (!buf)
        return;
    wb_state_hdr_t hdr;
    hdr.magic = WB_DL_STATE_MAGIC;
    hdr.total_bytes = eng->total_bytes;
    hdr.chunk_count = (uint32_t)eng->chunk_count;
    hdr.reserved = 0;
    memcpy(buf, &hdr, sizeof hdr);
    wb_state_chunk_t *dst = (wb_state_chunk_t *)(buf + sizeof hdr);
    for (size_t i = 0; i < eng->chunk_count; i++)
    {
        dst[i].start = eng->chunks[i].start;
        dst[i].end = eng->chunks[i].end;
        dst[i].next_off = eng->chunks[i].next_off;
    }
    wb_write_file_atomic(eng->state_path, buf, sz, NULL, 0);
    free(buf);
}

static bool engine_load_state(wb_dl_engine_t *eng, int64_t total_bytes)
{
    size_t len = 0;
    char *raw = wb_read_file_bounded(eng->state_path, 256u * 1024u, &len, NULL, 0);
    if (!raw)
        return false;
    if (len < sizeof(wb_state_hdr_t))
    {
        free(raw);
        return false;
    }
    wb_state_hdr_t hdr;
    memcpy(&hdr, raw, sizeof hdr);
    if (hdr.magic != WB_DL_STATE_MAGIC || hdr.total_bytes != total_bytes ||
        hdr.chunk_count == 0 || hdr.chunk_count > WB_DL_MAX_CHUNKS ||
        len != sizeof(wb_state_hdr_t) + (size_t)hdr.chunk_count * sizeof(wb_state_chunk_t))
    {
        free(raw);
        return false;
    }
    const wb_state_chunk_t *src = (const wb_state_chunk_t *)(raw + sizeof hdr);
    int64_t done = 0;
    for (size_t i = 0; i < hdr.chunk_count; i++)
    {
        if (src[i].start < 0 || src[i].end > total_bytes || src[i].start > src[i].end ||
            src[i].next_off < src[i].start || src[i].next_off > src[i].end)
        {
            free(raw);
            return false;
        }
        eng->chunks[i].start = src[i].start;
        eng->chunks[i].end = src[i].end;
        eng->chunks[i].next_off = src[i].next_off;
        eng->chunks[i].state = (src[i].next_off >= src[i].end) ? CHUNK_DONE : CHUNK_PENDING;
        eng->chunks[i].retries = 0;
        done += (src[i].next_off - src[i].start);
    }
    eng->chunk_count = hdr.chunk_count;
    atomic_store(&eng->bytes_done, done);
    eng->resumed = done > 0;
    free(raw);
    return true;
}

static void engine_init_chunks(wb_dl_engine_t *eng, int64_t total_bytes, int conns)
{
    /* Target ~4 slices per connection (clamped to [4 MiB, 32 MiB]) for low tail latency. */
    int target_slices = conns * 4;
    if (target_slices < 8)
        target_slices = 8;
    int64_t slice = total_bytes / target_slices;
    if (slice < (4LL * 1024LL * 1024LL))
        slice = 4LL * 1024LL * 1024LL;
    if (slice > (32LL * 1024LL * 1024LL))
        slice = 32LL * 1024LL * 1024LL;
    /* Ensure we fit inside half of WB_DL_MAX_CHUNKS so tail stealing has room. */
    int64_t min_for_cap = (total_bytes + (WB_DL_MAX_CHUNKS / 2) - 1) / (WB_DL_MAX_CHUNKS / 2);
    if (slice < min_for_cap)
        slice = min_for_cap;
    slice = ((slice + WB_DL_ALIGN_BYTES - 1) / WB_DL_ALIGN_BYTES) * WB_DL_ALIGN_BYTES;

    size_t n = 0;
    int64_t off = 0;
    while (off < total_bytes && n < WB_DL_MAX_CHUNKS)
    {
        int64_t end = off + slice;
        if (end > total_bytes || n + 1 == WB_DL_MAX_CHUNKS)
            end = total_bytes;
        eng->chunks[n].start = off;
        eng->chunks[n].end = end;
        eng->chunks[n].next_off = off;
        eng->chunks[n].state = CHUNK_PENDING;
        eng->chunks[n].retries = 0;
        n++;
        off = end;
    }
    eng->chunk_count = n;
}

/* Claim the next pending chunk, or steal the tail half of the largest active chunk.
 * Returns chunk index >= 0, or -1 if no work remains. */
static int engine_claim_chunk(wb_dl_engine_t *eng)
{
    pthread_mutex_lock(&eng->lock);
    for (size_t i = 0; i < eng->chunk_count; i++)
    {
        if (eng->chunks[i].state == CHUNK_PENDING && eng->chunks[i].next_off < eng->chunks[i].end)
        {
            eng->chunks[i].state = CHUNK_ACTIVE;
            pthread_mutex_unlock(&eng->lock);
            return (int)i;
        }
    }
    /* Tail work-stealing: split the active chunk with the largest remaining byte span. */
    if (eng->chunk_count < WB_DL_MAX_CHUNKS)
    {
        int best = -1;
        int64_t best_rem = 0;
        for (size_t i = 0; i < eng->chunk_count; i++)
        {
            if (eng->chunks[i].state != CHUNK_ACTIVE)
                continue;
            int64_t rem = eng->chunks[i].end - eng->chunks[i].next_off;
            if (rem > best_rem)
            {
                best_rem = rem;
                best = (int)i;
            }
        }
        if (best >= 0 && best_rem >= WB_DL_MIN_STEAL_BYTES)
        {
            int64_t mid = eng->chunks[best].next_off + (best_rem / 2);
            mid = (mid / WB_DL_ALIGN_BYTES) * WB_DL_ALIGN_BYTES;
            if (mid > eng->chunks[best].next_off && mid < eng->chunks[best].end)
            {
                size_t idx = eng->chunk_count++;
                eng->chunks[idx].start = mid;
                eng->chunks[idx].end = eng->chunks[best].end;
                eng->chunks[idx].next_off = mid;
                eng->chunks[idx].state = CHUNK_ACTIVE;
                eng->chunks[idx].retries = 0;
                eng->chunks[best].end = mid;
                pthread_mutex_unlock(&eng->lock);
                return (int)idx;
            }
        }
    }
    pthread_mutex_unlock(&eng->lock);
    return -1;
}

static void engine_maybe_report(wb_dl_engine_t *eng, bool force)
{
    int64_t now = wb_mono_ms();
    pthread_mutex_lock(&eng->lock);
    if (!force && now - eng->last_progress_ms < WB_DL_PROGRESS_INTERVAL_MS)
    {
        pthread_mutex_unlock(&eng->lock);
        return;
    }
    int64_t done = atomic_load(&eng->bytes_done);
    int64_t dt = now - eng->speed_sample_ms;
    if (dt >= 200)
    {
        int64_t db = done - eng->speed_sample_bytes;
        if (db < 0)
            db = 0;
        double inst = ((double)db * 1000.0) / (double)dt;
        eng->ema_speed_bps = eng->ema_speed_bps > 0.0 ? (0.35 * inst + 0.65 * eng->ema_speed_bps) : inst;
        eng->speed_sample_ms = now;
        eng->speed_sample_bytes = done;
    }
    eng->last_progress_ms = now;
    if (eng->chunk_count > 0 && now - eng->last_state_save_ms >= WB_DL_STATE_SAVE_INTERVAL_MS)
    {
        engine_save_state_locked(eng);
        eng->last_state_save_ms = now;
    }
    int64_t speed = (int64_t)eng->ema_speed_bps;
    int64_t total = eng->total_bytes;
    bool resumed = eng->resumed;
    pthread_mutex_unlock(&eng->lock);

    if (eng->req->progress_cb)
    {
        wb_dl_progress_t p;
        p.bytes_done = done;
        p.total_bytes = total;
        p.speed_bps = speed;
        p.eta_seconds = (speed > 0 && total > done) ? ((total - done) / speed) : 0;
        p.supports_resume = (total > 0);
        p.resumed = resumed;
        p.active_connections = atomic_load(&eng->active_conns);
        eng->req->progress_cb(&p, eng->req->userdata);
    }
}

static bool engine_try_refresh_url(wb_dl_engine_t *eng)
{
    if (!eng->req->refresh_cb)
        return false;
    int64_t now = wb_mono_ms();
    pthread_mutex_lock(&eng->lock);
    if (eng->last_refresh_ms > 0 && now - eng->last_refresh_ms < WB_DL_URL_REFRESH_COOLDOWN_MS)
    {
        pthread_mutex_unlock(&eng->lock);
        return true;
    }
    eng->last_refresh_ms = now;
    pthread_mutex_unlock(&eng->lock);

    char new_url[2048] = {0};
    char new_cookie[4096] = {0};
    char new_referer[2048] = {0};
    if (eng->req->refresh_cb(eng->req->userdata, new_url, sizeof new_url,
                             new_cookie, sizeof new_cookie,
                             new_referer, sizeof new_referer) != 0 ||
        !new_url[0])
    {
        return false;
    }
    pthread_mutex_lock(&eng->lock);
    snprintf(eng->active_url, sizeof eng->active_url, "%s", new_url);
    if (new_cookie[0])
        snprintf(eng->active_cookie, sizeof eng->active_cookie, "%s", new_cookie);
    if (new_referer[0])
        snprintf(eng->active_referer, sizeof eng->active_referer, "%s", new_referer);
    pthread_mutex_unlock(&eng->lock);
    wb_log("info", "download", "Refreshed expiring download URL mid-transfer");
    return true;
}

/* ----------------------------------------------------- multi-core worker -- */

typedef struct
{
    wb_dl_engine_t *eng;
    CURL *easy;
    int chunk_idx;
    int64_t write_offset;
    int64_t bytes_this_handle;
    int64_t last_data_ms;
    bool trimmed_by_steal;
    bool active;
    uint8_t *accum;
    size_t accum_len;
    int64_t accum_offset;
    char errbuf[CURL_ERROR_SIZE];
} wb_conn_slot_t;

static int flush_slot_accum(wb_conn_slot_t *s)
{
    if (s->accum_len == 0)
        return 0;
    int rc = writer_enqueue(&s->eng->writer, s->accum_offset, s->accum, s->accum_len);
    s->accum_len = 0;
    return rc;
}

static size_t range_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    wb_conn_slot_t *s = (wb_conn_slot_t *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (engine_should_stop(s->eng))
        return 0;

    /* Check current chunk boundary (may have been tightened by tail work-stealing). */
    pthread_mutex_lock(&s->eng->lock);
    int64_t limit = s->eng->chunks[s->chunk_idx].end;
    int64_t cur = s->write_offset;
    if (cur >= limit)
    {
        s->trimmed_by_steal = true;
        pthread_mutex_unlock(&s->eng->lock);
        return 0;
    }
    size_t take = n;
    if ((int64_t)take > limit - cur)
    {
        take = (size_t)(limit - cur);
        s->trimmed_by_steal = true;
    }
    s->eng->chunks[s->chunk_idx].next_off = cur + (int64_t)take;
    pthread_mutex_unlock(&s->eng->lock);

    const uint8_t *src = (const uint8_t *)ptr;
    size_t rem = take;
    int64_t off = cur;
    while (rem > 0)
    {
        if (s->accum_len == 0)
            s->accum_offset = off;
        size_t space = WB_DL_ACCUM_SIZE - s->accum_len;
        size_t copy = rem < space ? rem : space;
        memcpy(s->accum + s->accum_len, src, copy);
        s->accum_len += copy;
        src += copy;
        off += (int64_t)copy;
        rem -= copy;
        if (s->accum_len == WB_DL_ACCUM_SIZE)
        {
            if (flush_slot_accum(s) != 0)
            {
                engine_set_error(s->eng, s->eng->writer.error);
                return 0;
            }
        }
    }

    s->write_offset += (int64_t)take;
    s->bytes_this_handle += (int64_t)take;
    s->last_data_ms = wb_mono_ms();
    atomic_fetch_add(&s->eng->bytes_done, (int64_t)take);
    if (s->trimmed_by_steal)
    {
        flush_slot_accum(s);
        return 0; /* Abort curl cleanly at new stolen boundary */
    }
    return n;
}

static bool start_slot_for_chunk(wb_dl_engine_t *eng, CURLM *multi, wb_conn_slot_t *s, int chunk_idx)
{
    char url[2048];
    char cookie[4096];
    char referer[2048];
    int64_t start_off = 0;
    int64_t end_off = 0;

    pthread_mutex_lock(&eng->lock);
    snprintf(url, sizeof url, "%s", eng->active_url);
    snprintf(cookie, sizeof cookie, "%s", eng->active_cookie);
    snprintf(referer, sizeof referer, "%s", eng->active_referer);
    start_off = eng->chunks[chunk_idx].next_off;
    end_off = eng->chunks[chunk_idx].end;
    pthread_mutex_unlock(&eng->lock);

    if (start_off >= end_off)
    {
        pthread_mutex_lock(&eng->lock);
        eng->chunks[chunk_idx].state = CHUNK_DONE;
        pthread_mutex_unlock(&eng->lock);
        return false;
    }

    CURL *eh = curl_easy_init();
    if (!eh)
        return false;

    char range_str[64];
    snprintf(range_str, sizeof range_str, "%lld-%lld",
             (long long)start_off, (long long)(end_off - 1));

    s->easy = eh;
    s->chunk_idx = chunk_idx;
    s->write_offset = start_off;
    s->bytes_this_handle = 0;
    s->last_data_ms = wb_mono_ms();
    s->trimmed_by_steal = false;
    s->active = true;
    s->accum_len = 0;
    s->errbuf[0] = '\0';

    wb_http_apply_tls(eh);
    curl_easy_setopt(eh, CURLOPT_URL, url);
    curl_easy_setopt(eh, CURLOPT_RANGE, range_str);
    curl_easy_setopt(eh, CURLOPT_USERAGENT,
                     (eng->req->user_agent && *eng->req->user_agent)
                         ? eng->req->user_agent
                         : WB_DL_DEFAULT_UA);
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, WB_DL_CONNECT_TIMEOUT);
    curl_easy_setopt(eh, CURLOPT_BUFFERSIZE, (long)(512u * 1024u));
    curl_easy_setopt(eh, CURLOPT_SOCKOPTFUNCTION, dl_sockopt_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, range_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, s);
    curl_easy_setopt(eh, CURLOPT_PRIVATE, s);
    curl_easy_setopt(eh, CURLOPT_ERRORBUFFER, s->errbuf);
    if (cookie[0])
        curl_easy_setopt(eh, CURLOPT_COOKIE, cookie);
    if (referer[0])
        curl_easy_setopt(eh, CURLOPT_REFERER, referer);

    curl_multi_add_handle(multi, eh);
    atomic_fetch_add(&eng->active_conns, 1);
    return true;
}

static void release_slot_handle(wb_dl_engine_t *eng, CURLM *multi, wb_conn_slot_t *s)
{
    if (s->accum_len > 0)
    {
        if (flush_slot_accum(s) != 0)
            engine_set_error(eng, eng->writer.error);
    }
    if (s->easy)
    {
        curl_multi_remove_handle(multi, s->easy);
        curl_easy_cleanup(s->easy);
        s->easy = NULL;
    }
    if (s->active)
    {
        s->active = false;
        atomic_fetch_sub(&eng->active_conns, 1);
    }
}

typedef struct
{
    wb_dl_engine_t *eng;
    int slot_count;
} wb_worker_arg_t;

static void *range_worker_main(void *arg)
{
    wb_worker_arg_t *wa = (wb_worker_arg_t *)arg;
    wb_dl_engine_t *eng = wa->eng;
    int slot_count = wa->slot_count;

    CURLM *multi = curl_multi_init();
    if (!multi)
    {
        engine_set_error(eng, "Could not initialize curl_multi");
        return NULL;
    }
    curl_multi_setopt(multi, CURLMOPT_MAXCONNECTS, (long)(slot_count + 2));

    wb_conn_slot_t *slots = calloc((size_t)slot_count, sizeof *slots);
    if (!slots)
    {
        curl_multi_cleanup(multi);
        engine_set_error(eng, "Out of memory");
        return NULL;
    }
    for (int i = 0; i < slot_count; i++)
    {
        slots[i].eng = eng;
        slots[i].accum = malloc(WB_DL_ACCUM_SIZE);
        if (!slots[i].accum)
        {
            for (int j = 0; j < i; j++)
                free(slots[j].accum);
            free(slots);
            curl_multi_cleanup(multi);
            engine_set_error(eng, "Out of memory");
            return NULL;
        }
    }

    int active_local = 0;
    while (!engine_should_stop(eng))
    {
        engine_poll_control(eng);
        if (engine_should_stop(eng))
            break;

        /* Fill idle connection slots with pending or tail-stolen chunks. */
        for (int i = 0; i < slot_count && !engine_should_stop(eng); i++)
        {
            if (slots[i].active)
                continue;
            int idx = engine_claim_chunk(eng);
            if (idx < 0)
                break;
            if (start_slot_for_chunk(eng, multi, &slots[i], idx))
                active_local++;
        }

        if (active_local == 0)
            break;

        int still_running = 0;
        CURLMcode mc = curl_multi_perform(multi, &still_running);
        if (mc != CURLM_OK)
        {
            engine_set_error(eng, curl_multi_strerror(mc));
            break;
        }

        /* Drain completed easy handles. */
        CURLMsg *msg;
        int queued = 0;
        while ((msg = curl_multi_info_read(multi, &queued)) != NULL)
        {
            if (msg->msg != CURLMSG_DONE)
                continue;
            CURL *eh = msg->easy_handle;
            CURLcode rc = msg->data.result;
            wb_conn_slot_t *s = NULL;
            curl_easy_getinfo(eh, CURLINFO_PRIVATE, &s);
            long http_code = 0;
            curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &http_code);
            if (!s)
                continue;

            int cidx = s->chunk_idx;
            bool trimmed = s->trimmed_by_steal;
            int64_t made = s->bytes_this_handle;
            char ebuf[CURL_ERROR_SIZE];
            snprintf(ebuf, sizeof ebuf, "%s", s->errbuf);

            release_slot_handle(eng, multi, s);
            active_local--;

            if (engine_should_stop(eng))
            {
                pthread_mutex_lock(&eng->lock);
                if (eng->chunks[cidx].next_off < eng->chunks[cidx].end)
                    eng->chunks[cidx].state = CHUNK_PENDING;
                else
                    eng->chunks[cidx].state = CHUNK_DONE;
                pthread_mutex_unlock(&eng->lock);
                continue;
            }

            pthread_mutex_lock(&eng->lock);
            bool finished = (eng->chunks[cidx].next_off >= eng->chunks[cidx].end);
            if (finished || trimmed)
            {
                eng->chunks[cidx].state = CHUNK_DONE;
                eng->chunks[cidx].retries = 0;
                pthread_mutex_unlock(&eng->lock);
                continue;
            }
            if (made > 0)
                eng->chunks[cidx].retries = 0;
            int retries = ++eng->chunks[cidx].retries;
            pthread_mutex_unlock(&eng->lock);

            /* Handle expiring links (403/410) or transient rate-limits (429/503). */
            if (http_code == 403 || http_code == 410)
            {
                if (engine_try_refresh_url(eng) && retries <= WB_DL_MAX_RETRIES)
                {
                    pthread_mutex_lock(&eng->lock);
                    eng->chunks[cidx].state = CHUNK_PENDING;
                    pthread_mutex_unlock(&eng->lock);
                    continue;
                }
            }
            else if (http_code == 429 || http_code == 503)
            {
                if (retries <= WB_DL_MAX_RETRIES)
                {
                    usleep(1000000);
                    pthread_mutex_lock(&eng->lock);
                    eng->chunks[cidx].state = CHUNK_PENDING;
                    pthread_mutex_unlock(&eng->lock);
                    continue;
                }
            }
            else if (retries <= WB_DL_MAX_RETRIES && (rc != CURLE_OK || http_code == 206 || http_code == 200))
            {
                usleep(200000);
                pthread_mutex_lock(&eng->lock);
                eng->chunks[cidx].state = CHUNK_PENDING;
                pthread_mutex_unlock(&eng->lock);
                continue;
            }

            char fail_msg[256];
            if (http_code >= 400)
                snprintf(fail_msg, sizeof fail_msg, "Server returned HTTP %ld", http_code);
            else if (ebuf[0])
                snprintf(fail_msg, sizeof fail_msg, "%s", ebuf);
            else
                snprintf(fail_msg, sizeof fail_msg, "%s", curl_easy_strerror(rc));
            engine_set_error(eng, fail_msg);
        }

        /* 3-second stall detector: reconnect stalled handles without losing progress. */
        int64_t now = wb_mono_ms();
        for (int i = 0; i < slot_count && !engine_should_stop(eng); i++)
        {
            if (!slots[i].active)
                continue;
            if (now - slots[i].last_data_ms < WB_DL_STALL_MS)
                continue;
            int cidx = slots[i].chunk_idx;
            int64_t made = slots[i].bytes_this_handle;
            release_slot_handle(eng, multi, &slots[i]);
            active_local--;
            pthread_mutex_lock(&eng->lock);
            if (made > 0)
                eng->chunks[cidx].retries = 0;
            int retries = ++eng->chunks[cidx].retries;
            if (retries <= WB_DL_MAX_RETRIES)
                eng->chunks[cidx].state = CHUNK_PENDING;
            pthread_mutex_unlock(&eng->lock);
            if (retries > WB_DL_MAX_RETRIES)
                engine_set_error(eng, "Download stalled and exceeded reconnect retries");
        }

        engine_maybe_report(eng, false);

        if (active_local > 0 && !engine_should_stop(eng))
        {
            int numfds = 0;
            curl_multi_poll(multi, NULL, 0, 25, &numfds);
        }
    }

    /* Clean up any remaining handles on exit/pause/cancel. */
    for (int i = 0; i < slot_count; i++)
    {
        if (slots[i].active)
        {
            int cidx = slots[i].chunk_idx;
            release_slot_handle(eng, multi, &slots[i]);
            pthread_mutex_lock(&eng->lock);
            if (eng->chunks[cidx].next_off < eng->chunks[cidx].end)
                eng->chunks[cidx].state = CHUNK_PENDING;
            else
                eng->chunks[cidx].state = CHUNK_DONE;
            pthread_mutex_unlock(&eng->lock);
        }
        free(slots[i].accum);
    }
    free(slots);
    curl_multi_cleanup(multi);
    return NULL;
}

/* ------------------------------------------------ single-stream fallback -- */

typedef struct
{
    wb_dl_engine_t *eng;
    uint8_t *accum;
    size_t accum_len;
    int64_t accum_offset;
    int64_t write_offset;
} wb_stream_ctx_t;

static size_t stream_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    wb_stream_ctx_t *sc = (wb_stream_ctx_t *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    engine_poll_control(sc->eng);
    if (engine_should_stop(sc->eng))
        return 0;

    const uint8_t *src = (const uint8_t *)ptr;
    size_t rem = n;
    while (rem > 0)
    {
        if (sc->accum_len == 0)
            sc->accum_offset = sc->write_offset;
        size_t space = WB_DL_ACCUM_SIZE - sc->accum_len;
        size_t copy = rem < space ? rem : space;
        memcpy(sc->accum + sc->accum_len, src, copy);
        sc->accum_len += copy;
        src += copy;
        sc->write_offset += (int64_t)copy;
        rem -= copy;
        if (sc->accum_len == WB_DL_ACCUM_SIZE)
        {
            if (writer_enqueue(&sc->eng->writer, sc->accum_offset, sc->accum, sc->accum_len) != 0)
            {
                engine_set_error(sc->eng, sc->eng->writer.error);
                return 0;
            }
            sc->accum_len = 0;
        }
    }
    atomic_fetch_add(&sc->eng->bytes_done, (int64_t)n);
    engine_maybe_report(sc->eng, false);
    return n;
}

static void run_single_stream(wb_dl_engine_t *eng, bool supports_range)
{
    int64_t resume_from = 0;
    if (supports_range)
    {
        struct stat st;
        if (stat(eng->part_path, &st) == 0 && st.st_size > 0 &&
            (eng->total_bytes <= 0 || st.st_size < eng->total_bytes))
        {
            resume_from = (int64_t)st.st_size;
            atomic_store(&eng->bytes_done, resume_from);
            eng->resumed = true;
        }
    }

    wb_stream_ctx_t sc;
    memset(&sc, 0, sizeof sc);
    sc.eng = eng;
    sc.write_offset = resume_from;
    sc.accum = malloc(WB_DL_ACCUM_SIZE);
    if (!sc.accum)
    {
        engine_set_error(eng, "Out of memory");
        return;
    }

    CURL *eh = curl_easy_init();
    if (!eh)
    {
        free(sc.accum);
        engine_set_error(eng, "Could not initialize curl");
        return;
    }

    wb_http_apply_tls(eh);
    curl_easy_setopt(eh, CURLOPT_URL, eng->active_url);
    curl_easy_setopt(eh, CURLOPT_USERAGENT,
                     (eng->req->user_agent && *eng->req->user_agent)
                         ? eng->req->user_agent
                         : WB_DL_DEFAULT_UA);
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, WB_DL_CONNECT_TIMEOUT);
    curl_easy_setopt(eh, CURLOPT_BUFFERSIZE, (long)(512u * 1024u));
    curl_easy_setopt(eh, CURLOPT_SOCKOPTFUNCTION, dl_sockopt_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, stream_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, &sc);
    if (resume_from > 0)
        curl_easy_setopt(eh, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)resume_from);
    if (eng->active_cookie[0])
        curl_easy_setopt(eh, CURLOPT_COOKIE, eng->active_cookie);
    if (eng->active_referer[0])
        curl_easy_setopt(eh, CURLOPT_REFERER, eng->active_referer);

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(eh, CURLOPT_ERRORBUFFER, errbuf);

    atomic_store(&eng->active_conns, 1);
    CURLcode rc = curl_easy_perform(eh);
    atomic_store(&eng->active_conns, 0);

    if (sc.accum_len > 0 && !atomic_load(&eng->cancelled))
    {
        if (writer_enqueue(&eng->writer, sc.accum_offset, sc.accum, sc.accum_len) != 0)
            engine_set_error(eng, eng->writer.error);
    }

    long http_code = 0;
    curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &http_code);
    if (!engine_should_stop(eng))
    {
        if (rc != CURLE_OK)
            engine_set_error(eng, errbuf[0] ? errbuf : curl_easy_strerror(rc));
        else if (http_code >= 400)
        {
            char msg[128];
            snprintf(msg, sizeof msg, "Server returned HTTP %ld", http_code);
            engine_set_error(eng, msg);
        }
    }

    curl_easy_cleanup(eh);
    free(sc.accum);
}

/* ----------------------------------------------------------- public API -- */

void wb_download_cleanup_partial(const char *dest_path)
{
    if (!dest_path || !*dest_path)
        return;
    char path[1088];
    snprintf(path, sizeof path, "%s.wings.part", dest_path);
    unlink(path);
    snprintf(path, sizeof path, "%s.wings.state", dest_path);
    unlink(path);
}

wb_dl_result_t wb_download_run(const wb_dl_request_t *req, wb_dl_outcome_t *out)
{
    if (!out)
        return WB_DL_ERROR;
    memset(out, 0, sizeof *out);
    if (!req || !req->url || !*req->url || !req->dest_path || !*req->dest_path)
    {
        snprintf(out->error, sizeof out->error, "Invalid download request");
        out->result = WB_DL_ERROR;
        return WB_DL_ERROR;
    }

    /* Ensure destination parent directory exists. */
    char parent[1024];
    snprintf(parent, sizeof parent, "%s", req->dest_path);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent)
    {
        *slash = '\0';
        wb_mkdir_p(parent, 0755);
    }

    wb_probe_t probe;
    if (probe_url(req, req->url, req->cookie, req->referer, &probe) != 0)
    {
        snprintf(out->error, sizeof out->error, "%s", probe.error[0] ? probe.error : "Probe failed");
        out->result = WB_DL_ERROR;
        return WB_DL_ERROR;
    }
    if (probe.status == 403 || probe.status == 410)
    {
        if (req->refresh_cb)
        {
            char nurl[2048] = {0}, ncookie[4096] = {0}, nref[2048] = {0};
            if (req->refresh_cb(req->userdata, nurl, sizeof nurl, ncookie, sizeof ncookie,
                                nref, sizeof nref) == 0 && nurl[0])
            {
                probe_url(req, nurl, ncookie[0] ? ncookie : req->cookie,
                          nref[0] ? nref : req->referer, &probe);
            }
        }
    }
    if (probe.status >= 400)
    {
        snprintf(out->error, sizeof out->error, "Server returned HTTP %d", probe.status);
        out->result = WB_DL_ERROR;
        return WB_DL_ERROR;
    }

    snprintf(out->final_url, sizeof out->final_url, "%s", probe.final_url);
    snprintf(out->content_type, sizeof out->content_type, "%s", probe.content_type);
    wb_http_filename_from_headers(probe.content_disposition, probe.final_url,
                                  out->detected_filename, sizeof out->detected_filename);

    int64_t total = probe.total_bytes > 0 ? probe.total_bytes : req->expected_size;
    bool use_multi = probe.supports_range && total >= WB_DL_MIN_MULTI_BYTES && req->connections > 1;

    wb_dl_engine_t *eng = calloc(1, sizeof *eng);
    if (!eng)
    {
        snprintf(out->error, sizeof out->error, "Out of memory");
        out->result = WB_DL_ERROR;
        return WB_DL_ERROR;
    }
    eng->req = req;
    eng->total_bytes = total;
    pthread_mutex_init(&eng->lock, NULL);
    snprintf(eng->active_url, sizeof eng->active_url, "%s", probe.final_url);
    if (req->cookie)
        snprintf(eng->active_cookie, sizeof eng->active_cookie, "%s", req->cookie);
    if (req->referer)
        snprintf(eng->active_referer, sizeof eng->active_referer, "%s", req->referer);
    snprintf(eng->part_path, sizeof eng->part_path, "%s.wings.part", req->dest_path);
    snprintf(eng->state_path, sizeof eng->state_path, "%s.wings.state", req->dest_path);

    int conns = req->connections;
    if (conns < 1)
        conns = 1;
    if (conns > WB_DL_MAX_CONNECTIONS)
        conns = WB_DL_MAX_CONNECTIONS;

    int open_flags = O_CREAT | O_RDWR;
    if (!probe.supports_range)
        open_flags |= O_TRUNC;
    int fd = open(eng->part_path, open_flags, 0644);
    if (fd < 0)
    {
        snprintf(out->error, sizeof out->error, "Could not open %s: %s", eng->part_path, strerror(errno));
        pthread_mutex_destroy(&eng->lock);
        free(eng);
        out->result = WB_DL_ERROR;
        return WB_DL_ERROR;
    }

    if (use_multi)
    {
        if (!engine_load_state(eng, total))
        {
            engine_init_chunks(eng, total, conns);
            if (ftruncate(fd, (off_t)total) != 0)
                wb_log("warn", "download", "ftruncate(%lld) failed: %s", (long long)total, strerror(errno));
        }
        else
        {
            struct stat st;
            if (fstat(fd, &st) == 0 && st.st_size < (off_t)total)
                (void)ftruncate(fd, (off_t)total);
        }
    }

    if (writer_init(&eng->writer, fd) != 0 || writer_start(&eng->writer) != 0)
    {
        writer_destroy(&eng->writer);
        close(fd);
        snprintf(out->error, sizeof out->error, "Could not start async writer thread");
        pthread_mutex_destroy(&eng->lock);
        free(eng);
        out->result = WB_DL_ERROR;
        return WB_DL_ERROR;
    }

    eng->speed_sample_ms = wb_mono_ms();
    eng->speed_sample_bytes = atomic_load(&eng->bytes_done);
    eng->last_progress_ms = eng->speed_sample_ms;
    eng->last_state_save_ms = eng->speed_sample_ms;

    if (use_multi)
    {
        /* Spread curl + TLS across 2 CPU cores when >= 4 connections. */
        int workers = (conns >= 4) ? 2 : 1;
        pthread_t tids[2];
        wb_worker_arg_t wargs[2];
        int base = conns / workers;
        int extra = conns % workers;
        int started = 0;
        for (int i = 0; i < workers; i++)
        {
            wargs[i].eng = eng;
            wargs[i].slot_count = base + (i < extra ? 1 : 0);
            if (pthread_create(&tids[i], NULL, range_worker_main, &wargs[i]) == 0)
                started++;
            else
                range_worker_main(&wargs[i]);
        }
        for (int i = 0; i < started; i++)
            pthread_join(tids[i], NULL);
    }
    else
    {
        run_single_stream(eng, probe.supports_range);
    }

    bool abort_writer = atomic_load(&eng->cancelled);
    writer_finish(&eng->writer, abort_writer);
    if (eng->writer.err_no != 0)
        engine_set_error(eng, eng->writer.error);
    writer_destroy(&eng->writer);
    close(fd);

    engine_maybe_report(eng, true);

    out->bytes_done = atomic_load(&eng->bytes_done);
    out->total_bytes = eng->total_bytes > 0 ? eng->total_bytes : out->bytes_done;
    out->supports_resume = probe.supports_range;
    out->resumed = eng->resumed;

    if (atomic_load(&eng->cancelled))
    {
        wb_download_cleanup_partial(req->dest_path);
        out->result = WB_DL_CANCELLED;
    }
    else if (atomic_load(&eng->paused))
    {
        if (use_multi)
        {
            pthread_mutex_lock(&eng->lock);
            engine_save_state_locked(eng);
            pthread_mutex_unlock(&eng->lock);
        }
        out->result = WB_DL_PAUSED;
    }
    else if (atomic_load(&eng->failed))
    {
        if (use_multi)
        {
            pthread_mutex_lock(&eng->lock);
            engine_save_state_locked(eng);
            pthread_mutex_unlock(&eng->lock);
        }
        snprintf(out->error, sizeof out->error, "%s", eng->error[0] ? eng->error : "Download failed");
        out->result = WB_DL_ERROR;
    }
    else
    {
        if (rename(eng->part_path, req->dest_path) != 0)
        {
            snprintf(out->error, sizeof out->error, "Could not finalize %s: %s",
                     req->dest_path, strerror(errno));
            out->result = WB_DL_ERROR;
        }
        else
        {
            unlink(eng->state_path);
            out->result = WB_DL_OK;
        }
    }

    wb_dl_result_t res = out->result;
    pthread_mutex_destroy(&eng->lock);
    free(eng);
    return res;
}
