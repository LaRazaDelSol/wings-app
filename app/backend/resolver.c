/* Wings native backend - dynamic hoster resolvers, URL probe, and capture sessions.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "resolver.h"
#include "backend.h"
#include "browser.h"
#include "catalog.h"
#include "http_client.h"
#include "queue.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#define WB_RESOLVER_UA "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36"
#define WB_MAX_SESSIONS 8

typedef struct
{
    bool in_use;
    bool active;
    bool cancel_requested;
    int64_t session_id;
    int64_t package_id;
    int64_t link_index;
    bool has_pkg;
    wb_package_link_info_t pkg;
    bool guarded;
    char start_url[2048];
    char status[32];
    char message[256];
    bool auth_captured;
    char auth_host[128];
    char auth_headers[4096];
    int pending_candidates;
    int seen_candidates;
    int submitted_candidates;
    int validated_candidates;
    int rejected_candidates;
    int non_download_candidates;
    int download_candidates;
    int dropped_candidates;
    bool probe_started;
    bool probe_failed;
    int64_t queued_job_id;
    char queued_title[256];
    char queued_content_id[32];
    char queued_filename[256];
    bool queued_ok;
} wb_capture_session_t;

static pthread_mutex_t g_res_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_capture_session_t g_sessions[WB_MAX_SESSIONS];
static int64_t g_next_session_id = 1;
static bool g_res_initialized = false;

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

static const char *ci_strstr(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle)
        return NULL;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++)
    {
        if (strncasecmp(p, needle, nlen) == 0)
            return p;
    }
    return NULL;
}

static bool extract_host(const char *url, char *out, size_t out_sz)
{
    if (!url || !out || out_sz < 2)
        return false;
    const char *p = NULL;
    if (strncasecmp(url, "https://", 8) == 0)
        p = url + 8;
    else if (strncasecmp(url, "http://", 7) == 0)
        p = url + 7;
    else
        return false;

    const char *end = p;
    while (*end && *end != '/' && *end != ':' && *end != '?' && *end != '#')
        end++;
    size_t len = (size_t)(end - p);
    if (len == 0 || len >= out_sz)
        return false;
    for (size_t i = 0; i < len; i++)
        out[i] = (char)tolower((unsigned char)p[i]);
    out[len] = '\0';
    return true;
}

static bool extract_origin(const char *url, char *out, size_t out_sz)
{
    if (!url || !out || out_sz < 10)
        return false;
    const char *scheme_end = strstr(url, "://");
    if (!scheme_end)
        return false;
    const char *host_start = scheme_end + 3;
    const char *path_start = strchr(host_start, '/');
    size_t len = path_start ? (size_t)(path_start - url) : strlen(url);
    if (len == 0 || len >= out_sz)
        return false;
    memcpy(out, url, len);
    out[len] = '\0';
    return true;
}

static bool host_is_or_sub(const char *host, const char *domain)
{
    if (!host || !domain)
        return false;
    size_t hlen = strlen(host);
    size_t dlen = strlen(domain);
    if (hlen == dlen)
        return strcasecmp(host, domain) == 0;
    if (hlen > dlen && host[hlen - dlen - 1] == '.')
        return strcasecmp(host + (hlen - dlen), domain) == 0;
    return false;
}

static bool is_http_url(const char *u)
{
    return u && (strncasecmp(u, "http://", 7) == 0 || strncasecmp(u, "https://", 8) == 0);
}

static bool resolve_relative_url(const char *base_url, const char *rel, char *out, size_t out_sz)
{
    if (!rel || !*rel || !out || out_sz < 8)
        return false;
    if (is_http_url(rel))
    {
        copy_str(out, out_sz, rel);
        return true;
    }
    if (strncmp(rel, "//", 2) == 0)
    {
        const char *scheme = (base_url && strncasecmp(base_url, "http://", 7) == 0) ? "http:" : "https:";
        int n = snprintf(out, out_sz, "%s%s", scheme, rel);
        return n > 0 && (size_t)n < out_sz;
    }
    char origin[512];
    if (!extract_origin(base_url, origin, sizeof origin))
        return false;
    if (rel[0] == '/')
    {
        int n = snprintf(out, out_sz, "%s%s", origin, rel);
        return n > 0 && (size_t)n < out_sz;
    }
    const char *last_slash = strrchr(base_url, '/');
    if (last_slash && last_slash > base_url + 8)
    {
        size_t prefix = (size_t)(last_slash - base_url + 1);
        int n = snprintf(out, out_sz, "%.*s%s", (int)prefix, base_url, rel);
        return n > 0 && (size_t)n < out_sz;
    }
    int n = snprintf(out, out_sz, "%s/%s", origin, rel);
    return n > 0 && (size_t)n < out_sz;
}

/* Decode basic HTML entities (&amp;, &quot;, &#x2F;, etc.) in-place. */
static void html_unescape_inplace(char *s)
{
    if (!s)
        return;
    char *r = s;
    char *w = s;
    while (*r)
    {
        if (*r == '&')
        {
            if (strncmp(r, "&amp;", 5) == 0) { *w++ = '&'; r += 5; continue; }
            if (strncmp(r, "&quot;", 6) == 0) { *w++ = '"'; r += 6; continue; }
            if (strncmp(r, "&#39;", 5) == 0 || strncmp(r, "&apos;", 6) == 0)
            {
                *w++ = '\'';
                r += (r[1] == '#') ? 5 : 6;
                continue;
            }
            if (strncmp(r, "&lt;", 4) == 0) { *w++ = '<'; r += 4; continue; }
            if (strncmp(r, "&gt;", 4) == 0) { *w++ = '>'; r += 4; continue; }
        }
        *w++ = *r++;
    }
    *w = '\0';
}

/* Extract attribute value from an HTML tag slice [tag_start, tag_end). */
static bool extract_attr_in_tag(const char *tag_start, const char *tag_end,
                                const char *attr_name, char *out, size_t out_sz)
{
    if (!tag_start || !tag_end || !attr_name || !out || out_sz < 2)
        return false;
    size_t alen = strlen(attr_name);
    const char *p = tag_start;
    while (p < tag_end)
    {
        if ((size_t)(tag_end - p) >= alen + 1 &&
            strncasecmp(p, attr_name, alen) == 0 &&
            (p == tag_start || isspace((unsigned char)p[-1]) || p[-1] == '<'))
        {
            const char *q = p + alen;
            while (q < tag_end && isspace((unsigned char)*q))
                q++;
            if (q < tag_end && *q == '=')
            {
                q++;
                while (q < tag_end && isspace((unsigned char)*q))
                    q++;
                if (q >= tag_end)
                    return false;
                char quote = 0;
                if (*q == '"' || *q == '\'')
                    quote = *q++;
                const char *vstart = q;
                while (q < tag_end)
                {
                    if (quote ? (*q == quote) : (isspace((unsigned char)*q) || *q == '>'))
                        break;
                    q++;
                }
                size_t vlen = (size_t)(q - vstart);
                if (vlen >= out_sz)
                    vlen = out_sz - 1;
                memcpy(out, vstart, vlen);
                out[vlen] = '\0';
                html_unescape_inplace(out);
                return true;
            }
        }
        p++;
    }
    return false;
}

static void extract_html_title(const char *html, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!html)
        return;
    const char *open = ci_strstr(html, "<title");
    if (!open)
        return;
    const char *gt = strchr(open, '>');
    if (!gt)
        return;
    gt++;
    const char *close = ci_strstr(gt, "</title");
    if (!close)
        return;
    size_t len = (size_t)(close - gt);
    if (len >= out_sz)
        len = out_sz - 1;
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < out_sz; i++)
    {
        char c = gt[i];
        if (c == '\r' || c == '\n' || c == '\t')
            c = ' ';
        if (c == ' ' && (j == 0 || out[j - 1] == ' '))
            continue;
        out[j++] = c;
    }
    while (j > 0 && out[j - 1] == ' ')
        j--;
    out[j] = '\0';
    html_unescape_inplace(out);
}

static void url_encode_append(char *dst, size_t dst_sz, size_t *pos, const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!src)
        return;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++)
    {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
        {
            if (*pos + 1 < dst_sz)
                dst[(*pos)++] = (char)c;
        }
        else if (*pos + 3 < dst_sz)
        {
            dst[(*pos)++] = '%';
            dst[(*pos)++] = hex[c >> 4];
            dst[(*pos)++] = hex[c & 0x0f];
        }
    }
    if (*pos < dst_sz)
        dst[*pos] = '\0';
}

static void append_form_kv(char *dst, size_t dst_sz, size_t *pos, const char *key, const char *val)
{
    if (!key || !*key)
        return;
    if (*pos > 0 && *pos + 1 < dst_sz)
        dst[(*pos)++] = '&';
    url_encode_append(dst, dst_sz, pos, key);
    if (*pos + 1 < dst_sz)
        dst[(*pos)++] = '=';
    url_encode_append(dst, dst_sz, pos, val ? val : "");
}

static bool b64_decode(const char *in, char *out, size_t out_sz)
{
    static const int8_t tbl[256] = {
        ['A']=0,['B']=1,['C']=2,['D']=3,['E']=4,['F']=5,['G']=6,['H']=7,['I']=8,['J']=9,
        ['K']=10,['L']=11,['M']=12,['N']=13,['O']=14,['P']=15,['Q']=16,['R']=17,['S']=18,['T']=19,
        ['U']=20,['V']=21,['W']=22,['X']=23,['Y']=24,['Z']=25,
        ['a']=26,['b']=27,['c']=28,['d']=29,['e']=30,['f']=31,['g']=32,['h']=33,['i']=34,['j']=35,
        ['k']=36,['l']=37,['m']=38,['n']=39,['o']=40,['p']=41,['q']=42,['r']=43,['s']=44,['t']=45,
        ['u']=46,['v']=47,['w']=48,['x']=49,['y']=50,['z']=51,
        ['0']=52,['1']=53,['2']=54,['3']=55,['4']=56,['5']=57,['6']=58,['7']=59,['8']=60,['9']=61,
        ['+']=62,['/']=63
    };
    if (!in || !out || out_sz < 2)
        return false;
    size_t w = 0;
    uint32_t acc = 0;
    int bits = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++)
    {
        if (*p == '=' || isspace(*p))
            continue;
        if (*p != 'A' && tbl[*p] == 0)
            return false;
        acc = (acc << 6) | (uint32_t)tbl[*p];
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            if (w + 1 >= out_sz)
                return false;
            out[w++] = (char)((acc >> bits) & 0xffu);
        }
    }
    out[w] = '\0';
    return w > 0;
}

/* ---- Provider: BuzzHeavier ---- */

static int resolve_buzzheavier(const char *url, const char *cookie, const char *ua,
                               wb_resolved_link_t *out, char *err, size_t err_sz)
{
    const char *use_ua = (ua && *ua) ? ua : WB_RESOLVER_UA;
    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.cookie = cookie;
    opts.user_agent = use_ua;
    opts.follow_redirects = true;
    opts.max_bytes = 2u * 1024u * 1024u;

    wb_http_client_resp_t page;
    if (wb_http_request(url, &opts, &page) != 0)
    {
        set_err(err, err_sz, page.error[0] ? page.error : "BuzzHeavier page request failed");
        wb_http_resp_free(&page);
        return -1;
    }
    if (page.status < 200 || page.status >= 300 || !page.body)
    {
        snprintf(err, err_sz, "BuzzHeavier returned HTTP %d", page.status);
        wb_http_resp_free(&page);
        return -1;
    }

    char page_url[2048];
    copy_str(page_url, sizeof page_url, page.final_url[0] ? page.final_url : url);

    /* Find hx-get attribute (preferring one with /download). */
    char hx_get[2048] = {0};
    const char *scan = page.body;
    while ((scan = strchr(scan, '<')) != NULL)
    {
        const char *end = strchr(scan, '>');
        if (!end)
            break;
        char cand[2048];
        if (extract_attr_in_tag(scan, end, "hx-get", cand, sizeof cand) && cand[0])
        {
            if (ci_strstr(cand, "/download") != NULL)
            {
                copy_str(hx_get, sizeof hx_get, cand);
                break;
            }
            if (!hx_get[0])
                copy_str(hx_get, sizeof hx_get, cand);
        }
        scan = end + 1;
    }

    char title[256] = {0};
    extract_html_title(page.body, title, sizeof title);
    wb_http_resp_free(&page);

    if (!hx_get[0])
    {
        /* Fallback: BuzzHeavier standard /download suffix. */
        snprintf(hx_get, sizeof hx_get, "%s/download", page_url);
    }

    char dl_req_url[2048];
    if (!resolve_relative_url(page_url, hx_get, dl_req_url, sizeof dl_req_url))
    {
        set_err(err, err_sz, "BuzzHeavier download link was invalid");
        return -1;
    }

    char hdr_cur[2100];
    snprintf(hdr_cur, sizeof hdr_cur, "HX-Current-URL: %s", page_url);
    const char *extra_hdrs[2] = { "HX-Request: true", hdr_cur };

    wb_http_client_opts_t hx_opts;
    memset(&hx_opts, 0, sizeof hx_opts);
    hx_opts.cookie = cookie;
    hx_opts.user_agent = use_ua;
    hx_opts.referer = page_url;
    hx_opts.headers = extra_hdrs;
    hx_opts.header_count = 2;
    hx_opts.follow_redirects = false;
    hx_opts.capture_location = true;
    hx_opts.max_bytes = 256u * 1024u;

    wb_http_client_resp_t hx_resp;
    if (wb_http_request(dl_req_url, &hx_opts, &hx_resp) != 0)
    {
        set_err(err, err_sz, hx_resp.error[0] ? hx_resp.error : "BuzzHeavier HTMX request failed");
        wb_http_resp_free(&hx_resp);
        return -1;
    }

    const char *target = hx_resp.hx_redirect[0] ? hx_resp.hx_redirect : hx_resp.location;
    char resolved[2048] = {0};
    bool ok = target[0] && resolve_relative_url(dl_req_url, target, resolved, sizeof resolved) && is_http_url(resolved);
    int status = hx_resp.status;
    char cd[512];
    copy_str(cd, sizeof cd, hx_resp.content_disposition);
    wb_http_resp_free(&hx_resp);

    if (!ok)
    {
        snprintf(err, err_sz, "BuzzHeavier did not return a download redirect (HTTP %d)", status);
        return -1;
    }

    copy_str(out->provider_id, sizeof out->provider_id, "buzzheavier");
    copy_str(out->provider_name, sizeof out->provider_name, "BuzzHeavier");
    copy_str(out->download_url, sizeof out->download_url, resolved);
    copy_str(out->referer, sizeof out->referer, page_url);
    copy_str(out->user_agent, sizeof out->user_agent, use_ua);
    if (cookie)
        copy_str(out->cookie, sizeof out->cookie, cookie);
    if (!wb_http_filename_from_headers(cd, resolved, out->filename, sizeof out->filename) && title[0])
        copy_str(out->filename, sizeof out->filename, title);
    wb_log("info", "resolver", "BuzzHeavier resolved file=%s", out->filename);
    return 0;
}

/* ---- Provider: MediaFire ---- */

static int resolve_mediafire(const char *url, const char *cookie, const char *ua,
                             wb_resolved_link_t *out, char *err, size_t err_sz)
{
    const char *use_ua = (ua && *ua) ? ua : WB_RESOLVER_UA;
    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.cookie = cookie;
    opts.user_agent = use_ua;
    opts.follow_redirects = true;
    opts.max_bytes = 2u * 1024u * 1024u;

    wb_http_client_resp_t page;
    if (wb_http_request(url, &opts, &page) != 0)
    {
        set_err(err, err_sz, page.error[0] ? page.error : "MediaFire page request failed");
        wb_http_resp_free(&page);
        return -1;
    }
    if (page.status < 200 || page.status >= 300 || !page.body)
    {
        snprintf(err, err_sz, "MediaFire returned HTTP %d", page.status);
        wb_http_resp_free(&page);
        return -1;
    }

    char direct[2048] = {0};
    const char *scan = page.body;
    while ((scan = strchr(scan, '<')) != NULL)
    {
        const char *end = strchr(scan, '>');
        if (!end)
            break;
        if (strncasecmp(scan, "<a", 2) == 0 && isspace((unsigned char)scan[2]))
        {
            char id[128] = {0};
            char aria[128] = {0};
            extract_attr_in_tag(scan, end, "id", id, sizeof id);
            extract_attr_in_tag(scan, end, "aria-label", aria, sizeof aria);
            if (strcasecmp(id, "downloadButton") == 0 || ci_strstr(aria, "download") != NULL)
            {
                char href[2048] = {0};
                if (extract_attr_in_tag(scan, end, "href", href, sizeof href) && is_http_url(href))
                {
                    copy_str(direct, sizeof direct, href);
                    break;
                }
                char scrambled[2048] = {0};
                if (extract_attr_in_tag(scan, end, "data-scrambled-url", scrambled, sizeof scrambled))
                {
                    char decoded[2048] = {0};
                    if (b64_decode(scrambled, decoded, sizeof decoded) && is_http_url(decoded))
                    {
                        copy_str(direct, sizeof direct, decoded);
                        break;
                    }
                }
            }
        }
        scan = end + 1;
    }

    char page_url[2048];
    copy_str(page_url, sizeof page_url, page.final_url[0] ? page.final_url : url);
    wb_http_resp_free(&page);

    if (!direct[0])
    {
        set_err(err, err_sz, "MediaFire download button was not found");
        return -1;
    }

    copy_str(out->provider_id, sizeof out->provider_id, "mediafire");
    copy_str(out->provider_name, sizeof out->provider_name, "MediaFire");
    copy_str(out->download_url, sizeof out->download_url, direct);
    copy_str(out->referer, sizeof out->referer, page_url);
    copy_str(out->user_agent, sizeof out->user_agent, use_ua);
    if (cookie)
        copy_str(out->cookie, sizeof out->cookie, cookie);
    wb_http_filename_from_headers(NULL, direct, out->filename, sizeof out->filename);
    wb_log("info", "resolver", "MediaFire resolved file=%s", out->filename);
    return 0;
}

/* ---- Provider: DataNodes ---- */

typedef struct
{
    char action[512];
    char op[64];
    char id[128];
    char rand_tok[256];
    char referer[512];
    char method_free[128];
    char method_premium[128];
    char dl[32];
    bool found;
} wb_dn_form_t;

static void parse_datanodes_form(const char *html, wb_dn_form_t *f)
{
    memset(f, 0, sizeof *f);
    if (!html)
        return;
    const char *scan = html;
    while ((scan = strchr(scan, '<')) != NULL)
    {
        const char *end = strchr(scan, '>');
        if (!end)
            break;
        if (strncasecmp(scan, "<form", 5) == 0 && (isspace((unsigned char)scan[5]) || scan[5] == '>'))
        {
            char act[512] = {0};
            if (extract_attr_in_tag(scan, end, "action", act, sizeof act) && act[0])
                copy_str(f->action, sizeof f->action, act);
        }
        else if (strncasecmp(scan, "<input", 6) == 0 || strncasecmp(scan, "<button", 7) == 0)
        {
            char name[128] = {0};
            char val[512] = {0};
            if (extract_attr_in_tag(scan, end, "name", name, sizeof name))
            {
                extract_attr_in_tag(scan, end, "value", val, sizeof val);
                if (strcasecmp(name, "op") == 0) { copy_str(f->op, sizeof f->op, val); f->found = true; }
                else if (strcasecmp(name, "id") == 0) { copy_str(f->id, sizeof f->id, val); f->found = true; }
                else if (strcasecmp(name, "rand") == 0) copy_str(f->rand_tok, sizeof f->rand_tok, val);
                else if (strcasecmp(name, "referer") == 0) copy_str(f->referer, sizeof f->referer, val);
                else if (strcasecmp(name, "method_free") == 0) copy_str(f->method_free, sizeof f->method_free, val);
                else if (strcasecmp(name, "method_premium") == 0) copy_str(f->method_premium, sizeof f->method_premium, val);
                else if (strcasecmp(name, "dl") == 0) copy_str(f->dl, sizeof f->dl, val);
            }
        }
        scan = end + 1;
    }
}

static int resolve_datanodes(const char *url, const char *cookie, const char *ua,
                             wb_resolved_link_t *out, char *err, size_t err_sz)
{
    const char *use_ua = (ua && *ua) ? ua : WB_RESOLVER_UA;
    char origin[256] = {0};
    if (!extract_origin(url, origin, sizeof origin))
    {
        set_err(err, err_sz, "DataNodes URL is invalid");
        return -1;
    }

    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.cookie = cookie;
    opts.user_agent = use_ua;
    opts.follow_redirects = true;
    opts.max_bytes = 2u * 1024u * 1024u;

    wb_http_client_resp_t page;
    if (wb_http_request(url, &opts, &page) != 0)
    {
        set_err(err, err_sz, page.error[0] ? page.error : "DataNodes page request failed");
        wb_http_resp_free(&page);
        return -1;
    }
    if (page.status < 200 || page.status >= 300 || !page.body)
    {
        snprintf(err, err_sz, "DataNodes returned HTTP %d", page.status);
        wb_http_resp_free(&page);
        return -1;
    }

    char page_url[2048];
    copy_str(page_url, sizeof page_url, page.final_url[0] ? page.final_url : url);
    wb_dn_form_t form;
    parse_datanodes_form(page.body, &form);
    wb_http_resp_free(&page);

    if (!form.found || !form.id[0])
    {
        set_err(err, err_sz, "DataNodes download form not found (may require browser verification)");
        return -1;
    }

    char resolved[2048] = {0};
    for (int attempt = 0; attempt < 3; attempt++)
    {
        char post_url[2048];
        if (form.action[0])
        {
            if (!resolve_relative_url(page_url, form.action, post_url, sizeof post_url))
            {
                set_err(err, err_sz, "DataNodes form action URL is invalid");
                return -1;
            }
        }
        else
        {
            snprintf(post_url, sizeof post_url, "%s/download", origin);
        }

        char body[2048] = {0};
        size_t pos = 0;
        append_form_kv(body, sizeof body, &pos, "op", form.op[0] ? form.op : "download2");
        append_form_kv(body, sizeof body, &pos, "id", form.id);
        append_form_kv(body, sizeof body, &pos, "rand", form.rand_tok);
        append_form_kv(body, sizeof body, &pos, "referer", form.referer[0] ? form.referer : page_url);
        append_form_kv(body, sizeof body, &pos, "method_free", form.method_free[0] ? form.method_free : "Free Download >>");
        append_form_kv(body, sizeof body, &pos, "method_premium", form.method_premium);
        append_form_kv(body, sizeof body, &pos, "dl", form.dl[0] ? form.dl : "1");

        char hdr_origin[300];
        snprintf(hdr_origin, sizeof hdr_origin, "Origin: %s", origin);
        const char *extra[1] = { hdr_origin };

        wb_http_client_opts_t popts;
        memset(&popts, 0, sizeof popts);
        popts.method = "POST";
        popts.body = body;
        popts.body_len = pos;
        popts.content_type = "application/x-www-form-urlencoded";
        popts.cookie = cookie;
        popts.user_agent = use_ua;
        popts.referer = page_url;
        popts.headers = extra;
        popts.header_count = 1;
        popts.follow_redirects = false;
        popts.capture_location = true;
        popts.max_bytes = 2u * 1024u * 1024u;

        wb_http_client_resp_t presp;
        if (wb_http_request(post_url, &popts, &presp) != 0)
        {
            set_err(err, err_sz, presp.error[0] ? presp.error : "DataNodes POST failed");
            wb_http_resp_free(&presp);
            return -1;
        }

        if (presp.location[0] && is_http_url(presp.location))
        {
            copy_str(resolved, sizeof resolved, presp.location);
            wb_http_resp_free(&presp);
            break;
        }

        if (presp.body && presp.body_len > 0)
        {
            cJSON *j = cJSON_ParseWithLength(presp.body, presp.body_len);
            if (j)
            {
                const cJSON *u = cJSON_GetObjectItemCaseSensitive(j, "url");
                if (cJSON_IsString(u) && is_http_url(u->valuestring))
                    copy_str(resolved, sizeof resolved, u->valuestring);
                cJSON_Delete(j);
                if (resolved[0])
                {
                    wb_http_resp_free(&presp);
                    break;
                }
            }
            wb_dn_form_t next_form;
            parse_datanodes_form(presp.body, &next_form);
            wb_http_resp_free(&presp);
            if (next_form.found && next_form.id[0])
            {
                form = next_form;
                continue;
            }
        }
        else
        {
            wb_http_resp_free(&presp);
        }
        break;
    }

    if (!resolved[0])
    {
        set_err(err, err_sz, "DataNodes did not return a direct download URL");
        return -1;
    }

    copy_str(out->provider_id, sizeof out->provider_id, "datanodes");
    copy_str(out->provider_name, sizeof out->provider_name, "DataNodes");
    copy_str(out->download_url, sizeof out->download_url, resolved);
    copy_str(out->referer, sizeof out->referer, page_url);
    copy_str(out->user_agent, sizeof out->user_agent, use_ua);
    if (cookie)
        copy_str(out->cookie, sizeof out->cookie, cookie);
    wb_http_filename_from_headers(NULL, resolved, out->filename, sizeof out->filename);
    wb_log("info", "resolver", "DataNodes resolved file=%s", out->filename);
    return 0;
}

/* ---- Provider: Pixeldrain ---- */

static int resolve_pixeldrain(const char *url, wb_resolved_link_t *out, char *err, size_t err_sz)
{
    const char *u = strstr(url, "/u/");
    if (!u)
    {
        set_err(err, err_sz, "Unsupported Pixeldrain URL");
        return -1;
    }
    const char *id = u + 3;
    char fid[64] = {0};
    size_t i = 0;
    while (id[i] && id[i] != '/' && id[i] != '?' && id[i] != '#' && i + 1 < sizeof fid)
    {
        fid[i] = id[i];
        i++;
    }
    if (i == 0)
    {
        set_err(err, err_sz, "Missing Pixeldrain file ID");
        return -1;
    }
    copy_str(out->provider_id, sizeof out->provider_id, "pixeldrain");
    copy_str(out->provider_name, sizeof out->provider_name, "Pixeldrain");
    snprintf(out->download_url, sizeof out->download_url, "https://pixeldrain.com/api/file/%s?download", fid);
    copy_str(out->referer, sizeof out->referer, url);
    copy_str(out->user_agent, sizeof out->user_agent, WB_RESOLVER_UA);
    snprintf(out->filename, sizeof out->filename, "%s", fid);
    return 0;
}

/* ---- Public resolver API ---- */

int wb_resolver_init(void)
{
    pthread_mutex_lock(&g_res_lock);
    memset(g_sessions, 0, sizeof g_sessions);
    g_next_session_id = 1;
    g_res_initialized = true;
    pthread_mutex_unlock(&g_res_lock);
    return 0;
}

void wb_resolver_shutdown(void)
{
    pthread_mutex_lock(&g_res_lock);
    for (int i = 0; i < WB_MAX_SESSIONS; i++)
        g_sessions[i].cancel_requested = true;
    g_res_initialized = false;
    pthread_mutex_unlock(&g_res_lock);
}

bool wb_resolver_is_supported_url(const char *url)
{
    char norm[2048];
    if (!wb_normalize_download_url(url, norm, sizeof norm))
        return false;
    char host[256];
    if (!extract_host(norm, host, sizeof host))
        return false;
    return host_is_or_sub(host, "buzzheavier.com") ||
           host_is_or_sub(host, "bzzhr.co") ||
           host_is_or_sub(host, "bzzhr.to") ||
           host_is_or_sub(host, "datanodes.to") ||
           host_is_or_sub(host, "mediafire.com") ||
           host_is_or_sub(host, "pixeldrain.com");
}

int wb_resolver_resolve_url(const char *url, const char *cookie, const char *user_agent,
                            wb_resolved_link_t *out, char *err, size_t err_sz)
{
    if (!url || !*url || !out)
    {
        set_err(err, err_sz, "Invalid URL");
        return -1;
    }
    memset(out, 0, sizeof *out);
    char norm[2048];
    if (!wb_normalize_download_url(url, norm, sizeof norm))
    {
        set_err(err, err_sz, "Only http:// and https:// URLs are supported");
        return -1;
    }
    char host[256];
    if (!extract_host(norm, host, sizeof host))
    {
        set_err(err, err_sz, "Only http:// and https:// URLs are supported");
        return -1;
    }
    if (host_is_or_sub(host, "buzzheavier.com") || host_is_or_sub(host, "bzzhr.co") || host_is_or_sub(host, "bzzhr.to"))
        return resolve_buzzheavier(norm, cookie, user_agent, out, err, err_sz);
    if (host_is_or_sub(host, "mediafire.com"))
        return resolve_mediafire(norm, cookie, user_agent, out, err, err_sz);
    if (host_is_or_sub(host, "datanodes.to"))
        return resolve_datanodes(norm, cookie, user_agent, out, err, err_sz);
    if (host_is_or_sub(host, "pixeldrain.com"))
        return resolve_pixeldrain(norm, out, err, err_sz);

    set_err(err, err_sz, "URL host is not a built-in dynamic provider");
    return -1;
}

cJSON *wb_resolver_probe_json(const char *url, int *out_status, char *err, size_t err_sz)
{
    if (out_status)
        *out_status = 400;
    char norm_url[2048];
    if (!wb_normalize_download_url(url, norm_url, sizeof norm_url))
    {
        set_err(err, err_sz, "Enter an http:// or https:// URL");
        return NULL;
    }
    url = norm_url;

    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.follow_redirects = true;
    opts.head_only = true;
    opts.timeout_sec = 20;
    opts.user_agent = WB_RESOLVER_UA;

    wb_http_client_resp_t resp;
    int rc = wb_http_request(url, &opts, &resp);
    bool retry_get = (rc != 0 || resp.status == 405 || resp.status == 403 || resp.status == 501);
    if (retry_get)
    {
        wb_http_resp_free(&resp);
        memset(&opts, 0, sizeof opts);
        opts.follow_redirects = true;
        opts.head_only = false;
        opts.max_bytes = 64u * 1024u;
        opts.timeout_sec = 20;
        opts.user_agent = WB_RESOLVER_UA;
        const char *hdrs[1] = { "Range: bytes=0-65535" };
        opts.headers = hdrs;
        opts.header_count = 1;
        rc = wb_http_request(url, &opts, &resp);
    }
    if (rc != 0)
    {
        if (out_status)
            *out_status = 502;
        set_err(err, err_sz, resp.error[0] ? resp.error : "Probe request failed");
        wb_http_resp_free(&resp);
        return NULL;
    }

    bool is_html = ci_strstr(resp.content_type, "text/html") != NULL ||
                   ci_strstr(resp.content_type, "application/xhtml") != NULL;
    bool has_attach = ci_strstr(resp.content_disposition, "attachment") != NULL;
    bool is_download = (resp.status >= 200 && resp.status < 300) && (!is_html || has_attach);
    char filename[256] = {0};
    wb_http_filename_from_headers(resp.content_disposition,
                                  resp.final_url[0] ? resp.final_url : url,
                                  filename, sizeof filename);
    char title[256] = {0};
    if (is_html && resp.body)
        extract_html_title(resp.body, title, sizeof title);

    cJSON *j = cJSON_CreateObject();
    if (!j)
    {
        wb_http_resp_free(&resp);
        if (out_status)
            *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddStringToObject(j, "requestedUrl", url);
    cJSON_AddStringToObject(j, "finalUrl", resp.final_url[0] ? resp.final_url : url);
    cJSON_AddNumberToObject(j, "status", resp.status);
    cJSON_AddStringToObject(j, "contentType", resp.content_type);
    cJSON_AddStringToObject(j, "contentDisposition", resp.content_disposition);
    cJSON_AddStringToObject(j, "fileName", filename);
    cJSON_AddBoolToObject(j, "hasContentLength", resp.has_content_length);
    cJSON_AddNumberToObject(j, "contentLength", (double)resp.content_length);
    cJSON_AddNumberToObject(j, "bodyLength", (double)resp.body_len);
    cJSON_AddStringToObject(j, "htmlTitle", title);
    cJSON_AddBoolToObject(j, "isHtml", is_html);
    cJSON_AddBoolToObject(j, "isDownload", is_download);
    cJSON_AddNumberToObject(j, "redirectCount", resp.redirect_count);

    wb_http_resp_free(&resp);
    if (out_status)
        *out_status = 200;
    return j;
}

/* ---- Async provider resolve / capture sessions ---- */

static wb_capture_session_t *find_session_locked(int64_t sid)
{
    for (int i = 0; i < WB_MAX_SESSIONS; i++)
    {
        if (g_sessions[i].in_use && g_sessions[i].session_id == sid)
            return &g_sessions[i];
    }
    return NULL;
}

static cJSON *session_to_json_locked(const wb_capture_session_t *s)
{
    cJSON *j = cJSON_CreateObject();
    if (!j)
        return NULL;
    if (!s)
    {
        cJSON_AddBoolToObject(j, "active", false);
        cJSON_AddNumberToObject(j, "sessionId", 0);
        cJSON_AddStringToObject(j, "status", "idle");
        cJSON_AddStringToObject(j, "message", "");
        return j;
    }
    cJSON_AddBoolToObject(j, "active", s->active);
    cJSON_AddNumberToObject(j, "sessionId", (double)s->session_id);
    cJSON_AddStringToObject(j, "status", s->status);
    cJSON_AddStringToObject(j, "message", s->message);
    cJSON_AddNumberToObject(j, "packageId", (double)s->package_id);
    cJSON_AddNumberToObject(j, "linkIndex", (double)s->link_index);
    cJSON_AddStringToObject(j, "startUrl", s->start_url);
    cJSON_AddBoolToObject(j, "authCaptured", s->auth_captured);
    cJSON_AddStringToObject(j, "authHost", s->auth_host);
    cJSON_AddNumberToObject(j, "pendingCandidates", s->pending_candidates);
    cJSON_AddNumberToObject(j, "seenCandidates", s->seen_candidates);
    cJSON_AddNumberToObject(j, "submittedCandidates", s->submitted_candidates);
    cJSON_AddNumberToObject(j, "validatedCandidates", s->validated_candidates);
    cJSON_AddNumberToObject(j, "rejectedCandidates", s->rejected_candidates);
    cJSON_AddNumberToObject(j, "nonDownloadCandidates", s->non_download_candidates);
    cJSON_AddNumberToObject(j, "downloadCandidates", s->download_candidates);
    cJSON_AddNumberToObject(j, "droppedCandidates", s->dropped_candidates);
    cJSON_AddBoolToObject(j, "probeStarted", s->probe_started);
    cJSON_AddBoolToObject(j, "probeFailed", s->probe_failed);

    if (s->queued_ok && s->queued_job_id > 0)
    {
        cJSON *dr = cJSON_CreateObject();
        if (dr)
        {
            cJSON_AddBoolToObject(dr, "ok", true);
            cJSON_AddStringToObject(dr, "kind", "queued");
            cJSON_AddBoolToObject(dr, "accepted", true);
            cJSON_AddStringToObject(dr, "title", s->queued_title);
            cJSON_AddStringToObject(dr, "message", "Queued download");
            cJSON_AddStringToObject(dr, "contentId", s->queued_content_id);
            cJSON_AddNumberToObject(dr, "jobId", (double)s->queued_job_id);
            cJSON_AddStringToObject(dr, "fileName", s->queued_filename);
            cJSON_AddItemToObject(j, "dispatchResult", dr);
        }
    }
    return j;
}

typedef struct
{
    int64_t session_id;
    bool has_pkg;
    wb_package_link_info_t pkg;
    char url[2048];
} wb_resolve_task_t;

static void *resolve_worker_thread(void *arg)
{
    wb_resolve_task_t *task = (wb_resolve_task_t *)arg;
    wb_resolved_link_t res;
    char rerr[256] = {0};
    int rc = wb_resolver_resolve_url(task->url, NULL, NULL, &res, rerr, sizeof rerr);

    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = find_session_locked(task->session_id);
    if (!s || s->cancel_requested)
    {
        if (s)
        {
            s->active = false;
            copy_str(s->status, sizeof s->status, "cancelled");
            copy_str(s->message, sizeof s->message, "Cancelled");
        }
        pthread_mutex_unlock(&g_res_lock);
        free(task);
        return NULL;
    }
    pthread_mutex_unlock(&g_res_lock);

    if (rc != 0)
    {
        pthread_mutex_lock(&g_res_lock);
        s = find_session_locked(task->session_id);
        if (s)
        {
            s->active = false;
            copy_str(s->status, sizeof s->status, "failed");
            copy_str(s->message, sizeof s->message, rerr[0] ? rerr : "Could not resolve link");
        }
        pthread_mutex_unlock(&g_res_lock);
        free(task);
        return NULL;
    }

    pthread_mutex_lock(&g_res_lock);
    s = find_session_locked(task->session_id);
    if (s)
    {
        copy_str(s->status, sizeof s->status, "queueing");
        copy_str(s->message, sizeof s->message, "Queueing resolved download...");
    }
    pthread_mutex_unlock(&g_res_lock);

    int64_t job_id = 0;
    char qerr[256] = {0};
    const wb_package_link_info_t *pkg_ptr = task->has_pkg ? &task->pkg : NULL;
    int qrc = wb_queue_enqueue_resolved(pkg_ptr, res.download_url, res.filename,
                                        res.cookie, res.referer, res.user_agent,
                                        task->has_pkg ? task->pkg.size_bytes : 0,
                                        WB_QUEUE_DEBRID_NONE, task->url,
                                        &job_id, qerr, sizeof qerr);

    pthread_mutex_lock(&g_res_lock);
    s = find_session_locked(task->session_id);
    if (s)
    {
        s->active = false;
        if (qrc == 0)
        {
            copy_str(s->status, sizeof s->status, "completed");
            snprintf(s->message, sizeof s->message, "Resolved via %s and queued", res.provider_name);
            s->queued_ok = true;
            s->queued_job_id = job_id;
            copy_str(s->queued_filename, sizeof s->queued_filename, res.filename);
            copy_str(s->queued_title, sizeof s->queued_title,
                     (task->has_pkg && task->pkg.title[0]) ? task->pkg.title : res.filename);
            if (task->has_pkg)
                copy_str(s->queued_content_id, sizeof s->queued_content_id, task->pkg.title_id);
        }
        else
        {
            copy_str(s->status, sizeof s->status, "failed");
            copy_str(s->message, sizeof s->message, qerr[0] ? qerr : "Failed to queue resolved download");
        }
    }
    pthread_mutex_unlock(&g_res_lock);
    free(task);
    return NULL;
}

static cJSON *start_session_internal(const char *url, bool has_pkg, const wb_package_link_info_t *pkg,
                                     int *out_status, char *err, size_t err_sz)
{
    wb_resolve_task_t *task = (wb_resolve_task_t *)calloc(1, sizeof *task);
    if (!task)
    {
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    copy_str(task->url, sizeof task->url, url);
    task->has_pkg = has_pkg;
    if (has_pkg && pkg)
        task->pkg = *pkg;

    pthread_mutex_lock(&g_res_lock);
    int slot = -1;
    for (int i = 0; i < WB_MAX_SESSIONS; i++)
    {
        if (!g_sessions[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        /* Reclaim oldest inactive slot. */
        int64_t oldest_id = INT64_MAX;
        for (int i = 0; i < WB_MAX_SESSIONS; i++)
        {
            if (!g_sessions[i].active && g_sessions[i].session_id < oldest_id)
            {
                oldest_id = g_sessions[i].session_id;
                slot = i;
            }
        }
    }
    if (slot < 0)
    {
        pthread_mutex_unlock(&g_res_lock);
        free(task);
        if (out_status) *out_status = 409;
        set_err(err, err_sz, "Too many active resolver sessions");
        return NULL;
    }

    wb_capture_session_t *s = &g_sessions[slot];
    memset(s, 0, sizeof *s);
    s->in_use = true;
    s->active = true;
    s->session_id = g_next_session_id++;
    s->has_pkg = has_pkg;
    if (has_pkg && pkg)
    {
        s->package_id = pkg->package_id;
        s->link_index = pkg->link_index;
    }
    copy_str(s->start_url, sizeof s->start_url, url);
    copy_str(s->status, sizeof s->status, "priming");
    copy_str(s->message, sizeof s->message, "Resolving dynamic hoster link...");
    extract_host(url, s->auth_host, sizeof s->auth_host);
    int64_t sid = s->session_id;
    task->session_id = sid;
    pthread_mutex_unlock(&g_res_lock);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, resolve_worker_thread, task) != 0)
    {
        pthread_attr_destroy(&attr);
        pthread_mutex_lock(&g_res_lock);
        s = find_session_locked(sid);
        if (s)
        {
            s->active = false;
            copy_str(s->status, sizeof s->status, "failed");
            copy_str(s->message, sizeof s->message, "Could not spawn resolver thread");
        }
        pthread_mutex_unlock(&g_res_lock);
        free(task);
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Could not spawn resolver thread");
        return NULL;
    }
    pthread_attr_destroy(&attr);

    cJSON *j = cJSON_CreateObject();
    if (!j)
    {
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddNumberToObject(j, "sessionId", (double)sid);
    if (out_status) *out_status = 200;
    return j;
}

cJSON *wb_resolver_start_provider_session(int64_t package_id, int64_t link_index,
                                          int *out_status, char *err, size_t err_sz)
{
    wb_package_link_info_t pkg;
    if (!wb_catalog_find_link(package_id, link_index, &pkg))
    {
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Package link not found");
        return NULL;
    }
    char norm_url[2048];
    if (!wb_normalize_download_url(pkg.url, norm_url, sizeof norm_url))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Only http:// and https:// URLs are supported");
        return NULL;
    }
    copy_str(pkg.url, sizeof pkg.url, norm_url);
    return start_session_internal(pkg.url, true, &pkg, out_status, err, err_sz);
}

static void parse_auth_header_block(const char *headers,
                                    char *cookie_out, size_t cookie_sz,
                                    char *ua_out, size_t ua_sz,
                                    char *ref_out, size_t ref_sz)
{
    if (cookie_out && cookie_sz > 0) cookie_out[0] = '\0';
    if (ua_out && ua_sz > 0) ua_out[0] = '\0';
    if (ref_out && ref_sz > 0) ref_out[0] = '\0';
    if (!headers || !*headers)
        return;

    const char *p = headers;
    while (*p)
    {
        const char *eol = strpbrk(p, "\r\n");
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        if (len > 0)
        {
            const char *colon = memchr(p, ':', len);
            if (colon)
            {
                size_t klen = (size_t)(colon - p);
                const char *v = colon + 1;
                size_t vlen = len - klen - 1;
                while (vlen > 0 && (*v == ' ' || *v == '\t')) { v++; vlen--; }
                while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) vlen--;
                if (klen == 6 && strncasecmp(p, "Cookie", 6) == 0 && cookie_out && cookie_sz > 1)
                {
                    size_t cp = vlen < cookie_sz - 1 ? vlen : cookie_sz - 1;
                    memcpy(cookie_out, v, cp);
                    cookie_out[cp] = '\0';
                }
                else if (klen == 10 && strncasecmp(p, "User-Agent", 10) == 0 && ua_out && ua_sz > 1)
                {
                    size_t cp = vlen < ua_sz - 1 ? vlen : ua_sz - 1;
                    memcpy(ua_out, v, cp);
                    ua_out[cp] = '\0';
                }
                else if (klen == 7 && strncasecmp(p, "Referer", 7) == 0 && ref_out && ref_sz > 1)
                {
                    size_t cp = vlen < ref_sz - 1 ? vlen : ref_sz - 1;
                    memcpy(ref_out, v, cp);
                    ref_out[cp] = '\0';
                }
            }
        }
        if (!eol)
            break;
        p = eol + 1;
        while (*p == '\r' || *p == '\n')
            p++;
    }
}

static bool is_noise_candidate_url(const char *url)
{
    char host[256];
    if (!extract_host(url, host, sizeof host))
        return true;
    if (strcmp(host, "localhost") == 0 || strcmp(host, "127.0.0.1") == 0)
    {
        const char *scheme = strstr(url, "://");
        const char *authority = scheme ? scheme + 3 : url;
        const char *path = authority + strcspn(authority, "/?#");
        if (strncmp(path, "/api/", 5) == 0)
            return true;
        const char *colon = memchr(authority, ':', (size_t)(path - authority));
        uint16_t port = colon ? (uint16_t)strtoul(colon + 1, NULL, 10) : 0;
        uint16_t self_port = wb_browser_get_port();
        if (self_port != 0 && port == self_port)
            return true;
    }
    static const char *const kNoiseDomains[] = {
        "google-analytics.com", "googletagmanager.com",
        "doubleclick.net", "googlesyndication.com", "googleadservices.com",
        "facebook.com", "facebook.net", "cloudflareinsights.com",
        "challenges.cloudflare.com", "hcaptcha.com", "recaptcha.net",
        "fonts.googleapis.com", "fonts.gstatic.com", "gravatar.com", "sentry.io"
    };
    for (size_t i = 0; i < sizeof(kNoiseDomains) / sizeof(kNoiseDomains[0]); i++)
    {
        if (host_is_or_sub(host, kNoiseDomains[i]))
            return true;
    }
    size_t path_end = strcspn(url, "?#");
    static const char *const kNoiseExts[] = {
        ".js", ".css", ".png", ".jpg", ".jpeg", ".gif", ".svg",
        ".ico", ".woff", ".woff2", ".ttf", ".map"
    };
    for (size_t i = 0; i < sizeof(kNoiseExts) / sizeof(kNoiseExts[0]); i++)
    {
        size_t elen = strlen(kNoiseExts[i]);
        if (path_end > elen && strncasecmp(url + path_end - elen, kNoiseExts[i], elen) == 0)
            return true;
    }
    return false;
}

static int probe_url_with_auth(const char *url, const char *cookie, const char *ua,
                               const char *referer, wb_http_client_resp_t *out_resp)
{
    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.follow_redirects = true;
    opts.head_only = true;
    opts.timeout_sec = 20;
    opts.user_agent = (ua && *ua) ? ua : WB_RESOLVER_UA;
    opts.cookie = (cookie && *cookie) ? cookie : NULL;
    opts.referer = (referer && *referer) ? referer : NULL;

    int rc = wb_http_request(url, &opts, out_resp);
    bool retry_get = (rc != 0 || out_resp->status == 405 || out_resp->status == 403 || out_resp->status == 501);
    if (retry_get)
    {
        wb_http_resp_free(out_resp);
        memset(&opts, 0, sizeof opts);
        opts.follow_redirects = true;
        opts.head_only = false;
        opts.max_bytes = 64u * 1024u;
        opts.timeout_sec = 20;
        opts.user_agent = (ua && *ua) ? ua : WB_RESOLVER_UA;
        opts.cookie = (cookie && *cookie) ? cookie : NULL;
        opts.referer = (referer && *referer) ? referer : NULL;
        const char *hdrs[1] = { "Range: bytes=0-65535" };
        opts.headers = hdrs;
        opts.header_count = 1;
        rc = wb_http_request(url, &opts, out_resp);
    }
    return rc;
}

static void try_spawn_probe_elf(wb_capture_session_t *s)
{
    const char *candidates[2];
    char data_elf[600];
    snprintf(data_elf, sizeof data_elf, "%s/wings_browser_url_probe_elf.elf", wb_data_dir());
    candidates[0] = "/app0/assets/backend/wings_browser_url_probe_elf.elf";
    candidates[1] = data_elf;
    for (size_t i = 0; i < 2; i++)
    {
        if (access(candidates[i], R_OK) == 0)
        {
            char perr[192] = {0};
            if (wb_browser_spawn_probe_elf(candidates[i], perr, sizeof perr) == 0)
            {
                s->probe_started = true;
                s->probe_failed = false;
            }
            else
            {
                s->probe_failed = true;
                wb_log("warn", "resolver", "Probe ELF spawn skipped: %s", perr);
            }
            return;
        }
    }
}

cJSON *wb_resolver_browser_open(const char *url, bool guarded,
                                bool has_pkg, int64_t package_id,
                                bool has_link, int64_t link_index,
                                int *out_status, char *err, size_t err_sz)
{
    wb_package_link_info_t pkg;
    memset(&pkg, 0, sizeof pkg);
    bool resolved_pkg = false;
    if (has_pkg && has_link)
    {
        resolved_pkg = wb_catalog_find_link(package_id, link_index, &pkg);
        if (!resolved_pkg && (!url || !*url))
        {
            if (out_status) *out_status = 404;
            set_err(err, err_sz, "Package link not found");
            return NULL;
        }
    }
    const char *raw_target = (url && *url) ? url : (resolved_pkg ? pkg.url : NULL);
    char target[2048];
    if (!wb_normalize_download_url(raw_target, target, sizeof target))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Enter an http:// or https:// URL");
        return NULL;
    }

    /* Browser-only open (no package capture): launch PS5 browser directly or guarded. */
    if (!has_pkg)
    {
        char berr[256] = {0};
        if (wb_browser_open_url(target, guarded, 0, berr, sizeof berr) != 0)
        {
            if (out_status) *out_status = 502;
            set_err(err, err_sz, berr[0] ? berr : "Could not open PS5 browser");
            return NULL;
        }
        cJSON *j = cJSON_CreateObject();
        if (!j)
        {
            if (out_status) *out_status = 500;
            set_err(err, err_sz, "Out of memory");
            return NULL;
        }
        cJSON_AddBoolToObject(j, "ok", true);
        cJSON_AddNumberToObject(j, "sessionId", 0);
        cJSON_AddStringToObject(j, "url", target);
        cJSON_AddBoolToObject(j, "guarded", guarded);
        if (out_status) *out_status = 200;
        return j;
    }

    /* Manual browser capture session: allocate slot, launch browser, wait for candidates. */
    pthread_mutex_lock(&g_res_lock);
    int slot = -1;
    for (int i = 0; i < WB_MAX_SESSIONS; i++)
    {
        if (!g_sessions[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        int64_t oldest_id = INT64_MAX;
        for (int i = 0; i < WB_MAX_SESSIONS; i++)
        {
            if (!g_sessions[i].active && g_sessions[i].session_id < oldest_id)
            {
                oldest_id = g_sessions[i].session_id;
                slot = i;
            }
        }
    }
    if (slot < 0)
    {
        pthread_mutex_unlock(&g_res_lock);
        if (out_status) *out_status = 409;
        set_err(err, err_sz, "Too many active capture sessions");
        return NULL;
    }

    wb_capture_session_t *s = &g_sessions[slot];
    memset(s, 0, sizeof *s);
    s->in_use = true;
    s->active = true;
    s->session_id = g_next_session_id++;
    s->has_pkg = resolved_pkg;
    if (resolved_pkg)
    {
        s->pkg = pkg;
        copy_str(s->pkg.url, sizeof s->pkg.url, target);
    }
    s->package_id = package_id;
    s->link_index = has_link ? link_index : 0;
    s->guarded = guarded;
    copy_str(s->start_url, sizeof s->start_url, target);
    copy_str(s->status, sizeof s->status, "watching");
    copy_str(s->message, sizeof s->message, "Waiting for download in PS5 browser...");
    extract_host(target, s->auth_host, sizeof s->auth_host);
    int64_t sid = s->session_id;
    pthread_mutex_unlock(&g_res_lock);

    char berr[256] = {0};
    if (wb_browser_open_url(target, guarded, sid, berr, sizeof berr) != 0)
    {
        pthread_mutex_lock(&g_res_lock);
        s = find_session_locked(sid);
        if (s)
        {
            s->active = false;
            copy_str(s->status, sizeof s->status, "failed");
            copy_str(s->message, sizeof s->message, berr[0] ? berr : "Could not open PS5 browser");
        }
        pthread_mutex_unlock(&g_res_lock);
        if (out_status) *out_status = 502;
        set_err(err, err_sz, berr[0] ? berr : "Could not open PS5 browser");
        return NULL;
    }

    pthread_mutex_lock(&g_res_lock);
    s = find_session_locked(sid);
    if (s)
        try_spawn_probe_elf(s);
    pthread_mutex_unlock(&g_res_lock);

    cJSON *j = cJSON_CreateObject();
    if (!j)
    {
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddBoolToObject(j, "ok", true);
    cJSON_AddNumberToObject(j, "sessionId", (double)sid);
    cJSON_AddStringToObject(j, "status", "watching");
    cJSON_AddStringToObject(j, "url", target);
    cJSON_AddBoolToObject(j, "guarded", guarded);
    if (out_status) *out_status = 200;
    return j;
}

int wb_resolver_capture_submit_candidate(int64_t session_id, const char *url,
                                         uint64_t address, char *err, size_t err_sz)
{
    (void)address;
    char norm[2048];
    if (!wb_normalize_download_url(url, norm, sizeof norm))
    {
        set_err(err, err_sz, "Invalid candidate URL");
        return -1;
    }

    bool has_pkg = false;
    wb_package_link_info_t pkg;
    memset(&pkg, 0, sizeof pkg);
    char start_url[2048] = {0};
    char auth_headers[4096] = {0};

    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = find_session_locked(session_id);
    if (!s || !s->active || strcmp(s->status, "watching") != 0)
    {
        pthread_mutex_unlock(&g_res_lock);
        set_err(err, err_sz, "Capture session is not watching");
        return -1;
    }
    s->seen_candidates++;
    if (is_noise_candidate_url(norm))
    {
        s->rejected_candidates++;
        pthread_mutex_unlock(&g_res_lock);
        return 0;
    }
    s->submitted_candidates++;
    s->pending_candidates++;
    has_pkg = s->has_pkg;
    if (has_pkg)
        pkg = s->pkg;
    copy_str(start_url, sizeof start_url, s->start_url);
    copy_str(auth_headers, sizeof auth_headers, s->auth_headers);
    pthread_mutex_unlock(&g_res_lock);

    char cookie[4096] = {0}, ua[512] = {0}, ref[2048] = {0};
    parse_auth_header_block(auth_headers, cookie, sizeof cookie, ua, sizeof ua, ref, sizeof ref);
    if (!ref[0])
        copy_str(ref, sizeof ref, start_url);

    wb_http_client_resp_t resp;
    int prc = probe_url_with_auth(norm, cookie, ua, ref, &resp);
    bool is_html = (prc == 0) && (ci_strstr(resp.content_type, "text/html") != NULL ||
                                  ci_strstr(resp.content_type, "application/xhtml") != NULL);
    bool has_attach = (prc == 0) && (ci_strstr(resp.content_disposition, "attachment") != NULL);
    bool is_download = (prc == 0) && (resp.status >= 200 && resp.status < 300) && (!is_html || has_attach);
    char final_url[2048] = {0};
    char filename[256] = {0};
    int64_t content_len = 0;
    if (prc == 0)
    {
        copy_str(final_url, sizeof final_url, resp.final_url[0] ? resp.final_url : norm);
        wb_http_filename_from_headers(resp.content_disposition, final_url, filename, sizeof filename);
        if (resp.has_content_length && resp.content_length > 0)
            content_len = resp.content_length;
    }
    wb_http_resp_free(&resp);

    pthread_mutex_lock(&g_res_lock);
    s = find_session_locked(session_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_res_lock);
        return 0;
    }
    if (s->pending_candidates > 0)
        s->pending_candidates--;
    if (!is_download)
    {
        s->non_download_candidates++;
        pthread_mutex_unlock(&g_res_lock);
        return 0;
    }
    s->validated_candidates++;
    s->download_candidates++;
    if (!s->active || strcmp(s->status, "watching") != 0)
    {
        s->dropped_candidates++;
        pthread_mutex_unlock(&g_res_lock);
        return 0;
    }
    copy_str(s->status, sizeof s->status, "queueing");
    copy_str(s->message, sizeof s->message, "Queueing captured download...");
    pthread_mutex_unlock(&g_res_lock);

    int64_t job_id = 0;
    char qerr[256] = {0};
    int qrc = wb_queue_enqueue_resolved(has_pkg ? &pkg : NULL,
                                        final_url[0] ? final_url : norm,
                                        filename[0] ? filename : NULL,
                                        cookie[0] ? cookie : NULL,
                                        ref[0] ? ref : NULL,
                                        ua[0] ? ua : NULL,
                                        content_len > 0 ? content_len : (has_pkg ? pkg.size_bytes : 0),
                                        WB_QUEUE_DEBRID_NONE,
                                        start_url[0] ? start_url : norm,
                                        &job_id, qerr, sizeof qerr);

    pthread_mutex_lock(&g_res_lock);
    s = find_session_locked(session_id);
    if (s)
    {
        s->active = false;
        if (qrc == 0)
        {
            copy_str(s->status, sizeof s->status, "completed");
            copy_str(s->message, sizeof s->message, "Captured download queued");
            s->queued_ok = true;
            s->queued_job_id = job_id;
            copy_str(s->queued_filename, sizeof s->queued_filename, filename);
            copy_str(s->queued_title, sizeof s->queued_title,
                     (has_pkg && pkg.title[0]) ? pkg.title : filename);
            if (has_pkg)
                copy_str(s->queued_content_id, sizeof s->queued_content_id, pkg.title_id);
        }
        else
        {
            copy_str(s->status, sizeof s->status, "failed");
            copy_str(s->message, sizeof s->message, qerr[0] ? qerr : "Failed to queue captured download");
        }
    }
    pthread_mutex_unlock(&g_res_lock);
    return 0;
}

int wb_resolver_capture_store_auth(int64_t session_id, const char *host,
                                   const char *headers, char *err, size_t err_sz)
{
    if (!host || !*host || !headers || !*headers)
    {
        set_err(err, err_sz, "host and headers are required");
        return -1;
    }
    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = find_session_locked(session_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_res_lock);
        set_err(err, err_sz, "Capture session not found");
        return -1;
    }
    s->auth_captured = true;
    copy_str(s->auth_host, sizeof s->auth_host, host);
    copy_str(s->auth_headers, sizeof s->auth_headers, headers);
    pthread_mutex_unlock(&g_res_lock);
    wb_log("info", "resolver", "Captured browser auth for session=%lld host=%s",
           (long long)session_id, host);
    return 0;
}

cJSON *wb_resolver_capture_auth_status_json(int64_t session_id, int *out_status,
                                            char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = NULL;
    if (session_id > 0)
    {
        s = find_session_locked(session_id);
    }
    else
    {
        for (int i = 0; i < WB_MAX_SESSIONS; i++)
        {
            if (g_sessions[i].in_use && g_sessions[i].active)
            {
                s = &g_sessions[i];
                break;
            }
        }
    }
    if (!s)
    {
        pthread_mutex_unlock(&g_res_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Capture session not found");
        return NULL;
    }
    cJSON *j = cJSON_CreateObject();
    if (j)
    {
        cJSON_AddNumberToObject(j, "sessionId", (double)s->session_id);
        cJSON_AddBoolToObject(j, "active", s->active);
        cJSON_AddStringToObject(j, "status", s->status);
        cJSON_AddBoolToObject(j, "authCaptured", s->auth_captured);
        cJSON_AddStringToObject(j, "authHost", s->auth_host);
        cJSON_AddStringToObject(j, "startUrl", s->start_url);
    }
    pthread_mutex_unlock(&g_res_lock);
    if (out_status) *out_status = j ? 200 : 500;
    return j;
}

cJSON *wb_resolver_capture_resolve_auth_json(int64_t session_id, int *out_status,
                                             char *err, size_t err_sz)
{
    char start_url[2048] = {0};
    char auth_host[128] = {0};
    char auth_headers[4096] = {0};

    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = find_session_locked(session_id);
    if (!s || !s->auth_captured || !s->auth_headers[0])
    {
        pthread_mutex_unlock(&g_res_lock);
        if (out_status) *out_status = 409;
        set_err(err, err_sz, "No captured auth headers for this session");
        return NULL;
    }
    copy_str(start_url, sizeof start_url, s->start_url);
    copy_str(auth_host, sizeof auth_host, s->auth_host);
    copy_str(auth_headers, sizeof auth_headers, s->auth_headers);
    pthread_mutex_unlock(&g_res_lock);

    char cookie[4096] = {0}, ua[512] = {0}, ref[2048] = {0};
    parse_auth_header_block(auth_headers, cookie, sizeof cookie, ua, sizeof ua, ref, sizeof ref);

    wb_http_client_resp_t resp;
    if (probe_url_with_auth(start_url, cookie, ua, ref, &resp) != 0)
    {
        if (out_status) *out_status = 502;
        set_err(err, err_sz, resp.error[0] ? resp.error : "Auth replay probe failed");
        wb_http_resp_free(&resp);
        return NULL;
    }

    bool is_html = ci_strstr(resp.content_type, "text/html") != NULL ||
                   ci_strstr(resp.content_type, "application/xhtml") != NULL;
    bool has_attach = ci_strstr(resp.content_disposition, "attachment") != NULL;
    bool is_download = (resp.status >= 200 && resp.status < 300) && (!is_html || has_attach);
    char filename[256] = {0};
    wb_http_filename_from_headers(resp.content_disposition,
                                  resp.final_url[0] ? resp.final_url : start_url,
                                  filename, sizeof filename);
    char title[256] = {0};
    if (is_html && resp.body)
        extract_html_title(resp.body, title, sizeof title);

    cJSON *j = cJSON_CreateObject();
    if (!j)
    {
        wb_http_resp_free(&resp);
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddBoolToObject(j, "authUsed", true);
    cJSON_AddNumberToObject(j, "sessionId", (double)session_id);
    cJSON_AddStringToObject(j, "authHost", auth_host);
    cJSON_AddStringToObject(j, "startUrl", start_url);
    cJSON_AddStringToObject(j, "requestedUrl", start_url);
    cJSON_AddStringToObject(j, "finalUrl", resp.final_url[0] ? resp.final_url : start_url);
    cJSON_AddNumberToObject(j, "status", resp.status);
    cJSON_AddStringToObject(j, "contentType", resp.content_type);
    cJSON_AddStringToObject(j, "contentDisposition", resp.content_disposition);
    cJSON_AddStringToObject(j, "fileName", filename);
    cJSON_AddBoolToObject(j, "hasContentLength", resp.has_content_length);
    cJSON_AddNumberToObject(j, "contentLength", (double)resp.content_length);
    cJSON_AddNumberToObject(j, "bodyLength", (double)resp.body_len);
    cJSON_AddStringToObject(j, "htmlTitle", title);
    cJSON_AddBoolToObject(j, "isHtml", is_html);
    cJSON_AddBoolToObject(j, "isDownload", is_download);
    cJSON_AddNumberToObject(j, "redirectCount", resp.redirect_count);
    wb_http_resp_free(&resp);
    if (out_status) *out_status = 200;
    return j;
}

cJSON *wb_resolver_inject_ping_json(int64_t session_id, const char *type, const char *url)
{
    const char *kind = (type && *type) ? type : "ping";
    wb_log("info", "browser-inject", "ping type=%s session=%lld", kind, (long long)session_id);
    if (session_id > 0 && url && *url &&
        (strcmp(kind, "click") == 0 || strcmp(kind, "form") == 0 || strcmp(kind, "open") == 0))
    {
        char ignore[192] = {0};
        wb_resolver_capture_submit_candidate(session_id, url, 0, ignore, sizeof ignore);
    }
    cJSON *j = cJSON_CreateObject();
    if (j)
        cJSON_AddBoolToObject(j, "ok", true);
    return j;
}

cJSON *wb_resolver_capture_status_json(int64_t session_id, int *out_status, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = find_session_locked(session_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_res_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Capture session not found");
        return NULL;
    }
    cJSON *j = session_to_json_locked(s);
    pthread_mutex_unlock(&g_res_lock);
    if (out_status) *out_status = j ? 200 : 500;
    return j;
}

cJSON *wb_resolver_capture_active_json(void)
{
    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *active = NULL;
    for (int i = 0; i < WB_MAX_SESSIONS; i++)
    {
        if (g_sessions[i].in_use && g_sessions[i].active)
        {
            active = &g_sessions[i];
            break;
        }
    }
    cJSON *j = session_to_json_locked(active);
    pthread_mutex_unlock(&g_res_lock);
    return j;
}

int wb_resolver_capture_cancel(int64_t session_id, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_res_lock);
    wb_capture_session_t *s = find_session_locked(session_id);
    if (!s)
    {
        pthread_mutex_unlock(&g_res_lock);
        set_err(err, err_sz, "Capture session not found");
        return -1;
    }
    s->cancel_requested = true;
    s->active = false;
    copy_str(s->status, sizeof s->status, "cancelled");
    copy_str(s->message, sizeof s->message, "Cancelled by user");
    pthread_mutex_unlock(&g_res_lock);
    return 0;
}
