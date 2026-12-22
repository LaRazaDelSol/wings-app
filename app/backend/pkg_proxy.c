/* Wings native backend - loopback streaming proxy for native PS5 PKG installs.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "pkg_proxy.h"
#include "backend.h"
#include "config.h"
#include "http_client.h"

#include <ctype.h>
#include <curl/curl.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#define WB_PKG_PROXY_MAX_SLOTS 64
#define WB_PKG_PROXY_TTL_SEC 86400
#define WB_PKG_PROXY_TOKEN_LEN 64
#define WB_PKG_PROXY_PREFIX "/api/native-pkg/proxy/"
#define WB_PKG_PROXY_CHUNK_SIZE (512u * 1024u)
#define WB_PKG_PROXY_WINDOW_SLOTS 8
#define WB_PKG_PROXY_MAX_CONNS 4
#define WB_PKG_PROXY_MAX_RETRIES 3
#define WB_PKG_PROXY_REFRESH_COOLDOWN_MS 5000
#define WB_PKG_PROXY_DEFAULT_UA "Mozilla/5.0 (PlayStation; PlayStation 5/13.00) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Safari/605.1.15"

typedef struct
{
    bool in_use;
    char token[WB_PKG_PROXY_TOKEN_LEN + 1];
    char url[2048];
    char cookie[4096];
    char referer[2048];
    char user_agent[512];
    char filename[256];
    int64_t total_bytes;
    bool supports_range;
    bool probed;
    int64_t created_at;
    int64_t last_refresh_ms;
    wb_pkg_proxy_refresh_fn refresh_cb;
    void *refresh_userdata;
} wb_proxy_slot_t;

static pthread_mutex_t g_proxy_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_proxy_slot_t g_slots[WB_PKG_PROXY_MAX_SLOTS];
static uint16_t g_proxy_port = WINGS_BACKEND_PORT;
static uint64_t g_token_seq = 1;

static void copy_str(char *dst, size_t dst_sz, const char *src)
{
    if (!dst || dst_sz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_sz, "%s", src);
}

static void set_err(char *err, size_t err_sz, const char *msg)
{
    if (err && err_sz > 0)
        snprintf(err, err_sz, "%s", msg ? msg : "");
}

static uint64_t splitmix64(uint64_t *state)
{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static void generate_token(char out[WB_PKG_PROXY_TOKEN_LEN + 1])
{
    static const char hex[] = "0123456789abcdef";
    uint64_t seed = (uint64_t)wb_mono_ms() ^ ((uint64_t)wb_now_ms() << 17) ^
                    ((uint64_t)getpid() << 33) ^ (g_token_seq++ * 0x517cc1b727220a95ULL);
    for (int i = 0; i < 4; i++)
    {
        uint64_t v = splitmix64(&seed);
        for (int b = 0; b < 16; b++)
        {
            out[i * 16 + b] = hex[(v >> (60 - b * 4)) & 0x0fU];
        }
    }
    out[WB_PKG_PROXY_TOKEN_LEN] = '\0';
}

static void sanitize_disp_filename(const char *in, char *out, size_t out_sz)
{
    if (!out || out_sz < 2)
        return;
    size_t w = 0;
    if (in)
    {
        for (size_t i = 0; in[i] && w + 1 < out_sz; i++)
        {
            unsigned char c = (unsigned char)in[i];
            if (c < 0x20 || c == '"' || c == '\\' || c == '/' || c == ';' || c == 0x7f)
                continue;
            out[w++] = (char)c;
        }
    }
    out[w] = '\0';
    if (w == 0)
        snprintf(out, out_sz, "package.pkg");
}

static int proxy_sockopt_cb(void *clientp, curl_socket_t curlfd, curlsocktype purpose)
{
    (void)clientp;
    if (purpose == CURLSOCKTYPE_IPCXN)
    {
        int rcvbuf = 1024 * 1024;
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

int wb_pkg_proxy_init(void)
{
    pthread_mutex_lock(&g_proxy_lock);
    memset(g_slots, 0, sizeof g_slots);
    g_token_seq = 1;
    pthread_mutex_unlock(&g_proxy_lock);
    return 0;
}

void wb_pkg_proxy_shutdown(void)
{
    pthread_mutex_lock(&g_proxy_lock);
    memset(g_slots, 0, sizeof g_slots);
    pthread_mutex_unlock(&g_proxy_lock);
}

void wb_pkg_proxy_set_port(uint16_t port)
{
    if (port == 0)
        return;
    pthread_mutex_lock(&g_proxy_lock);
    g_proxy_port = port;
    pthread_mutex_unlock(&g_proxy_lock);
}

bool wb_pkg_proxy_should_wrap(const char *url)
{
    if (!url || !*url)
        return false;
    if (strncasecmp(url, "http://", 7) != 0 && strncasecmp(url, "https://", 8) != 0)
        return false;
    if (strstr(url, WB_PKG_PROXY_PREFIX) != NULL)
        return false;
    return true;
}

int wb_pkg_proxy_register(const char *upstream_url,
                          const char *cookie,
                          const char *referer,
                          const char *user_agent,
                          const char *filename,
                          wb_pkg_proxy_refresh_fn refresh_cb,
                          void *refresh_userdata,
                          char *out_proxy_url,
                          size_t out_proxy_url_sz,
                          char *err,
                          size_t err_sz)
{
    if (!out_proxy_url || out_proxy_url_sz < 64)
    {
        set_err(err, err_sz, "Invalid proxy output buffer");
        return -1;
    }
    out_proxy_url[0] = '\0';

    char norm[2048];
    if (!wb_normalize_download_url(upstream_url, norm, sizeof norm))
    {
        set_err(err, err_sz, "Upstream PKG URL must be an http:// or https:// URL");
        return -1;
    }

    int64_t now = wb_now_sec();
    pthread_mutex_lock(&g_proxy_lock);
    int idx = -1;
    int64_t oldest = INT64_MAX;
    for (int i = 0; i < WB_PKG_PROXY_MAX_SLOTS; i++)
    {
        if (!g_slots[i].in_use || (now - g_slots[i].created_at) > WB_PKG_PROXY_TTL_SEC)
        {
            idx = i;
            break;
        }
        if (g_slots[i].created_at < oldest)
        {
            oldest = g_slots[i].created_at;
            idx = i;
        }
    }
    if (idx < 0)
        idx = 0;

    wb_proxy_slot_t *s = &g_slots[idx];
    memset(s, 0, sizeof *s);
    s->in_use = true;
    generate_token(s->token);
    copy_str(s->url, sizeof s->url, norm);
    if (cookie && *cookie)
        copy_str(s->cookie, sizeof s->cookie, cookie);
    if (referer && *referer)
        copy_str(s->referer, sizeof s->referer, referer);
    copy_str(s->user_agent, sizeof s->user_agent,
             (user_agent && *user_agent) ? user_agent : WB_PKG_PROXY_DEFAULT_UA);
    if (filename && *filename)
        sanitize_disp_filename(filename, s->filename, sizeof s->filename);
    else
    {
        char derived[256] = {0};
        if (wb_http_filename_from_headers(NULL, norm, derived, sizeof derived))
            sanitize_disp_filename(derived, s->filename, sizeof s->filename);
        else
            copy_str(s->filename, sizeof s->filename, "package.pkg");
    }
    s->created_at = now;
    s->refresh_cb = refresh_cb;
    s->refresh_userdata = refresh_userdata;

    uint16_t port = g_proxy_port ? g_proxy_port : WINGS_BACKEND_PORT;
    int n = snprintf(out_proxy_url, out_proxy_url_sz,
                     "http://127.0.0.1:%u%s%s.pkg",
                     (unsigned)port, WB_PKG_PROXY_PREFIX, s->token);
    pthread_mutex_unlock(&g_proxy_lock);

    if (n <= 0 || (size_t)n >= out_proxy_url_sz)
    {
        set_err(err, err_sz, "Proxy URL buffer too small");
        return -1;
    }
    wb_log("info", "pkg-proxy", "Registered loopback proxy for %s", s->filename);
    return 0;
}

static int find_slot_by_token_locked(const char *token)
{
    int64_t now = wb_now_sec();
    for (int i = 0; i < WB_PKG_PROXY_MAX_SLOTS; i++)
    {
        if (!g_slots[i].in_use)
            continue;
        if ((now - g_slots[i].created_at) > WB_PKG_PROXY_TTL_SEC)
        {
            g_slots[i].in_use = false;
            continue;
        }
        if (strcmp(g_slots[i].token, token) == 0)
            return i;
    }
    return -1;
}

static bool refresh_slot_url(const char *token, wb_proxy_slot_t *snap)
{
    if (!snap->refresh_cb)
        return false;
    int64_t now_ms = wb_mono_ms();
    pthread_mutex_lock(&g_proxy_lock);
    int idx = find_slot_by_token_locked(token);
    if (idx < 0)
    {
        pthread_mutex_unlock(&g_proxy_lock);
        return false;
    }
    if (g_slots[idx].last_refresh_ms > 0 &&
        (now_ms - g_slots[idx].last_refresh_ms) < WB_PKG_PROXY_REFRESH_COOLDOWN_MS)
    {
        copy_str(snap->url, sizeof snap->url, g_slots[idx].url);
        copy_str(snap->cookie, sizeof snap->cookie, g_slots[idx].cookie);
        copy_str(snap->referer, sizeof snap->referer, g_slots[idx].referer);
        pthread_mutex_unlock(&g_proxy_lock);
        return true;
    }
    g_slots[idx].last_refresh_ms = now_ms;
    wb_pkg_proxy_refresh_fn fn = g_slots[idx].refresh_cb;
    void *ud = g_slots[idx].refresh_userdata;
    pthread_mutex_unlock(&g_proxy_lock);

    char new_url[2048] = {0};
    char new_cookie[4096] = {0};
    char new_referer[2048] = {0};
    if (fn(ud, new_url, sizeof new_url, new_cookie, sizeof new_cookie,
           new_referer, sizeof new_referer) != 0 || !new_url[0])
    {
        return false;
    }
    char norm[2048];
    if (!wb_normalize_download_url(new_url, norm, sizeof norm))
        return false;

    pthread_mutex_lock(&g_proxy_lock);
    idx = find_slot_by_token_locked(token);
    if (idx >= 0)
    {
        copy_str(g_slots[idx].url, sizeof g_slots[idx].url, norm);
        if (new_cookie[0])
            copy_str(g_slots[idx].cookie, sizeof g_slots[idx].cookie, new_cookie);
        if (new_referer[0])
            copy_str(g_slots[idx].referer, sizeof g_slots[idx].referer, new_referer);
    }
    pthread_mutex_unlock(&g_proxy_lock);

    copy_str(snap->url, sizeof snap->url, norm);
    if (new_cookie[0])
        copy_str(snap->cookie, sizeof snap->cookie, new_cookie);
    if (new_referer[0])
        copy_str(snap->referer, sizeof snap->referer, new_referer);
    wb_log("info", "pkg-proxy", "Refreshed expiring upstream PKG URL mid-stream");
    return true;
}

/* -------------------------------------------------------- upstream probe -- */

typedef struct
{
    int64_t total_bytes;
    bool supports_range;
    char content_disposition[512];
} wb_proxy_probe_t;

static size_t proxy_probe_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}

static void trim_hdr_val(const char *src, size_t len, char *dst, size_t dst_sz)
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

static size_t proxy_probe_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
    wb_proxy_probe_t *p = (wb_proxy_probe_t *)userdata;
    size_t total = size * nitems;
    if (!p || total == 0)
        return total;
    if (total >= 5 && strncasecmp(buf, "HTTP/", 5) == 0)
    {
        p->total_bytes = 0;
        p->supports_range = false;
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
        trim_hdr_val(val, vlen, tmp, sizeof tmp);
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
            trim_hdr_val(val, vlen, tmp, sizeof tmp);
            char *end = NULL;
            long long sz = strtoll(tmp, &end, 10);
            if (end && *end == '\0' && sz >= 0)
                p->total_bytes = (int64_t)sz;
        }
    }
    else if (nlen == 13 && strncasecmp(buf, "Accept-Ranges", 13) == 0)
    {
        char tmp[64];
        trim_hdr_val(val, vlen, tmp, sizeof tmp);
        if (strcasecmp(tmp, "bytes") == 0)
            p->supports_range = true;
    }
    else if (nlen == 19 && strncasecmp(buf, "Content-Disposition", 19) == 0)
    {
        trim_hdr_val(val, vlen, p->content_disposition, sizeof p->content_disposition);
    }
    return total;
}

static int probe_upstream(const char *token, wb_proxy_slot_t *snap)
{
    for (int attempt = 0; attempt < 2; attempt++)
    {
        wb_proxy_probe_t pr;
        memset(&pr, 0, sizeof pr);
        CURL *eh = curl_easy_init();
        if (!eh)
            return -1;
        wb_http_apply_tls(eh);
        curl_easy_setopt(eh, CURLOPT_URL, snap->url);
        curl_easy_setopt(eh, CURLOPT_USERAGENT, snap->user_agent);
        curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
        curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, 10L);
        curl_easy_setopt(eh, CURLOPT_TIMEOUT, 20L);
        curl_easy_setopt(eh, CURLOPT_RANGE, "0-0");
        curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, proxy_probe_write_cb);
        curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, proxy_probe_header_cb);
        curl_easy_setopt(eh, CURLOPT_HEADERDATA, &pr);
        if (snap->cookie[0])
            curl_easy_setopt(eh, CURLOPT_COOKIE, snap->cookie);
        if (snap->referer[0])
            curl_easy_setopt(eh, CURLOPT_REFERER, snap->referer);

        CURLcode rc = curl_easy_perform(eh);
        long code = 0;
        char *eff = NULL;
        if (rc == CURLE_OK)
        {
            curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &code);
            curl_easy_getinfo(eh, CURLINFO_EFFECTIVE_URL, &eff);
        }
        if (rc == CURLE_OK && (code == 200 || code == 206))
        {
            if (code == 206)
                pr.supports_range = true;
            snap->total_bytes = pr.total_bytes;
            snap->supports_range = pr.supports_range;
            snap->probed = true;
            if (eff && *eff && wb_normalize_download_url(eff, snap->url, sizeof snap->url))
            {
                /* keep effective URL */
            }
            if (pr.content_disposition[0])
            {
                char fn[256] = {0};
                if (wb_http_filename_from_headers(pr.content_disposition, snap->url, fn, sizeof fn))
                    sanitize_disp_filename(fn, snap->filename, sizeof snap->filename);
            }
            curl_easy_cleanup(eh);

            pthread_mutex_lock(&g_proxy_lock);
            int idx = find_slot_by_token_locked(token);
            if (idx >= 0)
            {
                g_slots[idx].total_bytes = snap->total_bytes;
                g_slots[idx].supports_range = snap->supports_range;
                g_slots[idx].probed = true;
                copy_str(g_slots[idx].url, sizeof g_slots[idx].url, snap->url);
                copy_str(g_slots[idx].filename, sizeof g_slots[idx].filename, snap->filename);
            }
            pthread_mutex_unlock(&g_proxy_lock);
            return 0;
        }
        curl_easy_cleanup(eh);
        if ((code == 403 || code == 410) && attempt == 0 && refresh_slot_url(token, snap))
            continue;
        return (code >= 400) ? (int)code : 502;
    }
    return 502;
}

/* ----------------------------------------------------------- range parse -- */

/* Returns: 0 = no Range header, 1 = valid range, -1 = unsatisfiable/invalid (416). */
static int parse_range_header(const char *hdr, int64_t total_bytes, int64_t *out_start, int64_t *out_end)
{
    if (!hdr || !*hdr)
        return 0;
    if (strncasecmp(hdr, "bytes=", 6) != 0)
        return -1;
    const char *p = hdr + 6;
    while (*p == ' ' || *p == '\t')
        p++;
    /* Multi-range is not supported; reject cleanly. */
    if (strchr(p, ',') != NULL)
        return -1;
    const char *dash = strchr(p, '-');
    if (!dash)
        return -1;

    if (dash == p)
    {
        /* Suffix range: bytes=-N */
        if (total_bytes <= 0)
            return -1;
        char *ep = NULL;
        long long suffix = strtoll(dash + 1, &ep, 10);
        if (!ep || *ep != '\0' || suffix <= 0)
            return -1;
        int64_t start = (suffix >= total_bytes) ? 0 : (total_bytes - (int64_t)suffix);
        *out_start = start;
        *out_end = total_bytes - 1;
        return 1;
    }

    char *ep = NULL;
    long long start = strtoll(p, &ep, 10);
    if (ep != dash || start < 0)
        return -1;
    if (total_bytes > 0 && start >= total_bytes)
        return -1;

    int64_t end = (total_bytes > 0) ? (total_bytes - 1) : -1;
    if (dash[1] != '\0')
    {
        char *ep2 = NULL;
        long long parsed_end = strtoll(dash + 1, &ep2, 10);
        if (!ep2 || *ep2 != '\0' || parsed_end < start)
            return -1;
        end = (int64_t)parsed_end;
        if (total_bytes > 0 && end >= total_bytes)
            end = total_bytes - 1;
    }
    if (end < 0)
        return -1;
    *out_start = (int64_t)start;
    *out_end = end;
    return 1;
}

/* ------------------------------------------------------ streaming engines -- */

typedef struct
{
    int client_fd;
    bool aborted;
} wb_single_ctx_t;

static size_t single_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    wb_single_ctx_t *ctx = (wb_single_ctx_t *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (ctx->aborted || wb_server_stopping())
    {
        ctx->aborted = true;
        return 0;
    }
    if (!wb_http_send_all(ctx->client_fd, ptr, n))
    {
        ctx->aborted = true;
        return 0;
    }
    return n;
}

static void stream_single(int client_fd, const wb_proxy_slot_t *snap,
                          bool use_range, int64_t start, int64_t end)
{
    CURL *eh = curl_easy_init();
    if (!eh)
        return;
    wb_single_ctx_t ctx = {.client_fd = client_fd, .aborted = false};
    wb_http_apply_tls(eh);
    curl_easy_setopt(eh, CURLOPT_URL, snap->url);
    curl_easy_setopt(eh, CURLOPT_USERAGENT, snap->user_agent);
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(eh, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(eh, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(eh, CURLOPT_SOCKOPTFUNCTION, proxy_sockopt_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, single_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, &ctx);
    if (snap->cookie[0])
        curl_easy_setopt(eh, CURLOPT_COOKIE, snap->cookie);
    if (snap->referer[0])
        curl_easy_setopt(eh, CURLOPT_REFERER, snap->referer);
    if (use_range)
    {
        char rbuf[64];
        snprintf(rbuf, sizeof rbuf, "%lld-%lld", (long long)start, (long long)end);
        curl_easy_setopt(eh, CURLOPT_RANGE, rbuf);
    }
    curl_easy_perform(eh);
    curl_easy_cleanup(eh);
}

typedef enum
{
    PROXY_SLOT_FREE = 0,
    PROXY_SLOT_FETCHING = 1,
    PROXY_SLOT_READY = 2
} wb_win_state_t;

typedef struct
{
    wb_win_state_t state;
    uint8_t *buf;
    size_t len;
    size_t expected;
    int64_t start;
    int64_t end;
    int retries;
    CURL *easy;
} wb_win_slot_t;

static size_t multi_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    wb_win_slot_t *ws = (wb_win_slot_t *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (wb_server_stopping())
        return 0;
    if (ws->len + n > ws->expected)
        return 0;
    memcpy(ws->buf + ws->len, ptr, n);
    ws->len += n;
    return n;
}

static bool start_window_fetch(CURLM *multi, wb_win_slot_t *ws, const wb_proxy_slot_t *snap)
{
    ws->len = 0;
    CURL *eh = curl_easy_init();
    if (!eh)
        return false;
    char rbuf[64];
    snprintf(rbuf, sizeof rbuf, "%lld-%lld", (long long)ws->start, (long long)ws->end);
    wb_http_apply_tls(eh);
    curl_easy_setopt(eh, CURLOPT_URL, snap->url);
    curl_easy_setopt(eh, CURLOPT_USERAGENT, snap->user_agent);
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(eh, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(eh, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(eh, CURLOPT_RANGE, rbuf);
    curl_easy_setopt(eh, CURLOPT_SOCKOPTFUNCTION, proxy_sockopt_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, multi_write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, ws);
    curl_easy_setopt(eh, CURLOPT_PRIVATE, ws);
    if (snap->cookie[0])
        curl_easy_setopt(eh, CURLOPT_COOKIE, snap->cookie);
    if (snap->referer[0])
        curl_easy_setopt(eh, CURLOPT_REFERER, snap->referer);

    if (curl_multi_add_handle(multi, eh) != CURLM_OK)
    {
        curl_easy_cleanup(eh);
        return false;
    }
    ws->easy = eh;
    ws->state = PROXY_SLOT_FETCHING;
    return true;
}

static void stream_range_multi(int client_fd, const char *token, wb_proxy_slot_t *snap,
                               int64_t range_start, int64_t range_end, int max_conns)
{
    if (max_conns < 1)
        max_conns = 1;
    if (max_conns > WB_PKG_PROXY_MAX_CONNS)
        max_conns = WB_PKG_PROXY_MAX_CONNS;

    CURLM *multi = curl_multi_init();
    if (!multi)
    {
        stream_single(client_fd, snap, true, range_start, range_end);
        return;
    }

    wb_win_slot_t win[WB_PKG_PROXY_WINDOW_SLOTS];
    memset(win, 0, sizeof win);
    for (int i = 0; i < WB_PKG_PROXY_WINDOW_SLOTS; i++)
    {
        win[i].buf = malloc(WB_PKG_PROXY_CHUNK_SIZE);
        if (!win[i].buf)
        {
            for (int j = 0; j < i; j++)
                free(win[j].buf);
            curl_multi_cleanup(multi);
            stream_single(client_fd, snap, true, range_start, range_end);
            return;
        }
    }

    int64_t next_send = range_start;
    int64_t next_fetch = range_start;
    int active = 0;
    bool abort_stream = false;

    while (next_send <= range_end && !abort_stream && !wb_server_stopping())
    {
        /* Launch read-ahead range requests up to max_conns and available window slots. */
        while (active < max_conns && next_fetch <= range_end)
        {
            int free_idx = -1;
            for (int i = 0; i < WB_PKG_PROXY_WINDOW_SLOTS; i++)
            {
                if (win[i].state == PROXY_SLOT_FREE)
                {
                    free_idx = i;
                    break;
                }
            }
            if (free_idx < 0)
                break;
            int64_t c_start = next_fetch;
            int64_t c_end = c_start + (int64_t)WB_PKG_PROXY_CHUNK_SIZE - 1;
            if (c_end > range_end)
                c_end = range_end;
            win[free_idx].start = c_start;
            win[free_idx].end = c_end;
            win[free_idx].expected = (size_t)(c_end - c_start + 1);
            win[free_idx].retries = 0;
            if (!start_window_fetch(multi, &win[free_idx], snap))
            {
                abort_stream = true;
                break;
            }
            next_fetch = c_end + 1;
            active++;
        }
        if (abort_stream)
            break;

        int running = 0;
        CURLMcode mc = curl_multi_perform(multi, &running);
        if (mc != CURLM_OK)
        {
            abort_stream = true;
            break;
        }

        int msgs = 0;
        CURLMsg *msg = NULL;
        while ((msg = curl_multi_info_read(multi, &msgs)) != NULL)
        {
            if (msg->msg != CURLMSG_DONE)
                continue;
            CURL *eh = msg->easy_handle;
            wb_win_slot_t *ws = NULL;
            curl_easy_getinfo(eh, CURLINFO_PRIVATE, &ws);
            long code = 0;
            curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &code);
            CURLcode res = msg->data.result;
            curl_multi_remove_handle(multi, eh);
            curl_easy_cleanup(eh);
            if (ws)
                ws->easy = NULL;
            active--;

            if (!ws)
                continue;
            if (res == CURLE_OK && (code == 200 || code == 206) && ws->len == ws->expected)
            {
                ws->state = PROXY_SLOT_READY;
            }
            else
            {
                if (code == 403 || code == 410)
                    refresh_slot_url(token, snap);
                ws->retries++;
                if (ws->retries <= WB_PKG_PROXY_MAX_RETRIES && start_window_fetch(multi, ws, snap))
                {
                    active++;
                }
                else
                {
                    abort_stream = true;
                    break;
                }
            }
        }
        if (abort_stream)
            break;

        /* Flush any contiguous READY chunks in strict byte order. */
        bool flushed_any = false;
        for (;;)
        {
            int ready_idx = -1;
            for (int i = 0; i < WB_PKG_PROXY_WINDOW_SLOTS; i++)
            {
                if (win[i].state == PROXY_SLOT_READY && win[i].start == next_send)
                {
                    ready_idx = i;
                    break;
                }
            }
            if (ready_idx < 0)
                break;
            if (!wb_http_send_all(client_fd, win[ready_idx].buf, win[ready_idx].len))
            {
                abort_stream = true;
                break;
            }
            next_send = win[ready_idx].end + 1;
            win[ready_idx].state = PROXY_SLOT_FREE;
            flushed_any = true;
        }
        if (abort_stream || next_send > range_end)
            break;

        if (!flushed_any && running > 0)
        {
            int numfds = 0;
            curl_multi_wait(multi, NULL, 0, 50, &numfds);
        }
    }

    for (int i = 0; i < WB_PKG_PROXY_WINDOW_SLOTS; i++)
    {
        if (win[i].easy)
        {
            curl_multi_remove_handle(multi, win[i].easy);
            curl_easy_cleanup(win[i].easy);
        }
        free(win[i].buf);
    }
    curl_multi_cleanup(multi);
}

/* ----------------------------------------------------------- HTTP handler -- */

void wb_pkg_proxy_handle_request(const wb_http_req_t *req)
{
    if (!req)
        return;
    int fd = req->fd;
    bool is_head = (strcmp(req->method, "HEAD") == 0);
    bool is_get = (strcmp(req->method, "GET") == 0);
    if (!is_head && !is_get)
    {
        wb_http_send_error(fd, 405, "Method not allowed");
        return;
    }

    size_t prefix_len = strlen(WB_PKG_PROXY_PREFIX);
    if (strncmp(req->path, WB_PKG_PROXY_PREFIX, prefix_len) != 0)
    {
        wb_http_send_error(fd, 404, "Not found");
        return;
    }
    const char *tail = req->path + prefix_len;
    size_t tlen = strlen(tail);
    if (tlen != WB_PKG_PROXY_TOKEN_LEN + 4 || strcasecmp(tail + WB_PKG_PROXY_TOKEN_LEN, ".pkg") != 0)
    {
        wb_http_send_error(fd, 404, "Invalid proxy token");
        return;
    }
    char token[WB_PKG_PROXY_TOKEN_LEN + 1];
    for (size_t i = 0; i < WB_PKG_PROXY_TOKEN_LEN; i++)
    {
        if (!isxdigit((unsigned char)tail[i]))
        {
            wb_http_send_error(fd, 404, "Invalid proxy token");
            return;
        }
        token[i] = (char)tolower((unsigned char)tail[i]);
    }
    token[WB_PKG_PROXY_TOKEN_LEN] = '\0';

    wb_proxy_slot_t snap;
    pthread_mutex_lock(&g_proxy_lock);
    int idx = find_slot_by_token_locked(token);
    if (idx < 0)
    {
        pthread_mutex_unlock(&g_proxy_lock);
        wb_http_send_error(fd, 404, "Proxy token not found or expired");
        return;
    }
    snap = g_slots[idx];
    pthread_mutex_unlock(&g_proxy_lock);

    if (!snap.probed)
    {
        int prc = probe_upstream(token, &snap);
        if (prc != 0)
        {
            wb_http_send_error(fd, (prc >= 400 && prc < 600) ? prc : 502,
                               "Upstream PKG server failed");
            return;
        }
    }

    int64_t r_start = 0;
    int64_t r_end = snap.total_bytes > 0 ? (snap.total_bytes - 1) : -1;
    int rmode = parse_range_header(req->range, snap.total_bytes, &r_start, &r_end);
    if (rmode < 0)
    {
        char head[512];
        int n = snprintf(head, sizeof head,
                         "HTTP/1.1 416 Range Not Satisfiable\r\n"
                         "Content-Range: bytes */%lld\r\n"
                         "Content-Length: 0\r\n"
                         "Cache-Control: no-store\r\n"
                         "Connection: close\r\n\r\n",
                         (long long)(snap.total_bytes > 0 ? snap.total_bytes : 0));
        if (n > 0)
            wb_http_send_all(fd, head, (size_t)n);
        return;
    }

    bool serve_partial = (rmode == 1 && snap.supports_range && snap.total_bytes > 0);
    int64_t body_len = serve_partial ? (r_end - r_start + 1) : snap.total_bytes;

    char head[1024];
    int n = 0;
    if (serve_partial)
    {
        n = snprintf(head, sizeof head,
                     "HTTP/1.1 206 Partial Content\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Range: bytes %lld-%lld/%lld\r\n"
                     "Content-Length: %lld\r\n"
                     "Content-Disposition: attachment; filename=\"%s\"\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     (long long)r_start, (long long)r_end, (long long)snap.total_bytes,
                     (long long)body_len, snap.filename);
    }
    else if (snap.total_bytes > 0)
    {
        n = snprintf(head, sizeof head,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "%s"
                     "Content-Length: %lld\r\n"
                     "Content-Disposition: attachment; filename=\"%s\"\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     snap.supports_range ? "Accept-Ranges: bytes\r\n" : "",
                     (long long)snap.total_bytes, snap.filename);
    }
    else
    {
        n = snprintf(head, sizeof head,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Content-Disposition: attachment; filename=\"%s\"\r\n"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     snap.filename);
    }
    if (n <= 0 || !wb_http_send_all(fd, head, (size_t)n))
        return;
    if (is_head)
        return;

    wb_settings_snapshot_t cfg;
    wb_config_snapshot(&cfg);
    int conns = cfg.download_connections > 0 ? cfg.download_connections : WINGS_BACKEND_DEFAULT_CONNECTIONS;

    if (snap.supports_range && snap.total_bytes > 0)
    {
        int64_t span_start = serve_partial ? r_start : 0;
        int64_t span_end = serve_partial ? r_end : (snap.total_bytes - 1);
        int64_t span_len = span_end - span_start + 1;
        if (conns > 1 && span_len > (int64_t)WB_PKG_PROXY_CHUNK_SIZE)
        {
            stream_range_multi(fd, token, &snap, span_start, span_end, conns);
            return;
        }
        stream_single(fd, &snap, serve_partial, span_start, span_end);
        return;
    }

    stream_single(fd, &snap, false, 0, -1);
}
