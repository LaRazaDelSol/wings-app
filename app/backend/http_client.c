/* Wings native backend - shared libcurl HTTP/HTTPS client.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "http_client.h"
#include "backend.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WB_HTTP_DEFAULT_MAX_BYTES (16u * 1024u * 1024u)
#define WB_HTTP_DEFAULT_UA "Mozilla/5.0 (PlayStation; PlayStation 5/13.00) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Safari/605.1.15"

typedef struct
{
    char *data;
    size_t len;
    size_t cap;
    size_t max_bytes;
    bool overflow;
} wb_buf_t;

typedef struct
{
    wb_http_client_resp_t *resp;
    bool follow_redirects;
} wb_hdr_ctx_t;

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    wb_buf_t *b = (wb_buf_t *)userdata;
    if (size == 0 || nmemb == 0)
        return 0;
    if (nmemb > SIZE_MAX / size)
    {
        b->overflow = true;
        return 0;
    }
    size_t n = size * nmemb;
    if (b->len > b->max_bytes || n > b->max_bytes - b->len)
    {
        b->overflow = true;
        return 0;
    }
    size_t need = b->len + n + 1;
    if (need > b->cap)
    {
        size_t next = b->cap ? b->cap * 2 : 4096;
        while (next < need)
        {
            if (next > SIZE_MAX / 2)
            {
                next = need;
                break;
            }
            next *= 2;
        }
        char *grown = realloc(b->data, next);
        if (!grown)
            return 0;
        b->data = grown;
        b->cap = next;
    }
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

static void copy_trimmed_header(const char *val, size_t val_len, char *dst, size_t dst_sz)
{
    if (!dst || dst_sz == 0)
        return;
    while (val_len > 0 && (*val == ' ' || *val == '\t'))
    {
        val++;
        val_len--;
    }
    while (val_len > 0 && (val[val_len - 1] == '\r' || val[val_len - 1] == '\n' ||
                           val[val_len - 1] == ' ' || val[val_len - 1] == '\t'))
    {
        val_len--;
    }
    if (val_len >= dst_sz)
        val_len = dst_sz - 1;
    memcpy(dst, val, val_len);
    dst[val_len] = '\0';
}

static size_t header_cb(char *buffer, size_t size, size_t nitems, void *userdata)
{
    wb_hdr_ctx_t *ctx = (wb_hdr_ctx_t *)userdata;
    size_t total = size * nitems;
    if (!ctx || !ctx->resp || total == 0)
        return total;

    if (total >= 5 && strncasecmp(buffer, "HTTP/", 5) == 0)
    {
        ctx->resp->content_type[0] = '\0';
        ctx->resp->content_disposition[0] = '\0';
        ctx->resp->content_length = 0;
        ctx->resp->has_content_length = false;
        if (ctx->follow_redirects)
        {
            ctx->resp->location[0] = '\0';
            ctx->resp->hx_redirect[0] = '\0';
        }
        return total;
    }

    char *colon = memchr(buffer, ':', total);
    if (!colon)
        return total;
    size_t name_len = (size_t)(colon - buffer);
    const char *val = colon + 1;
    size_t val_len = total - name_len - 1;

    if (name_len == 8 && strncasecmp(buffer, "Location", 8) == 0)
    {
        copy_trimmed_header(val, val_len, ctx->resp->location, sizeof ctx->resp->location);
    }
    else if (name_len == 11 && strncasecmp(buffer, "HX-Redirect", 11) == 0)
    {
        copy_trimmed_header(val, val_len, ctx->resp->hx_redirect, sizeof ctx->resp->hx_redirect);
    }
    else if (name_len == 12 && strncasecmp(buffer, "Content-Type", 12) == 0)
    {
        copy_trimmed_header(val, val_len, ctx->resp->content_type, sizeof ctx->resp->content_type);
    }
    else if (name_len == 19 && strncasecmp(buffer, "Content-Disposition", 19) == 0)
    {
        copy_trimmed_header(val, val_len, ctx->resp->content_disposition,
                            sizeof ctx->resp->content_disposition);
    }
    else if (name_len == 14 && strncasecmp(buffer, "Content-Length", 14) == 0)
    {
        char tmp[64];
        copy_trimmed_header(val, val_len, tmp, sizeof tmp);
        if (tmp[0] != '\0' && tmp[0] != '-')
        {
            char *end = NULL;
            long long cl = strtoll(tmp, &end, 10);
            if (end && *end == '\0' && cl >= 0)
            {
                ctx->resp->content_length = (int64_t)cl;
                ctx->resp->has_content_length = true;
            }
        }
    }
    return total;
}

void wb_http_apply_tls(void *curl_easy)
{
    CURL *eh = (CURL *)curl_easy;
    if (!eh)
        return;
    curl_easy_setopt(eh, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(eh, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(eh, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(eh, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(eh, CURLOPT_ACCEPT_ENCODING, "");
    const char *pem = wb_ca_bundle_pem();
    size_t pem_len = wb_ca_bundle_len();
    if (pem && pem_len > 0)
    {
        struct curl_blob blob;
        blob.data = (void *)pem;
        blob.len = pem_len;
        blob.flags = CURL_BLOB_COPY;
        curl_easy_setopt(eh, CURLOPT_CAINFO_BLOB, &blob);
    }
}

void wb_http_resp_free(wb_http_client_resp_t *resp)
{
    if (!resp)
        return;
    free(resp->body);
    memset(resp, 0, sizeof *resp);
}

int wb_http_request(const char *url, const wb_http_client_opts_t *opts, wb_http_client_resp_t *out)
{
    if (!out)
        return -1;
    memset(out, 0, sizeof *out);
    if (!url || !*url)
    {
        snprintf(out->error, sizeof out->error, "URL is empty");
        return -1;
    }

    CURL *eh = curl_easy_init();
    if (!eh)
    {
        snprintf(out->error, sizeof out->error, "Could not initialize HTTP client");
        return -1;
    }

    wb_http_client_opts_t def;
    memset(&def, 0, sizeof def);
    def.follow_redirects = true;
    const wb_http_client_opts_t *o = opts ? opts : &def;

    wb_http_apply_tls(eh);
    curl_easy_setopt(eh, CURLOPT_URL, url);
    curl_easy_setopt(eh, CURLOPT_USERAGENT,
                     (o->user_agent && *o->user_agent) ? o->user_agent : WB_HTTP_DEFAULT_UA);
    curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, o->connect_timeout_sec > 0 ? o->connect_timeout_sec : 10L);
    curl_easy_setopt(eh, CURLOPT_TIMEOUT, o->timeout_sec > 0 ? o->timeout_sec : 30L);

    bool follow = o->follow_redirects && !o->capture_location;
    curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, follow ? 1L : 0L);
    if (follow)
        curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);

    if (o->referer && *o->referer)
        curl_easy_setopt(eh, CURLOPT_REFERER, o->referer);
    if (o->cookie && *o->cookie)
        curl_easy_setopt(eh, CURLOPT_COOKIE, o->cookie);

    struct curl_slist *hdrs = NULL;
    if (o->content_type && *o->content_type)
    {
        char ct_line[256];
        snprintf(ct_line, sizeof ct_line, "Content-Type: %s", o->content_type);
        hdrs = curl_slist_append(hdrs, ct_line);
    }
    for (size_t i = 0; i < o->header_count; i++)
    {
        if (o->headers && o->headers[i] && *o->headers[i])
            hdrs = curl_slist_append(hdrs, o->headers[i]);
    }
    if (hdrs)
        curl_easy_setopt(eh, CURLOPT_HTTPHEADER, hdrs);

    if (o->head_only)
    {
        curl_easy_setopt(eh, CURLOPT_NOBODY, 1L);
    }
    else if (o->body != NULL)
    {
        curl_easy_setopt(eh, CURLOPT_POSTFIELDS, o->body);
        curl_easy_setopt(eh, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)o->body_len);
        if (o->method && strcmp(o->method, "POST") != 0)
            curl_easy_setopt(eh, CURLOPT_CUSTOMREQUEST, o->method);
    }
    else if (o->method && *o->method)
    {
        if (strcmp(o->method, "POST") == 0)
        {
            curl_easy_setopt(eh, CURLOPT_POST, 1L);
            curl_easy_setopt(eh, CURLOPT_POSTFIELDSIZE, 0L);
        }
        else if (strcmp(o->method, "GET") != 0)
        {
            curl_easy_setopt(eh, CURLOPT_CUSTOMREQUEST, o->method);
        }
    }

    wb_buf_t buf;
    memset(&buf, 0, sizeof buf);
    buf.max_bytes = o->max_bytes > 0 ? o->max_bytes : WB_HTTP_DEFAULT_MAX_BYTES;

    wb_hdr_ctx_t hctx = {.resp = out, .follow_redirects = follow};
    curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(eh, CURLOPT_WRITEDATA, &buf);
    curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(eh, CURLOPT_HEADERDATA, &hctx);

    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(eh, CURLOPT_ERRORBUFFER, errbuf);

    CURLcode rc = curl_easy_perform(eh);
    if (rc != CURLE_OK)
    {
        if (buf.overflow)
            snprintf(out->error, sizeof out->error, "Response exceeds size limit");
        else if (errbuf[0] != '\0')
            snprintf(out->error, sizeof out->error, "%s", errbuf);
        else
            snprintf(out->error, sizeof out->error, "%s", curl_easy_strerror(rc));
        free(buf.data);
        curl_slist_free_all(hdrs);
        curl_easy_cleanup(eh);
        return -1;
    }

    long code = 0;
    long redirs = 0;
    char *eff = NULL;
    curl_easy_getinfo(eh, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_getinfo(eh, CURLINFO_REDIRECT_COUNT, &redirs);
    curl_easy_getinfo(eh, CURLINFO_EFFECTIVE_URL, &eff);

    out->status = (int)code;
    out->redirect_count = (int)redirs;
    if (eff && *eff)
        snprintf(out->final_url, sizeof out->final_url, "%s", eff);
    else
        snprintf(out->final_url, sizeof out->final_url, "%s", url);

    if (!buf.data)
    {
        buf.data = calloc(1, 1);
        buf.len = 0;
    }
    out->body = buf.data;
    out->body_len = buf.len;

    curl_slist_free_all(hdrs);
    curl_easy_cleanup(eh);
    return 0;
}

char *wb_http_get_text(const char *url, size_t max_bytes, size_t *out_len, char *err, size_t err_sz)
{
    if (out_len)
        *out_len = 0;
    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.follow_redirects = true;
    opts.max_bytes = max_bytes > 0 ? max_bytes : WB_HTTP_DEFAULT_MAX_BYTES;

    wb_http_client_resp_t resp;
    if (wb_http_request(url, &opts, &resp) != 0)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "%s", resp.error[0] ? resp.error : "HTTP request failed");
        wb_http_resp_free(&resp);
        return NULL;
    }
    if (resp.status < 200 || resp.status >= 300)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "HTTP %d", resp.status);
        wb_http_resp_free(&resp);
        return NULL;
    }
    char *body = resp.body;
    size_t len = resp.body_len;
    resp.body = NULL;
    wb_http_resp_free(&resp);
    if (out_len)
        *out_len = len;
    return body;
}

static void strip_dir_components(const char *in, char *out, size_t out_sz)
{
    const char *base = in;
    for (const char *p = in; *p; p++)
    {
        if (*p == '/' || *p == '\\')
            base = p + 1;
    }
    snprintf(out, out_sz, "%s", base);
}

bool wb_http_filename_from_headers(const char *content_disposition, const char *url, char *out, size_t out_sz)
{
    if (!out || out_sz < 2)
        return false;
    out[0] = '\0';

    if (content_disposition && *content_disposition)
    {
        /* Prefer RFC 5987 filename*=UTF-8''... */
        const char *p = content_disposition;
        const char *star = NULL;
        const char *plain = NULL;
        while (*p)
        {
            while (*p == ';' || *p == ' ' || *p == '\t')
                p++;
            if (strncasecmp(p, "filename*=", 10) == 0)
                star = p + 10;
            else if (strncasecmp(p, "filename=", 9) == 0)
                plain = p + 9;
            const char *semi = strchr(p, ';');
            if (!semi)
                break;
            p = semi + 1;
        }
        if (star)
        {
            const char *qq = strstr(star, "''");
            const char *v = qq ? qq + 2 : star;
            const char *end = strchr(v, ';');
            size_t len = end ? (size_t)(end - v) : strlen(v);
            while (len > 0 && (v[len - 1] == ' ' || v[len - 1] == '\t' || v[len - 1] == '"'))
                len--;
            char enc[512];
            if (len >= sizeof enc)
                len = sizeof(enc) - 1;
            memcpy(enc, v, len);
            enc[len] = '\0';
            char dec[512];
            wb_url_decode(enc, dec, sizeof dec);
            char leaf[512];
            strip_dir_components(dec, leaf, sizeof leaf);
            if (wb_valid_filename(leaf))
            {
                snprintf(out, out_sz, "%s", leaf);
                return true;
            }
        }
        if (plain)
        {
            const char *v = plain;
            while (*v == ' ' || *v == '\t')
                v++;
            char raw[512];
            size_t len = 0;
            if (*v == '"')
            {
                v++;
                while (*v && *v != '"' && len + 1 < sizeof raw)
                {
                    if (*v == '\\' && v[1])
                        v++;
                    raw[len++] = *v++;
                }
            }
            else
            {
                while (*v && *v != ';' && len + 1 < sizeof raw)
                    raw[len++] = *v++;
                while (len > 0 && (raw[len - 1] == ' ' || raw[len - 1] == '\t'))
                    len--;
            }
            raw[len] = '\0';
            char leaf[512];
            strip_dir_components(raw, leaf, sizeof leaf);
            if (wb_valid_filename(leaf))
            {
                snprintf(out, out_sz, "%s", leaf);
                return true;
            }
        }
    }

    if (url && *url)
    {
        const char *scheme = strstr(url, "://");
        const char *path = scheme ? strchr(scheme + 3, '/') : strchr(url, '/');
        if (path)
        {
            const char *end = path;
            while (*end && *end != '?' && *end != '#')
                end++;
            while (end > path && end[-1] == '/')
                end--;
            const char *slash = end;
            while (slash > path && slash[-1] != '/')
                slash--;
            size_t len = (size_t)(end - slash);
            if (len > 0)
            {
                char enc[512];
                if (len >= sizeof enc)
                    len = sizeof(enc) - 1;
                memcpy(enc, slash, len);
                enc[len] = '\0';
                char dec[512];
                wb_url_decode(enc, dec, sizeof dec);
                char leaf[512];
                strip_dir_components(dec, leaf, sizeof leaf);
                if (wb_valid_filename(leaf))
                {
                    snprintf(out, out_sz, "%s", leaf);
                    return true;
                }
            }
        }
    }
    return false;
}
