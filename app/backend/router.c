/* Wings native backend - HTTP route dispatcher.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "router.h"
#include "appdb.h"
#include "backend.h"
#include "browser.h"
#include "catalog.h"
#include "config.h"
#include "debrid.h"
#include "files.h"
#include "mounts.h"
#include "pkg_proxy.h"
#include "queue.h"
#include "resolver.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static cJSON *parse_json_object_body(const wb_http_req_t *req, bool allow_empty)
{
    if (!req->body || req->body_len == 0)
        return allow_empty ? cJSON_CreateObject() : NULL;
    cJSON *root = cJSON_ParseWithLength(req->body, req->body_len);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static const char *json_str(const cJSON *obj, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}

static bool json_i64(const cJSON *obj, const char *key, int64_t *out)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!cJSON_IsNumber(it))
        return false;
    if (out)
        *out = (int64_t)it->valuedouble;
    return true;
}

static void send_ok_json(int fd)
{
    cJSON *o = cJSON_CreateObject();
    if (o)
        cJSON_AddBoolToObject(o, "ok", true);
    wb_http_send_json(fd, 200, o);
}

static void send_result_or_error(int fd, cJSON *obj, int status, const char *err)
{
    if (obj)
        wb_http_send_json(fd, status > 0 ? status : 200, obj);
    else
        wb_http_send_error(fd, status >= 400 ? status : 500,
                           (err && *err) ? err : "Request failed");
}

void wb_router_handle(const wb_http_req_t *req)
{
    if (!req)
        return;
    const bool is_get = strcmp(req->method, "GET") == 0;
    const bool is_head = strcmp(req->method, "HEAD") == 0;
    const bool is_post = strcmp(req->method, "POST") == 0;
    const bool is_put = strcmp(req->method, "PUT") == 0;
    const char *path = req->path;
    int fd = req->fd;

    /* -------------------------------------------------- native PKG proxy -- */
    if ((is_get || is_head) && strncmp(path, "/api/native-pkg/proxy/", 22) == 0)
    {
        wb_pkg_proxy_handle_request(req);
        return;
    }

    /* ---------------------------------------------------- health / system -- */
    if (is_get && strcmp(path, "/api/health") == 0)
    {
        cJSON *o = cJSON_CreateObject();
        if (o)
        {
            cJSON_AddStringToObject(o, "status", "running");
            cJSON_AddNumberToObject(o, "port", WINGS_BACKEND_PORT);
            cJSON_AddBoolToObject(o, "downloadOnly", false);
            cJSON_AddBoolToObject(o, "nativePkgHandoff", true);
            cJSON_AddStringToObject(o, "version", WINGS_BACKEND_VERSION);
            cJSON_AddStringToObject(o, "build", WINGS_BACKEND_BUILD);
            cJSON_AddStringToObject(o, "backend", "wings");
        }
        wb_http_send_json(fd, 200, o);
        return;
    }
    if (is_post && strcmp(path, "/api/shutdown") == 0)
    {
        cJSON *o = cJSON_CreateObject();
        if (o)
            cJSON_AddBoolToObject(o, "stopping", true);
        wb_http_send_json(fd, 200, o);
        wb_server_request_stop();
        return;
    }

    /* ----------------------------------------------------------- settings -- */
    if (is_get && strcmp(path, "/api/settings") == 0)
    {
        wb_debrid_ensure_fresh();
        wb_http_send_json(fd, 200, wb_config_settings_json());
        return;
    }
    if (is_post && strcmp(path, "/api/settings") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        if (!body)
        {
            wb_http_send_error(fd, 400, "Request body must be a JSON object");
            return;
        }
        char err[256] = {0};
        int rc = wb_config_apply_json(body, err, sizeof err);
        cJSON_Delete(body);
        if (rc != 0)
            wb_http_send_error(fd, 400, err[0] ? err : "Invalid settings");
        else
            wb_http_send_json(fd, 200, wb_config_settings_json());
        return;
    }

    /* ------------------------------------------------------------- mounts -- */
    if (is_get && strcmp(path, "/api/mounts") == 0)
    {
        wb_http_send_json(fd, 200, wb_mounts_json("mounts"));
        return;
    }
    if (is_get && strcmp(path, "/api/browse") == 0)
    {
        char raw_path[1024] = "/";
        wb_query_param(req->query, "path", raw_path, sizeof raw_path);
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_browse_json(raw_path, false, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/mkdir") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        if (!body)
        {
            wb_http_send_error(fd, 400, "Request body must be a JSON object");
            return;
        }
        const char *p = json_str(body, "path");
        char norm[1024];
        if (!p || !*p || !wb_normalize_path(p, norm, sizeof norm))
        {
            cJSON_Delete(body);
            wb_http_send_error(fd, 400, "Invalid directory path");
            return;
        }
        cJSON_Delete(body);
        if (wb_mkdir_p(norm, 0755) != 0)
        {
            wb_http_send_error(fd, 500, strerror(errno));
            return;
        }
        cJSON *o = cJSON_CreateObject();
        if (o)
        {
            cJSON_AddBoolToObject(o, "ok", true);
            cJSON_AddStringToObject(o, "path", norm);
        }
        wb_http_send_json(fd, 200, o);
        return;
    }

    /* --------------------------------------------------------------- logs -- */
    if (is_get && strcmp(path, "/api/logs") == 0)
    {
        char since_str[64] = {0};
        int64_t since = 0;
        if (wb_query_param(req->query, "since", since_str, sizeof since_str))
            since = strtoll(since_str, NULL, 10);
        wb_http_send_json(fd, 200, wb_log_snapshot_json(since));
        return;
    }
    if (is_post && strcmp(path, "/api/logs/clear") == 0)
    {
        wb_log_clear();
        send_ok_json(fd);
        return;
    }
    if (is_post && strcmp(path, "/api/client-log") == 0)
    {
        cJSON *body = parse_json_object_body(req, true);
        if (body)
        {
            const char *lvl = json_str(body, "level");
            const char *src = json_str(body, "source");
            const char *msg = json_str(body, "message");
            const char *det = json_str(body, "detail");
            if (det && *det)
                wb_log(lvl ? lvl : "info", src ? src : "frontend", "%s (%s)", msg ? msg : "", det);
            else
                wb_log(lvl ? lvl : "info", src ? src : "frontend", "%s", msg ? msg : "");
            cJSON_Delete(body);
        }
        send_ok_json(fd);
        return;
    }

    /* ------------------------------------------------------------ catalog -- */
    if (is_get && strcmp(path, "/api/sources") == 0)
    {
        wb_http_send_json(fd, 200, wb_catalog_sources_json());
        return;
    }
    if (is_post && strcmp(path, "/api/sources/url") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        const char *url = body ? json_str(body, "url") : NULL;
        char err[256] = {0};
        int rc = (url && *url) ? wb_catalog_add_url(url, err, sizeof err) : -1;
        cJSON_Delete(body);
        if (rc != 0)
            wb_http_send_error(fd, 400, err[0] ? err : "Could not add source URL");
        else
            wb_http_send_json(fd, 200, wb_catalog_sources_json());
        return;
    }
    if (is_post && strcmp(path, "/api/sources/upload") == 0)
    {
        char err[256] = {0};
        if (wb_catalog_upload_json(req->body, req->body_len, err, sizeof err) != 0)
            wb_http_send_error(fd, 400, err[0] ? err : "Invalid catalog JSON");
        else
            wb_http_send_json(fd, 200, wb_catalog_sources_json());
        return;
    }
    if (is_post && strcmp(path, "/api/sources/delete") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t sid = 0;
        bool ok = body && json_i64(body, "sourceId", &sid);
        cJSON_Delete(body);
        char err[256] = {0};
        if (!ok || wb_catalog_delete_source(sid, err, sizeof err) != 0)
            wb_http_send_error(fd, 400, err[0] ? err : "Could not delete source");
        else
            wb_http_send_json(fd, 200, wb_catalog_sources_json());
        return;
    }
    if (is_post && strcmp(path, "/api/sources/refresh") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t sid = 0;
        bool ok = body && json_i64(body, "sourceId", &sid);
        cJSON_Delete(body);
        char err[256] = {0};
        if (!ok || wb_catalog_refresh_source(sid, err, sizeof err) != 0)
            wb_http_send_error(fd, 502, err[0] ? err : "Could not refresh source");
        else
            wb_http_send_json(fd, 200, wb_catalog_sources_json());
        return;
    }
    if (is_post && strcmp(path, "/api/sources/enabled") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t sid = 0;
        bool ok = body && json_i64(body, "sourceId", &sid);
        bool en = body && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "enabled"));
        cJSON_Delete(body);
        char err[256] = {0};
        if (!ok || wb_catalog_set_enabled(sid, en, err, sizeof err) != 0)
            wb_http_send_error(fd, 400, err[0] ? err : "Could not update source");
        else
            wb_http_send_json(fd, 200, wb_catalog_sources_json());
        return;
    }
    if (is_get && strcmp(path, "/api/default-sources") == 0)
    {
        char ref_str[16] = {0};
        bool force = wb_query_param(req->query, "refresh", ref_str, sizeof ref_str) &&
                     (strcmp(ref_str, "1") == 0 || strcmp(ref_str, "true") == 0);
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_catalog_default_sources_json(force, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/default-sources/apply") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        if (!body)
        {
            wb_http_send_error(fd, 400, "Request body must be a JSON object");
            return;
        }
        int64_t rev = 0;
        json_i64(body, "revision", &rev);
        const cJSON *sel = cJSON_GetObjectItemCaseSensitive(body, "selectedIds");
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_catalog_apply_default_sources(rev, sel, &status, err, sizeof err);
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/default-sources/seen") == 0)
    {
        wb_catalog_mark_default_sources_seen();
        send_ok_json(fd);
        return;
    }
    if (is_get && strcmp(path, "/api/library") == 0)
    {
        size_t len = 0;
        char *json = wb_catalog_library_json_str(&len);
        if (!json)
            wb_http_send_json_str(fd, 200, "{\"packages\":[]}", 15);
        else
        {
            wb_http_send_json_str(fd, 200, json, len);
            free(json);
        }
        return;
    }

    /* -------------------------------------------------------------- queue -- */
    if (is_get && strcmp(path, "/api/queue") == 0)
    {
        wb_http_send_json(fd, 200, wb_queue_snapshot_json());
        return;
    }
    if (is_post && strcmp(path, "/api/queue") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t pid = 0, li = 0;
        bool ok = body && json_i64(body, "packageId", &pid) && json_i64(body, "linkIndex", &li);
        cJSON_Delete(body);
        if (!ok)
        {
            wb_http_send_error(fd, 400, "packageId and linkIndex are required");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_queue_enqueue_package(pid, li, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/queue/direct") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        if (!body)
        {
            wb_http_send_error(fd, 400, "Request body must be a JSON object");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_queue_enqueue_direct(json_str(body, "url"),
                                             json_str(body, "fileName"),
                                             json_str(body, "contentType"),
                                             &status, err, sizeof err);
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && (strcmp(path, "/api/queue/pause") == 0 ||
                    strcmp(path, "/api/queue/resume") == 0 ||
                    strcmp(path, "/api/queue/cancel") == 0 ||
                    strcmp(path, "/api/queue/retry") == 0))
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t jid = 0;
        bool ok = body && json_i64(body, "jobId", &jid);
        cJSON_Delete(body);
        if (!ok)
        {
            wb_http_send_error(fd, 400, "jobId is required");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = NULL;
        if (strcmp(path, "/api/queue/pause") == 0)
            res = wb_queue_pause(jid, &status, err, sizeof err);
        else if (strcmp(path, "/api/queue/resume") == 0)
            res = wb_queue_resume(jid, &status, err, sizeof err);
        else if (strcmp(path, "/api/queue/cancel") == 0)
            res = wb_queue_cancel(jid, &status, err, sizeof err);
        else
            res = wb_queue_retry(jid, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/queue/clear-finished") == 0)
    {
        wb_http_send_json(fd, 200, wb_queue_clear_finished());
        return;
    }
    if (is_post && strcmp(path, "/api/queue/archive-password") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t jid = 0;
        const char *pw = body ? json_str(body, "password") : NULL;
        bool ok = body && json_i64(body, "jobId", &jid) && pw && *pw;
        int status = 400;
        char err[256] = {0};
        cJSON *res = ok ? wb_queue_submit_archive_password(jid, pw, &status, err, sizeof err) : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "jobId and password are required");
        return;
    }
    if (is_post && strcmp(path, "/api/queue/archive-choice") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t jid = 0, idx = -1;
        bool ok = body && json_i64(body, "jobId", &jid) && json_i64(body, "candidateIndex", &idx);
        cJSON_Delete(body);
        int status = 400;
        char err[256] = {0};
        cJSON *res = ok ? wb_queue_submit_archive_choice(jid, idx, &status, err, sizeof err) : NULL;
        send_result_or_error(fd, res, status, err[0] ? err : "jobId and candidateIndex are required");
        return;
    }

    /* -------------------------------------------------- resolver / debrid -- */
    if (is_post && strcmp(path, "/api/resolve/probe") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        const char *url = body ? json_str(body, "url") : NULL;
        int status = 400;
        char err[256] = {0};
        cJSON *res = (url && *url) ? wb_resolver_probe_json(url, &status, err, sizeof err) : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "url is required");
        return;
    }
    if (is_post && strcmp(path, "/api/debrid/refresh") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        const char *svc_name = body ? json_str(body, "service") : NULL;
        wb_debrid_service_t svc = WB_DEBRID_REAL_DEBRID;
        bool ok = svc_name && wb_debrid_parse_service(svc_name, &svc);
        cJSON_Delete(body);
        if (!ok)
        {
            wb_http_send_error(fd, 400, "Unsupported debrid service");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_debrid_refresh_json(svc, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/debrid/queue") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        if (!body)
        {
            wb_http_send_error(fd, 400, "Request body must be a JSON object");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_debrid_queue_request(body, &status, err, sizeof err);
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/provider/resolve") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t pid = 0, li = 0;
        bool ok = body && json_i64(body, "packageId", &pid) && json_i64(body, "linkIndex", &li);
        cJSON_Delete(body);
        if (!ok)
        {
            wb_http_send_error(fd, 400, "packageId and linkIndex are required");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_resolver_start_provider_session(pid, li, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/browser/open") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        if (!body)
        {
            wb_http_send_error(fd, 400, "Request body must be a JSON object");
            return;
        }
        const char *url = json_str(body, "url");
        bool guarded = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(body, "guarded"));
        int64_t pid = 0, li = 0;
        bool has_pkg = json_i64(body, "packageId", &pid);
        bool has_link = json_i64(body, "linkIndex", &li);
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_resolver_browser_open(url, guarded, has_pkg, pid, has_link, li,
                                              &status, err, sizeof err);
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_get && strcmp(path, "/api/browser/guard") == 0)
    {
        wb_browser_handle_guard(req);
        return;
    }
    if (is_get && strcmp(path, "/api/browser/guard/status") == 0)
    {
        wb_browser_handle_guard_status(req);
        return;
    }
    if (is_get && strcmp(path, "/api/browser/direct") == 0)
    {
        wb_browser_handle_direct(req);
        return;
    }
    if (is_get && strcmp(path, "/api/browser/inject/ping") == 0)
    {
        char sid_str[64] = {0}, type[64] = {0}, url[2048] = {0};
        int64_t sid = 0;
        if (wb_query_param(req->query, "sessionId", sid_str, sizeof sid_str))
            sid = strtoll(sid_str, NULL, 10);
        wb_query_param(req->query, "type", type, sizeof type);
        wb_query_param(req->query, "url", url, sizeof url);
        wb_http_send_json(fd, 200, wb_resolver_inject_ping_json(sid, type, url));
        return;
    }
    if (is_post && strcmp(path, "/api/browser/capture/candidate") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t sid = 0;
        int64_t addr_i64 = 0;
        const char *url = body ? json_str(body, "url") : NULL;
        bool ok = body && json_i64(body, "sessionId", &sid) && sid > 0 && url && *url;
        if (!ok)
        {
            cJSON_Delete(body);
            wb_http_send_error(fd, 400, "sessionId and url are required");
            return;
        }
        uint64_t addr = (json_i64(body, "address", &addr_i64) && addr_i64 > 0) ? (uint64_t)addr_i64 : 0;
        char err[256] = {0};
        int rc = wb_resolver_capture_submit_candidate(sid, url, addr, err, sizeof err);
        cJSON_Delete(body);
        if (rc == 0 || strstr(err, "not watching") != NULL)
            send_ok_json(fd);
        else
            wb_http_send_error(fd, 409, err[0] ? err : "Could not accept candidate");
        return;
    }
    if (is_post && strcmp(path, "/api/browser/capture/auth") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t sid = 0;
        const char *host = body ? json_str(body, "host") : NULL;
        const char *headers = body ? json_str(body, "headers") : NULL;
        bool ok = body && json_i64(body, "sessionId", &sid) && sid > 0 && host && *host && headers && *headers;
        if (!ok)
        {
            cJSON_Delete(body);
            wb_http_send_error(fd, 400, "sessionId, host, and headers are required");
            return;
        }
        char err[256] = {0};
        int rc = wb_resolver_capture_store_auth(sid, host, headers, err, sizeof err);
        cJSON_Delete(body);
        if (rc == 0)
            send_ok_json(fd);
        else
            wb_http_send_error(fd, 409, err[0] ? err : "Could not store auth");
        return;
    }
    if (is_get && strcmp(path, "/api/browser/capture/auth/status") == 0)
    {
        char sid_str[64] = {0};
        int64_t sid = 0;
        if (wb_query_param(req->query, "sessionId", sid_str, sizeof sid_str))
            sid = strtoll(sid_str, NULL, 10);
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_resolver_capture_auth_status_json(sid, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/browser/capture/resolve-auth") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t sid = 0;
        bool ok = body && json_i64(body, "sessionId", &sid) && sid > 0;
        cJSON_Delete(body);
        if (!ok)
        {
            wb_http_send_error(fd, 400, "sessionId is required");
            return;
        }
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_resolver_capture_resolve_auth_json(sid, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_get && strcmp(path, "/api/browser/capture/status") == 0)
    {
        char sid_str[64] = {0};
        int64_t sid = 0;
        if (wb_query_param(req->query, "sessionId", sid_str, sizeof sid_str))
            sid = strtoll(sid_str, NULL, 10);
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_resolver_capture_status_json(sid, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_get && strcmp(path, "/api/browser/capture/active") == 0)
    {
        wb_http_send_json(fd, 200, wb_resolver_capture_active_json());
        return;
    }
    if (is_post && strcmp(path, "/api/browser/capture/cancel") == 0)
    {
        cJSON *body = parse_json_object_body(req, true);
        int64_t sid = 0;
        if (body)
        {
            json_i64(body, "sessionId", &sid);
            cJSON_Delete(body);
        }
        char err[256] = {0};
        if (wb_resolver_capture_cancel(sid, err, sizeof err) != 0)
            wb_http_send_error(fd, 404, err[0] ? err : "No active capture session");
        else
            send_ok_json(fd);
        return;
    }

    /* ---------------------------------------------------- appdb / apr-emu -- */
    if (is_get && strcmp(path, "/appdb") == 0)
    {
        wb_http_send_json(fd, 200, wb_appdb_list_json());
        return;
    }
    if (is_get && strncmp(path, "/appdb/", 7) == 0)
    {
        if (!wb_appdb_serve_art(fd, path, req->query))
            wb_http_send_error(fd, 404, "Artwork not found");
        return;
    }
    if (is_get && strcmp(path, "/api/apr-emu/versions") == 0)
    {
        wb_http_send_json(fd, 200, wb_appdb_apr_versions_json());
        return;
    }
    if (is_post && strcmp(path, "/api/apr-emu/update/start") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        const char *tid = body ? json_str(body, "titleId") : NULL;
        const char *vid = body ? json_str(body, "versionId") : NULL;
        int status = 400;
        char err[256] = {0};
        cJSON *res = (tid && *tid) ? wb_appdb_apr_update_start(tid, vid, &status, err, sizeof err) : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "titleId is required");
        return;
    }
    if (is_get && (strcmp(path, "/api/apr-emu/update/status") == 0 ||
                   strcmp(path, "/api/apr-emu/restore/status") == 0))
    {
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_appdb_apr_status_json(req->query, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_post && strcmp(path, "/api/installed-games/delete") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        const char *tid = body ? json_str(body, "titleId") : NULL;
        int status = 400;
        char err[256] = {0};
        cJSON *res = (tid && *tid) ? wb_appdb_delete_game_start(tid, &status, err, sizeof err) : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "titleId is required");
        return;
    }
    if (is_get && strcmp(path, "/api/installed-games/delete/status") == 0)
    {
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_appdb_delete_game_status(req->query, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }

    /* ------------------------------------------------------- file manager -- */
    if (is_get && strcmp(path, "/api/files/locations") == 0)
    {
        wb_http_send_json(fd, 200, wb_mounts_json("locations"));
        return;
    }
    if (is_get && strcmp(path, "/api/files/list") == 0)
    {
        char raw_path[1024] = "/";
        wb_query_param(req->query, "path", raw_path, sizeof raw_path);
        int status = 200;
        char err[256] = {0};
        cJSON *res = wb_browse_json(raw_path, true, &status, err, sizeof err);
        send_result_or_error(fd, res, status, err);
        return;
    }
    if (is_get && strcmp(path, "/api/files/operations") == 0)
    {
        wb_http_send_json(fd, 200, wb_files_operations_json());
        return;
    }
    if (is_post && strcmp(path, "/api/files/mkdir") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int status = 400;
        char err[256] = {0};
        cJSON *res = body ? wb_files_mkdir(json_str(body, "parent"), json_str(body, "name"),
                                           &status, err, sizeof err)
                          : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "parent and name are required");
        return;
    }
    if (is_post && strcmp(path, "/api/files/rename") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int status = 400;
        char err[256] = {0};
        cJSON *res = body ? wb_files_rename(json_str(body, "path"), json_str(body, "name"),
                                            &status, err, sizeof err)
                          : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "path and name are required");
        return;
    }
    if (is_post && strcmp(path, "/api/files/delete") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int status = 400;
        char err[256] = {0};
        cJSON *res = body ? wb_files_delete(cJSON_GetObjectItemCaseSensitive(body, "paths"),
                                            &status, err, sizeof err)
                          : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "paths array is required");
        return;
    }
    if (is_post && (strcmp(path, "/api/files/copy") == 0 ||
                    strcmp(path, "/api/files/move") == 0 ||
                    strcmp(path, "/api/files/extract") == 0))
    {
        cJSON *body = parse_json_object_body(req, false);
        int status = 400;
        char err[256] = {0};
        cJSON *res = NULL;
        if (body)
        {
            const cJSON *paths = cJSON_GetObjectItemCaseSensitive(body, "paths");
            const char *dest = json_str(body, "destination");
            const char *coll = json_str(body, "collision");
            if (strcmp(path, "/api/files/copy") == 0)
                res = wb_files_copy(paths, dest, coll, &status, err, sizeof err);
            else if (strcmp(path, "/api/files/move") == 0)
                res = wb_files_move(paths, dest, coll, &status, err, sizeof err);
            else
                res = wb_files_extract(paths, dest, coll, &status, err, sizeof err);
            cJSON_Delete(body);
        }
        send_result_or_error(fd, res, status, err[0] ? err : "Invalid transfer request");
        return;
    }
    if (is_post && strcmp(path, "/api/files/extract/password") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t op_id = 0;
        const char *pw = body ? json_str(body, "password") : NULL;
        bool ok = body && json_i64(body, "operationId", &op_id) && pw && *pw;
        int status = 400;
        char err[256] = {0};
        cJSON *res = ok ? wb_files_extract_password(op_id, pw, &status, err, sizeof err) : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "operationId and password are required");
        return;
    }
    if (is_post && strcmp(path, "/api/files/pkg/install") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int status = 400;
        char err[256] = {0};
        cJSON *res = body ? wb_files_pkg_install(json_str(body, "path"), &status, err, sizeof err) : NULL;
        cJSON_Delete(body);
        send_result_or_error(fd, res, status, err[0] ? err : "path is required");
        return;
    }
    if (is_post && strcmp(path, "/api/files/operation/cancel") == 0)
    {
        cJSON *body = parse_json_object_body(req, false);
        int64_t op_id = 0;
        bool ok = body && json_i64(body, "operationId", &op_id);
        cJSON_Delete(body);
        int status = 400;
        char err[256] = {0};
        if (!ok || wb_files_operation_cancel(op_id, &status, err, sizeof err) != 0)
            wb_http_send_error(fd, status >= 400 ? status : 400, err[0] ? err : "Could not cancel operation");
        else
            send_ok_json(fd);
        return;
    }
    if (is_put && strcmp(path, "/api/files/upload") == 0)
    {
        char dir[1024] = {0}, name[256] = {0}, rel[512] = {0};
        wb_query_param(req->query, "directory", dir, sizeof dir);
        wb_query_param(req->query, "name", name, sizeof name);
        wb_query_param(req->query, "relativePath", rel, sizeof rel);
        int status = 400;
        char err[256] = {0};
        if (wb_files_upload(dir, name, rel, req->body, req->body_len, &status, err, sizeof err) != 0)
            wb_http_send_error(fd, status >= 400 ? status : 400, err[0] ? err : "Upload failed");
        else
            send_ok_json(fd);
        return;
    }
    if (is_get && strcmp(path, "/api/files/download") == 0)
    {
        char raw_path[1024] = {0}, norm[1024] = {0};
        if (!wb_query_param(req->query, "path", raw_path, sizeof raw_path) ||
            !wb_normalize_path(raw_path, norm, sizeof norm))
        {
            wb_http_send_error(fd, 400, "Invalid file path");
            return;
        }
        const char *slash = strrchr(norm, '/');
        const char *leaf = (slash && slash[1]) ? (slash + 1) : "download.bin";
        wb_http_send_file(fd, norm, "application/octet-stream", leaf);
        return;
    }
    if (is_get && strcmp(path, "/api/files/archive") == 0)
    {
        wb_http_send_error(fd, 501, "Directory archive streaming is not supported");
        return;
    }

    wb_http_send_error(fd, 404, "Not found");
}
