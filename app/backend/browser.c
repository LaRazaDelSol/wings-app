/* Wings native backend - PS5 browser launcher, guard page, and probe ELF helper.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "browser.h"
#include "backend.h"
#include "http_client.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define WB_ELFLDR_PORT 9021
#define WB_PROBE_ELF_MAX_BYTES (4u * 1024u * 1024u)

static pthread_mutex_t g_browser_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t g_browser_port = WINGS_BACKEND_PORT;

static void set_err(char *err, size_t err_sz, const char *msg)
{
    if (err && err_sz > 0)
        snprintf(err, err_sz, "%s", msg ? msg : "");
}

void wb_browser_set_port(uint16_t port)
{
    if (port == 0)
        return;
    pthread_mutex_lock(&g_browser_lock);
    g_browser_port = port;
    pthread_mutex_unlock(&g_browser_lock);
}

uint16_t wb_browser_get_port(void)
{
    pthread_mutex_lock(&g_browser_lock);
    uint16_t p = g_browser_port ? g_browser_port : WINGS_BACKEND_PORT;
    pthread_mutex_unlock(&g_browser_lock);
    return p;
}

static char *url_encode_alloc(const char *src)
{
    static const char hex[] = "0123456789ABCDEF";
    if (!src)
        src = "";
    size_t len = strlen(src);
    char *out = malloc(len * 3 + 1);
    if (!out)
        return NULL;
    size_t w = 0;
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~')
        {
            out[w++] = (char)c;
        }
        else
        {
            out[w++] = '%';
            out[w++] = hex[c >> 4];
            out[w++] = hex[c & 0x0fU];
        }
    }
    out[w] = '\0';
    return out;
}

static char *html_escape_alloc(const char *src)
{
    if (!src)
        src = "";
    size_t len = strlen(src);
    char *out = malloc(len * 6 + 1);
    if (!out)
        return NULL;
    size_t w = 0;
    for (size_t i = 0; i < len; i++)
    {
        switch (src[i])
        {
        case '&':  memcpy(out + w, "&amp;", 5);  w += 5; break;
        case '<':  memcpy(out + w, "&lt;", 4);   w += 4; break;
        case '>':  memcpy(out + w, "&gt;", 4);   w += 4; break;
        case '"':  memcpy(out + w, "&quot;", 6); w += 6; break;
        case '\'': memcpy(out + w, "&#39;", 5);  w += 5; break;
        default:   out[w++] = src[i];            break;
        }
    }
    out[w] = '\0';
    return out;
}

static void extract_host_display(const char *url, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    const char *sep = url ? strstr(url, "://") : NULL;
    if (sep)
    {
        const char *h = sep + 3;
        const char *end = strpbrk(h, "/?#");
        size_t len = end ? (size_t)(end - h) : strlen(h);
        if (len > 0)
        {
            if (len >= out_sz)
                len = out_sz - 1;
            memcpy(out, h, len);
            out[len] = '\0';
            return;
        }
    }
    snprintf(out, out_sz, "unknown");
}

bool wb_browser_build_guard_url(const char *target_url, int64_t session_id,
                                char *out, size_t out_sz)
{
    if (!out || out_sz < 64)
        return false;
    out[0] = '\0';
    char norm[2048];
    if (!wb_normalize_download_url(target_url, norm, sizeof norm))
        return false;
    char *encoded = url_encode_alloc(norm);
    if (!encoded)
        return false;
    uint16_t port = wb_browser_get_port();
    int n = 0;
    if (session_id > 0)
    {
        n = snprintf(out, out_sz,
                     "http://127.0.0.1:%u/api/browser/guard?url=%s&sessionId=%lld",
                     (unsigned)port, encoded, (long long)session_id);
    }
    else
    {
        n = snprintf(out, out_sz,
                     "http://127.0.0.1:%u/api/browser/guard?url=%s",
                     (unsigned)port, encoded);
    }
    free(encoded);
    return n > 0 && (size_t)n < out_sz;
}

/* ---------------------------------------------------- PS5 browser launch -- */

#if defined(__PROSPERO__) && !defined(WINGS_BACKEND_TEST)

int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv,
                             uint32_t flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);

typedef int (*wb_user_service_init_fn)(void *param);
typedef int (*wb_launch_web_browser_fn)(const char *uri, void *param);

static wb_user_service_init_fn p_user_service_init = NULL;
static wb_launch_web_browser_fn p_launch_web_browser = NULL;
static bool g_user_service_ready = false;

static int resolve_browser_syms_locked(char *err, size_t err_sz)
{
    if (!p_user_service_init)
    {
        int h = sceKernelLoadStartModule("/system/common/lib/libSceUserService.sprx",
                                         0, NULL, 0, NULL, NULL);
        if (h < 0)
        {
            snprintf(err, err_sz, "Could not load libSceUserService.sprx: 0x%08x", (unsigned)h);
            return -1;
        }
        void *sym = NULL;
        if (sceKernelDlsym(h, "sceUserServiceInitialize", &sym) != 0 || !sym)
        {
            set_err(err, err_sz, "libSceUserService.sprx is missing sceUserServiceInitialize");
            return -1;
        }
        p_user_service_init = (wb_user_service_init_fn)sym;
    }
    if (!p_launch_web_browser)
    {
        int h = sceKernelLoadStartModule("/system/common/lib/libSceSystemService.sprx",
                                         0, NULL, 0, NULL, NULL);
        if (h < 0)
        {
            snprintf(err, err_sz, "Could not load libSceSystemService.sprx: 0x%08x", (unsigned)h);
            return -1;
        }
        void *sym = NULL;
        if (sceKernelDlsym(h, "sceSystemServiceLaunchWebBrowser", &sym) != 0 || !sym)
        {
            set_err(err, err_sz, "libSceSystemService.sprx is missing sceSystemServiceLaunchWebBrowser");
            return -1;
        }
        p_launch_web_browser = (wb_launch_web_browser_fn)sym;
    }
    if (!g_user_service_ready)
    {
        int rc = p_user_service_init(NULL);
        /* 0x80960003 = SCE_USER_SERVICE_ERROR_ALREADY_INITIALIZED */
        if (rc != 0 && (unsigned)rc != 0x80960003u)
        {
            snprintf(err, err_sz, "sceUserServiceInitialize failed: 0x%08x", (unsigned)rc);
            return -1;
        }
        g_user_service_ready = true;
    }
    return 0;
}

static int launch_uri_platform(const char *uri, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_browser_lock);
    if (resolve_browser_syms_locked(err, err_sz) != 0)
    {
        pthread_mutex_unlock(&g_browser_lock);
        return -1;
    }
    wb_launch_web_browser_fn launch = p_launch_web_browser;
    pthread_mutex_unlock(&g_browser_lock);

    int rc = launch(uri, NULL);
    if (rc != 0)
    {
        snprintf(err, err_sz, "sceSystemServiceLaunchWebBrowser failed: 0x%08x", (unsigned)rc);
        return -1;
    }
    return 0;
}

#else /* host build */

#ifdef WINGS_BACKEND_TEST
static wb_browser_test_hook_t g_browser_test_hook = NULL;
void wb_browser_set_test_hook(wb_browser_test_hook_t hook)
{
    pthread_mutex_lock(&g_browser_lock);
    g_browser_test_hook = hook;
    pthread_mutex_unlock(&g_browser_lock);
}
#endif

static int launch_uri_platform(const char *uri, char *err, size_t err_sz)
{
#ifdef WINGS_BACKEND_TEST
    pthread_mutex_lock(&g_browser_lock);
    wb_browser_test_hook_t hook = g_browser_test_hook;
    pthread_mutex_unlock(&g_browser_lock);
    if (hook)
    {
        int rc = hook(uri);
        if (rc != 0)
        {
            snprintf(err, err_sz, "Browser launch failed: %d", rc);
            return -1;
        }
        return 0;
    }
#else
    (void)uri;
#endif
    set_err(err, err_sz, "PS5 web browser launch is only available on the PS5");
    return -1;
}

#endif

int wb_browser_open_url(const char *target_url, bool guarded, int64_t session_id,
                        char *err, size_t err_sz)
{
    char norm[2048];
    if (!wb_normalize_download_url(target_url, norm, sizeof norm))
    {
        set_err(err, err_sz, "Enter an http:// or https:// URL");
        return -1;
    }

    char open_uri[4096];
    if (guarded)
    {
        if (!wb_browser_build_guard_url(norm, session_id, open_uri, sizeof open_uri))
        {
            set_err(err, err_sz, "Could not build guarded browser URL");
            return -1;
        }
    }
    else
    {
        snprintf(open_uri, sizeof open_uri, "%s", norm);
    }

    int rc = launch_uri_platform(open_uri, err, err_sz);
    if (rc == 0)
    {
        char host[128];
        extract_host_display(norm, host, sizeof host);
        wb_log("info", "browser", "Opened PS5 browser (%s) host=%s session=%lld",
               guarded ? "guarded" : "direct", host, (long long)session_id);
    }
    else
    {
        wb_log("warn", "browser", "Failed to open PS5 browser: %s",
               (err && *err) ? err : "unknown");
    }
    return rc;
}

/* -------------------------------------------------- elfldr probe helper -- */

int wb_browser_spawn_probe_elf(const char *elf_path, char *err, size_t err_sz)
{
    if (!elf_path || !*elf_path)
    {
        set_err(err, err_sz, "Probe ELF path is required");
        return -1;
    }
    size_t elf_len = 0;
    char *elf_data = wb_read_file_bounded(elf_path, WB_PROBE_ELF_MAX_BYTES, &elf_len, err, err_sz);
    if (!elf_data || elf_len == 0)
    {
        free(elf_data);
        if (err && err_sz > 0 && !err[0])
            set_err(err, err_sz, "Probe ELF is empty or unreadable");
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
    {
        snprintf(err, err_sz, "Could not open socket for elfldr: %s", strerror(errno));
        free(elf_data);
        return -1;
    }
    struct timeval tv = {.tv_sec = 5, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(WB_ELFLDR_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0)
    {
        snprintf(err, err_sz, "Could not connect to elfldr on 127.0.0.1:%d: %s",
                 WB_ELFLDR_PORT, strerror(errno));
        close(fd);
        free(elf_data);
        return -1;
    }

    bool sent = wb_http_send_all(fd, elf_data, elf_len);
    close(fd);
    free(elf_data);
    if (!sent)
    {
        set_err(err, err_sz, "Failed to stream probe ELF to elfldr");
        return -1;
    }
    wb_log("info", "browser", "Spawned probe ELF %s (%zu bytes)", elf_path, elf_len);
    return 0;
}

/* ---------------------------------------------------- guard HTTP routes -- */

static const char *http_status_reason(int status)
{
    switch (status)
    {
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 408: return "Request Timeout";
    case 409: return "Conflict";
    case 410: return "Gone";
    case 429: return "Too Many Requests";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default:  return "";
    }
}

static const char kGuardHtmlTemplate[] =
    "<!doctype html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Wings Browser Guard</title>"
    "<style>:root{color-scheme:dark;--bg:#0f0f0f;--surface:#171717;--surface-2:#1d1d1d;--line:#333333;--line-2:#3b4a44;--text:#e5e2e1;--muted:#bacac2;--primary:#00d4aa;--primary-text:#00382b}"
    "*{box-sizing:border-box}html,body{min-height:100vh}body{margin:0;background:var(--bg);color:var(--text);font:14px/1.45 Manrope,\"Avenir Next\",sans-serif;display:flex;flex-direction:column}"
    "header{display:flex;align-items:center;justify-content:space-between;gap:12px;min-height:56px;border-bottom:1px solid var(--line);background:var(--surface);padding:8px 12px}"
    "strong{display:block;font-size:15px}.host{display:block;max-width:54vw;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;color:var(--muted);font-size:12px}"
    ".actions{display:flex;gap:8px;align-items:center}main{position:relative;flex:1;min-height:280px;background:#050505}"
    ".frame-wrap{position:absolute;inset:0}iframe{display:block;width:100%%;height:100%%;border:0;background:#ffffff}"
    "footer{min-height:36px;border-top:1px solid var(--line);padding:8px 12px;color:var(--muted);font-size:12px;background:var(--surface)}"
    ".button{display:inline-flex;align-items:center;min-height:36px;border:1px solid var(--primary);background:var(--primary);color:var(--primary-text);padding:0 12px;text-decoration:none;font-size:12px;font-weight:700;border-radius:6px}"
    ".button.secondary{border-color:var(--line);background:transparent;color:var(--text)}[hidden]{display:none!important}"
    ".fallback{position:absolute;inset:0;display:none;align-items:center;justify-content:center;padding:24px;background:var(--bg)}.fallback.visible{display:flex}"
    ".fallback-panel{width:min(760px,100%%);border:1px solid var(--line);background:var(--surface);border-radius:8px;padding:20px}"
    ".fallback-title{font-size:17px;font-weight:800}.fallback-copy{margin:8px 0 16px;color:var(--muted);max-width:560px}"
    ".meta-row{display:grid;grid-template-columns:64px minmax(0,1fr);gap:8px;border-top:1px solid var(--line);padding:8px 0;font-size:12px}"
    ".meta-key{color:var(--muted)}.meta-value{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}"
    "</style></head><body>"
    "<header><div><strong>Wings browser guard</strong><span class=\"host\">%s</span></div>"
    "<div class=\"actions\"><a class=\"button secondary\" href=\"/\">Wings</a>"
    "<a id=\"openDirect\" class=\"button\" href=\"/api/browser/direct?sessionId=%lld&url=%s\">Open direct</a></div></header>"
    "<main><div id=\"frameWrap\" class=\"frame-wrap\"><iframe id=\"provider\" src=\"%s\" sandbox=\"allow-forms allow-same-origin allow-scripts\" referrerpolicy=\"no-referrer\"></iframe></div>"
    "<section id=\"guardFallback\" class=\"fallback\" aria-live=\"polite\" hidden><div class=\"fallback-panel\">"
    "<div id=\"guardFallbackTitle\" class=\"fallback-title\">Checking provider response...</div>"
    "<div id=\"guardFallbackCopy\" class=\"fallback-copy\">Click the Open direct button in the top right corner to complete verification or continue on the provider site.</div>"
    "<div class=\"meta-row\"><span class=\"meta-key\">Address</span><span id=\"guardFallbackUrl\" class=\"meta-value\">%s</span></div>"
    "<div class=\"meta-row\"><span class=\"meta-key\">Status</span><span id=\"guardFallbackStatus\" class=\"meta-value\">Checking</span></div>"
    "</div></section></main>"
    "<footer>Provider page is contained here. Popup tabs are blocked. If the provider page fails, use Open direct.</footer>"
    "<script>(function(){var sessionId=%lld;var done=false;"
    "function setText(id,v){var el=document.getElementById(id);if(el)el.textContent=v||''}"
    "function showFallback(s){var st=Number(s&&s.status||0);var r=s&&s.reason?String(s.reason):'';"
    "var lbl=st?(String(st)+(r?' '+r:'')):'Unable to check';var u=(s&&(s.finalUrl||s.requestedUrl))||'%s';"
    "setText('guardFallbackTitle',st?'Provider returned HTTP '+st:'Provider check failed');"
    "setText('guardFallbackUrl',u);setText('guardFallbackStatus',lbl);"
    "var fw=document.getElementById('frameWrap');var fb=document.getElementById('guardFallback');"
    "if(fw)fw.hidden=true;if(fb){fb.hidden=false;fb.className='fallback visible'}}"
    "function check(){fetch('/api/browser/guard/status?url=%s',{cache:'no-store'}).then(function(r){return r.json()}).then(function(s){var st=Number(s&&s.status||0);if((s&&s.reachable===false)||(st&&(st<200||st>=300)))showFallback(s)}).catch(function(){})}"
    "setTimeout(check,250);if(!sessionId)return;"
    "function poll(){if(done)return;fetch('/api/browser/capture/status?sessionId='+sessionId,{cache:'no-store'}).then(function(r){return r.json()}).then(function(s){if(s.status==='completed'){done=true;var f=document.getElementById('provider');if(f)f.src='about:blank';setTimeout(function(){location.replace('/')},180);return}if(s.status==='failed'||s.status==='cancelled')return;setTimeout(poll,250)}).catch(function(){setTimeout(poll,500)})}"
    "setTimeout(poll,250);})();</script></body></html>";

void wb_browser_handle_guard(const wb_http_req_t *req)
{
    if (!req)
        return;
    char raw_url[2048] = {0};
    if (!wb_query_param(req->query, "url", raw_url, sizeof raw_url) || !raw_url[0])
    {
        wb_http_send_error(req->fd, 400, "url is required");
        return;
    }
    char norm[2048];
    if (!wb_normalize_download_url(raw_url, norm, sizeof norm))
    {
        wb_http_send_error(req->fd, 400, "Enter an http:// or https:// URL");
        return;
    }
    char sid_str[64] = {0};
    int64_t sid = 0;
    if (wb_query_param(req->query, "sessionId", sid_str, sizeof sid_str))
        sid = strtoll(sid_str, NULL, 10);
    if (sid < 0)
        sid = 0;

    char host[128];
    extract_host_display(norm, host, sizeof host);
    char *host_esc = html_escape_alloc(host);
    char *url_esc = html_escape_alloc(norm);
    char *url_enc = url_encode_alloc(norm);
    if (!host_esc || !url_esc || !url_enc)
    {
        free(host_esc);
        free(url_esc);
        free(url_enc);
        wb_http_send_error(req->fd, 500, "Out of memory");
        return;
    }

    size_t cap = sizeof(kGuardHtmlTemplate) + strlen(host_esc) + strlen(url_esc) * 3 + strlen(url_enc) * 2 + 256;
    char *html = malloc(cap);
    if (!html)
    {
        free(host_esc);
        free(url_esc);
        free(url_enc);
        wb_http_send_error(req->fd, 500, "Out of memory");
        return;
    }

    int n = snprintf(html, cap, kGuardHtmlTemplate,
                     host_esc, (long long)sid, url_enc, url_esc, url_esc,
                     (long long)sid, url_esc, url_enc);
    free(host_esc);
    free(url_esc);
    free(url_enc);
    if (n <= 0 || (size_t)n >= cap)
    {
        free(html);
        wb_http_send_error(req->fd, 500, "Could not render guard page");
        return;
    }
    wb_http_send_raw(req->fd, 200, "text/html; charset=utf-8", html, (size_t)n);
    free(html);
}

void wb_browser_handle_guard_status(const wb_http_req_t *req)
{
    if (!req)
        return;
    char raw_url[2048] = {0};
    if (!wb_query_param(req->query, "url", raw_url, sizeof raw_url) || !raw_url[0])
    {
        wb_http_send_error(req->fd, 400, "url is required");
        return;
    }
    char norm[2048];
    if (!wb_normalize_download_url(raw_url, norm, sizeof norm))
    {
        wb_http_send_error(req->fd, 400, "Enter an http:// or https:// URL");
        return;
    }

    const char *hdrs[1] = {"Accept: text/html,application/xhtml+xml,*/*;q=0.8"};
    wb_http_client_opts_t opts;
    memset(&opts, 0, sizeof opts);
    opts.follow_redirects = true;
    opts.head_only = true;
    opts.timeout_sec = 15;
    opts.user_agent = "wings-dl-guard/0.1";
    opts.headers = hdrs;
    opts.header_count = 1;

    wb_http_client_resp_t resp;
    int rc = wb_http_request(norm, &opts, &resp);
    if (rc != 0 || resp.status == 405 || resp.status == 501)
    {
        wb_http_resp_free(&resp);
        memset(&opts, 0, sizeof opts);
        opts.follow_redirects = true;
        opts.head_only = false;
        opts.max_bytes = 16u * 1024u;
        opts.timeout_sec = 15;
        opts.user_agent = "wings-dl-guard/0.1";
        opts.headers = hdrs;
        opts.header_count = 1;
        rc = wb_http_request(norm, &opts, &resp);
    }

    int status = (rc == 0) ? resp.status : 0;
    bool reachable = (rc == 0 && status > 0);
    bool ok = (reachable && status >= 200 && status < 300);

    cJSON *j = cJSON_CreateObject();
    if (!j)
    {
        wb_http_resp_free(&resp);
        wb_http_send_error(req->fd, 500, "Out of memory");
        return;
    }
    cJSON_AddStringToObject(j, "requestedUrl", norm);
    cJSON_AddStringToObject(j, "finalUrl", (rc == 0 && resp.final_url[0]) ? resp.final_url : norm);
    cJSON_AddBoolToObject(j, "reachable", reachable);
    cJSON_AddBoolToObject(j, "ok", ok);
    cJSON_AddNumberToObject(j, "status", status);
    cJSON_AddStringToObject(j, "reason", http_status_reason(status));
    cJSON_AddStringToObject(j, "error", rc != 0 ? (resp.error[0] ? resp.error : "Probe failed") : "");
    wb_http_resp_free(&resp);
    wb_http_send_json(req->fd, 200, j);
}

void wb_browser_handle_direct(const wb_http_req_t *req)
{
    if (!req)
        return;
    char raw_url[2048] = {0};
    if (!wb_query_param(req->query, "url", raw_url, sizeof raw_url) || !raw_url[0])
    {
        wb_http_send_error(req->fd, 400, "url is required");
        return;
    }
    char norm[2048];
    if (!wb_normalize_download_url(raw_url, norm, sizeof norm))
    {
        wb_http_send_error(req->fd, 400, "Enter an http:// or https:// URL");
        return;
    }
    char sid_str[64] = {0};
    int64_t sid = 0;
    if (wb_query_param(req->query, "sessionId", sid_str, sizeof sid_str))
        sid = strtoll(sid_str, NULL, 10);

    char host[128];
    extract_host_display(norm, host, sizeof host);
    wb_log("info", "browser", "Opening direct provider URL session=%lld host=%s", (long long)sid, host);

    static const char body[] = "<!doctype html><p>Opening provider...</p>";
    char head[2560];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 302 Found\r\n"
                     "Location: %s\r\n"
                     "Content-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Connection: close\r\n\r\n",
                     norm, sizeof(body) - 1);
    if (n > 0 && (size_t)n < sizeof head)
    {
        wb_http_send_all(req->fd, head, (size_t)n);
        wb_http_send_all(req->fd, body, sizeof(body) - 1);
    }
}
