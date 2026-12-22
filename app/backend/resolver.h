/* Wings native backend - dynamic hoster resolvers, URL probe, and capture sessions.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_RESOLVER_H
#define WINGS_BACKEND_RESOLVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

typedef struct
{
    char provider_id[32];
    char provider_name[64];
    char download_url[2048];
    char filename[256];
    char cookie[4096];
    char referer[2048];
    char user_agent[512];
} wb_resolved_link_t;

int wb_resolver_init(void);
void wb_resolver_shutdown(void);

/* Returns true if URL matches a built-in dynamic hoster (BuzzHeavier, DataNodes, MediaFire, etc.). */
bool wb_resolver_is_supported_url(const char *url);

/* Synchronously resolve a supported hoster page URL into a direct download URL. */
int wb_resolver_resolve_url(const char *url, const char *cookie, const char *user_agent,
                            wb_resolved_link_t *out, char *err, size_t err_sz);

/* POST /api/resolve/probe */
cJSON *wb_resolver_probe_json(const char *url, int *out_status, char *err, size_t err_sz);

/* POST /api/provider/resolve */
cJSON *wb_resolver_start_provider_session(int64_t package_id, int64_t link_index,
                                          int *out_status, char *err, size_t err_sz);

/* POST /api/browser/open */
cJSON *wb_resolver_browser_open(const char *url, bool guarded,
                                bool has_pkg, int64_t package_id,
                                bool has_link, int64_t link_index,
                                int *out_status, char *err, size_t err_sz);

/* GET /api/browser/capture/status?sessionId=... */
cJSON *wb_resolver_capture_status_json(int64_t session_id, int *out_status, char *err, size_t err_sz);

/* GET /api/browser/capture/active */
cJSON *wb_resolver_capture_active_json(void);

/* POST /api/browser/capture/cancel */
int wb_resolver_capture_cancel(int64_t session_id, char *err, size_t err_sz);

/* POST /api/browser/capture/candidate */
int wb_resolver_capture_submit_candidate(int64_t session_id, const char *url,
                                         uint64_t address, char *err, size_t err_sz);

/* POST /api/browser/capture/auth */
int wb_resolver_capture_store_auth(int64_t session_id, const char *host,
                                   const char *headers, char *err, size_t err_sz);

/* GET /api/browser/capture/auth/status?sessionId=... */
cJSON *wb_resolver_capture_auth_status_json(int64_t session_id, int *out_status,
                                            char *err, size_t err_sz);

/* POST /api/browser/capture/resolve-auth */
cJSON *wb_resolver_capture_resolve_auth_json(int64_t session_id, int *out_status,
                                             char *err, size_t err_sz);

/* GET /api/browser/inject/ping */
cJSON *wb_resolver_inject_ping_json(int64_t session_id, const char *type, const char *url);

#endif /* WINGS_BACKEND_RESOLVER_H */
