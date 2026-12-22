/* Wings native backend - shared libcurl HTTP/HTTPS client.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_HTTP_CLIENT_H
#define WINGS_BACKEND_HTTP_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct
{
    const char *method;             /* NULL => GET (or POST when body != NULL) */
    const char *body;
    size_t body_len;
    const char *content_type;
    const char *const *headers;     /* Optional extra "Key: Value" headers */
    size_t header_count;
    const char *cookie;
    const char *user_agent;
    const char *referer;
    long timeout_sec;               /* 0 => 30s default */
    long connect_timeout_sec;       /* 0 => 10s default */
    size_t max_bytes;               /* 0 => 16 MiB default */
    bool follow_redirects;
    bool head_only;
    bool capture_location;          /* Capture Location / HX-Redirect without following */
} wb_http_client_opts_t;

typedef struct
{
    int status;
    char *body;
    size_t body_len;
    char final_url[2048];
    char location[2048];
    char hx_redirect[2048];
    char content_type[256];
    char content_disposition[512];
    int64_t content_length;
    bool has_content_length;
    int redirect_count;
    char error[256];
} wb_http_client_resp_t;

/* Configure embedded CA bundle + safe defaults on any CURL easy handle. */
void wb_http_apply_tls(void *curl_easy);

/* Perform an HTTP/HTTPS request. Returns 0 on transport success (check out->status). */
int wb_http_request(const char *url, const wb_http_client_opts_t *opts, wb_http_client_resp_t *out);
void wb_http_resp_free(wb_http_client_resp_t *resp);

/* Convenience GET returning heap-allocated NUL-terminated body on HTTP 2xx, or NULL. */
char *wb_http_get_text(const char *url, size_t max_bytes, size_t *out_len, char *err, size_t err_sz);

/* Extract filename from Content-Disposition or URL path. */
bool wb_http_filename_from_headers(const char *content_disposition, const char *url, char *out, size_t out_sz);

#endif /* WINGS_BACKEND_HTTP_CLIENT_H */
