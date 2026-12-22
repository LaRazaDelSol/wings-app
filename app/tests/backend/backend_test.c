/* Wings native backend - host integration tests against a loopback HTTP server.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "appdb.h"
#include "backend.h"
#include "browser.h"
#include "catalog.h"
#include "config.h"
#include "debrid.h"
#include "extract.h"
#include "files.h"
#include "pkg_install.h"
#include "pkg_proxy.h"
#include "queue.h"
#include "resolver.h"
#include "router.h"
#include "server.h"

#include <archive.h>
#include <archive_entry.h>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static int g_failures = 0;

#define CHECK(cond)                                                                                \
    do                                                                                             \
    {                                                                                              \
        if (!(cond))                                                                               \
        {                                                                                          \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);               \
            g_failures++;                                                                          \
        }                                                                                          \
    } while (0)

/* ---- Loopback range-capable test file server ---- */

#define TEST_FILE_SIZE (2 * 1024 * 1024 + 137) /* > 2 MiB to exercise multi-chunk range downloads */
static unsigned char *g_test_payload = NULL;
static unsigned char *g_test_zip_buf = NULL;
static size_t g_test_zip_len = 0;
static uint16_t g_file_port = 0;
static volatile int g_file_server_stop = 0;
static int g_file_listen_fd = -1;

static void send_all_fd(int fd, const void *buf, size_t len)
{
    const unsigned char *p = (const unsigned char *)buf;
    while (len > 0)
    {
        ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return;
        p += (size_t)w;
        len -= (size_t)w;
    }
}

static void *file_client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    char req[4096];
    size_t got = 0;
    memset(req, 0, sizeof req);
    while (got < sizeof req - 1 && !strstr(req, "\r\n\r\n"))
    {
        ssize_t r = recv(fd, req + got, sizeof req - 1 - got, 0);
        if (r <= 0)
            break;
        got += (size_t)r;
    }

    char method[16] = {0}, path[512] = {0};
    sscanf(req, "%15s %511s", method, path);

    const unsigned char *serve_buf = NULL;
    size_t serve_len = 0;
    if (strcmp(path, "/blob.bin") == 0 || strcmp(path, "/game.pkg") == 0)
    {
        serve_buf = g_test_payload;
        serve_len = TEST_FILE_SIZE;
    }
    else if (strcmp(path, "/stream.zip") == 0 && g_test_zip_buf && g_test_zip_len > 0)
    {
        serve_buf = g_test_zip_buf;
        serve_len = g_test_zip_len;
    }
    else if (strcmp(path, "/split.zip.001") == 0 && g_test_zip_buf && g_test_zip_len > 2)
    {
        serve_buf = g_test_zip_buf;
        serve_len = g_test_zip_len / 2;
    }
    else if (strcmp(path, "/split.zip.002") == 0 && g_test_zip_buf && g_test_zip_len > 2)
    {
        size_t half = g_test_zip_len / 2;
        serve_buf = g_test_zip_buf + half;
        serve_len = g_test_zip_len - half;
    }
    else
    {
        const char *nf = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all_fd(fd, nf, strlen(nf));
        close(fd);
        return NULL;
    }

    size_t start = 0;
    size_t end = serve_len - 1;
    bool is_range = false;
    const char *rh = strcasestr(req, "Range: bytes=");
    if (rh)
    {
        rh += 13;
        unsigned long long s = 0, e = serve_len - 1;
        if (sscanf(rh, "%llu-%llu", &s, &e) == 2)
        {
            if (s < serve_len)
            {
                start = (size_t)s;
                end = (e < serve_len) ? (size_t)e : (serve_len - 1);
                if (end >= start)
                    is_range = true;
            }
        }
        else if (sscanf(rh, "%llu-", &s) == 1 && s < serve_len)
        {
            start = (size_t)s;
            end = serve_len - 1;
            is_range = true;
        }
    }

    size_t body_len = end - start + 1;
    char head[512];
    int n = 0;
    if (is_range)
    {
        n = snprintf(head, sizeof head,
                     "HTTP/1.1 206 Partial Content\r\n"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Content-Range: bytes %zu-%zu/%zu\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     start, end, serve_len, body_len);
    }
    else
    {
        n = snprintf(head, sizeof head,
                     "HTTP/1.1 200 OK\r\n"
                     "Accept-Ranges: bytes\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     serve_len);
    }
    send_all_fd(fd, head, (size_t)n);
    if (strcmp(method, "HEAD") != 0)
        send_all_fd(fd, serve_buf + start, body_len);
    close(fd);
    return NULL;
}

static void *file_server_thread(void *arg)
{
    (void)arg;
    while (!g_file_server_stop)
    {
        int c = accept(g_file_listen_fd, NULL, NULL);
        if (c < 0)
        {
            if (g_file_server_stop)
                break;
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, file_client_thread, (void *)(intptr_t)c) == 0)
            pthread_detach(t);
        else
            close(c);
    }
    return NULL;
}

/* ---- Backend HTTP test client ---- */

static uint16_t g_backend_port = 0;

typedef struct
{
    int status;
    char *body;
    size_t body_len;
} http_reply_t;

static void reply_free(http_reply_t *r)
{
    free(r->body);
    r->body = NULL;
    r->body_len = 0;
    r->status = 0;
}

static http_reply_t http_call(const char *method, const char *path_and_query,
                              const char *content_type, const void *body, size_t body_len)
{
    http_reply_t r = {0, NULL, 0};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return r;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(g_backend_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0)
    {
        close(fd);
        return r;
    }

    char head[2048];
    int n = 0;
    if (body && body_len > 0)
    {
        n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\n"
                     "Host: 127.0.0.1:%u\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     method, path_and_query, (unsigned)g_backend_port,
                     content_type ? content_type : "application/json", body_len);
    }
    else
    {
        n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\n"
                     "Host: 127.0.0.1:%u\r\n"
                     "Content-Length: 0\r\n"
                     "Connection: close\r\n\r\n",
                     method, path_and_query, (unsigned)g_backend_port);
    }
    send_all_fd(fd, head, (size_t)n);
    if (body && body_len > 0)
        send_all_fd(fd, body, body_len);

    size_t cap = 65536;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf)
    {
        close(fd);
        return r;
    }
    for (;;)
    {
        if (len + 4096 >= cap)
        {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb)
                break;
            buf = nb;
        }
        ssize_t got = recv(fd, buf + len, cap - len - 1, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        len += (size_t)got;
    }
    close(fd);
    buf[len] = '\0';

    sscanf(buf, "HTTP/1.1 %d", &r.status);
    char *sep = strstr(buf, "\r\n\r\n");
    if (sep)
    {
        size_t hdr_len = (size_t)(sep - buf) + 4;
        size_t blen = len - hdr_len;
        r.body = malloc(blen + 1);
        if (r.body)
        {
            memcpy(r.body, sep + 4, blen);
            r.body[blen] = '\0';
            r.body_len = blen;
        }
    }
    free(buf);
    return r;
}

static http_reply_t http_call_hdr(const char *method, const char *path_and_query,
                                  const char *extra_header)
{
    http_reply_t r = {0, NULL, 0};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return r;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(g_backend_port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0)
    {
        close(fd);
        return r;
    }
    char head[2048];
    int n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\n"
                     "Host: 127.0.0.1:%u\r\n"
                     "%s%s"
                     "Content-Length: 0\r\n"
                     "Connection: close\r\n\r\n",
                     method, path_and_query, (unsigned)g_backend_port,
                     extra_header ? extra_header : "",
                     extra_header ? "\r\n" : "");
    send_all_fd(fd, head, (size_t)n);
    size_t cap = 65536;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf)
    {
        close(fd);
        return r;
    }
    for (;;)
    {
        if (len + 4096 >= cap)
        {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb)
                break;
            buf = nb;
        }
        ssize_t got = recv(fd, buf + len, cap - len - 1, 0);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        len += (size_t)got;
    }
    close(fd);
    buf[len] = '\0';
    sscanf(buf, "HTTP/1.1 %d", &r.status);
    char *sep = strstr(buf, "\r\n\r\n");
    if (sep)
    {
        size_t hdr_len = (size_t)(sep - buf) + 4;
        size_t blen = len - hdr_len;
        r.body = malloc(blen + 1);
        if (r.body)
        {
            memcpy(r.body, sep + 4, blen);
            r.body[blen] = '\0';
            r.body_len = blen;
        }
    }
    free(buf);
    return r;
}

static int g_browser_launches = 0;
static char g_browser_last_uri[4096];
static int browser_hook(const char *uri)
{
    g_browser_launches++;
    snprintf(g_browser_last_uri, sizeof g_browser_last_uri, "%s", uri ? uri : "");
    return 0;
}

static http_reply_t http_get(const char *path)
{
    return http_call("GET", path, NULL, NULL, 0);
}

static http_reply_t http_post_json(const char *path, const char *json)
{
    return http_call("POST", path, "application/json", json, json ? strlen(json) : 0);
}

static void *backend_server_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    wb_server_run(fd, wb_router_handle);
    return NULL;
}

static bool create_test_zip(const char *zip_path, const char *entry_name, const char *content)
{
    struct archive *a = archive_write_new();
    if (!a)
        return false;
    if (archive_write_set_format_zip(a) != ARCHIVE_OK)
    {
        archive_write_free(a);
        return false;
    }
    if (archive_write_open_filename(a, zip_path) != ARCHIVE_OK)
    {
        archive_write_free(a);
        return false;
    }
    struct archive_entry *entry = archive_entry_new();
    archive_entry_set_pathname(entry, entry_name);
    archive_entry_set_size(entry, (la_int64_t)strlen(content));
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    bool ok = (archive_write_header(a, entry) == ARCHIVE_OK &&
               archive_write_data(a, content, strlen(content)) == (la_ssize_t)strlen(content));
    archive_entry_free(entry);
    archive_write_close(a);
    archive_write_free(a);
    return ok;
}

static int64_t last_op_id(const cJSON *root)
{
    int64_t best = 0;
    const cJSON *ops = cJSON_GetObjectItemCaseSensitive(root, "operations");
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, ops)
    {
        const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "operationId");
        if (cJSON_IsNumber(id) && (int64_t)id->valuedouble > best)
            best = (int64_t)id->valuedouble;
    }
    return best;
}

static bool wait_file_op_done(int64_t op_id, int timeout_ms)
{
    for (int elapsed = 0; elapsed < timeout_ms; elapsed += 50)
    {
        http_reply_t r = http_get("/api/files/operations");
        cJSON *root = cJSON_Parse(r.body);
        reply_free(&r);
        if (root)
        {
            const cJSON *ops = cJSON_GetObjectItemCaseSensitive(root, "operations");
            const cJSON *it = NULL;
            cJSON_ArrayForEach(it, ops)
            {
                const cJSON *id = cJSON_GetObjectItemCaseSensitive(it, "operationId");
                if (cJSON_IsNumber(id) && (int64_t)id->valuedouble == op_id)
                {
                    const char *st = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "status"));
                    if (st && (strcmp(st, "completed") == 0 || strcmp(st, "accepted") == 0 ||
                               strcmp(st, "failed") == 0 || strcmp(st, "cancelled") == 0))
                    {
                        bool ok = (strcmp(st, "completed") == 0 || strcmp(st, "accepted") == 0);
                        cJSON_Delete(root);
                        return ok;
                    }
                }
            }
            cJSON_Delete(root);
        }
        usleep(50000);
    }
    return false;
}

/* Native installer stand-in: records the last call; refuses anything named "bad". */
static int g_pkg_calls[3];
static char g_pkg_last_target[1024];
static int pkg_hook(int kind, const char *target, const char *name, char *cid, size_t cid_sz)
{
    (void)name;
    if (kind >= 0 && kind < 3)
        g_pkg_calls[kind]++;
    snprintf(g_pkg_last_target, sizeof g_pkg_last_target, "%s", target ? target : "");
    if (target && strstr(target, "bad"))
        return 0x80990001;
    if (cid && cid_sz > 0)
        snprintf(cid, cid_sz, "UP0000-PPSA00001_00-TESTTESTTESTTEST");
    return 0;
}

static void rm_rf(const char *path)
{
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "rm -rf -- '%s'", path);
    int rc = system(cmd);
    (void)rc;
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);

    char tmpl[] = "/tmp/wings-backend-test-XXXXXX";
    char *tmp_root = mkdtemp(tmpl);
    CHECK(tmp_root != NULL);
    if (!tmp_root)
        return 1;

    char data_dir[512], dl_root[512];
    snprintf(data_dir, sizeof data_dir, "%s/data", tmp_root);
    snprintf(dl_root, sizeof dl_root, "%s/downloads", tmp_root);
    CHECK(wb_mkdir_p(data_dir, 0755) == 0);
    CHECK(wb_mkdir_p(dl_root, 0755) == 0);

    /* Start test file server */
    g_test_payload = malloc(TEST_FILE_SIZE);
    CHECK(g_test_payload != NULL);
    for (size_t i = 0; i < TEST_FILE_SIZE; i++)
        g_test_payload[i] = (unsigned char)((i * 131u + 17u) & 0xFFu);

    /* Prepare in-memory ZIP fixture for streaming & rolling-delete multipart tests. */
    {
        char ztmp[512];
        snprintf(ztmp, sizeof ztmp, "%s/fixture.zip", tmp_root);
        CHECK(create_test_zip(ztmp, "streamed/data.txt", "wings-stream-extract-payload-0123456789"));
        char zerr[128] = {0};
        g_test_zip_buf = (unsigned char *)wb_read_file_bounded(ztmp, 1024 * 1024, &g_test_zip_len, zerr, sizeof zerr);
        CHECK(g_test_zip_buf != NULL && g_test_zip_len > 32);
        unlink(ztmp);
    }

    g_file_listen_fd = wb_server_open(0, false);
    CHECK(g_file_listen_fd >= 0);
    g_file_port = wb_server_port(g_file_listen_fd);
    pthread_t file_srv_tid;
    CHECK(pthread_create(&file_srv_tid, NULL, file_server_thread, NULL) == 0);

    /* 0. First start without settings.json imports Pegasus DL's settings once, then keeps its own. */
    {
        char peg_dir[512], peg_cfg[600], peg_settings[600];
        snprintf(peg_dir, sizeof peg_dir, "%s/peg-data", tmp_root);
        snprintf(peg_cfg, sizeof peg_cfg, "%s/pegasus-config.json", tmp_root);
        snprintf(peg_settings, sizeof peg_settings, "%s/settings.json", peg_dir);
        const char *pj = "{\"version\":2,\"downloadRoot\":\"/data/pkg-imported\",\"downloadConnections\":8,"
                         "\"torBoxToken\":\" tb-test-token \",\"sources\":[]}";
        FILE *f = fopen(peg_cfg, "wb");
        CHECK(f != NULL);
        if (f)
        {
            fwrite(pj, 1, strlen(pj), f);
            fclose(f);
        }
        setenv("WINGS_BACKEND_PEGASUS_CONFIG", peg_cfg, 1);
        wb_set_data_dir(peg_dir);
        CHECK(wb_config_init() == 0);
        wb_settings_snapshot_t snap;
        wb_config_snapshot(&snap);
        CHECK(strcmp(snap.download_root, "/data/pkg-imported") == 0);
        CHECK(snap.download_connections == 8);
        CHECK(strcmp(snap.torbox_token, "tb-test-token") == 0);
        CHECK(snap.lan_access);
        struct stat st;
        CHECK(stat(peg_settings, &st) == 0); /* saved, so the import happens once */
        wb_config_shutdown();
        /* Our own settings win from now on, even if the Pegasus file changes. */
        f = fopen(peg_cfg, "wb");
        if (f)
        {
            fputs("{\"downloadConnections\":3}", f);
            fclose(f);
        }
        CHECK(wb_config_init() == 0);
        wb_config_snapshot(&snap);
        CHECK(snap.download_connections == 8);
        wb_config_shutdown();
        unsetenv("WINGS_BACKEND_PEGASUS_CONFIG");
    }

    /* Start native backend */
    wb_set_data_dir(data_dir);
    wb_server_reset();
    int listen_fd = wb_server_open(0, false);
    CHECK(listen_fd >= 0);
    g_backend_port = wb_server_port(listen_fd);

    wb_log_init();
    CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == 0);
    CHECK(wb_config_init() == 0);
    CHECK(wb_catalog_init() == 0);
    CHECK(wb_debrid_init() == 0);
    CHECK(wb_resolver_init() == 0);
    CHECK(wb_pkg_proxy_init() == 0);
    wb_pkg_proxy_set_port(g_backend_port);
    wb_browser_set_port(g_backend_port);
    CHECK(wb_queue_init() == 0);
    CHECK(wb_files_init() == 0);

    pthread_t backend_tid;
    CHECK(pthread_create(&backend_tid, NULL, backend_server_thread, (void *)(intptr_t)listen_fd) == 0);

    /* 1. /api/health */
    {
        http_reply_t r = http_get("/api/health");
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        CHECK(j != NULL);
        CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "status")), "running") == 0);
        CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "backend")), "wings") == 0);
        cJSON_Delete(j);
        reply_free(&r);
    }

    /* 2. /api/settings GET & POST */
    {
        char body[1024];
        snprintf(body, sizeof body,
                 "{\"downloadRoot\":\"%s\",\"downloadConnections\":4}", dl_root);
        http_reply_t r = http_post_json("/api/settings", body);
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        CHECK(j != NULL);
        CHECK(strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "downloadRoot")), dl_root) == 0);
        CHECK((int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(j, "downloadConnections")) == 4);
        cJSON_Delete(j);
        reply_free(&r);
    }

    /* 3. /api/mounts & /api/mkdir & /api/browse */
    {
        http_reply_t r = http_get("/api/mounts");
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        CHECK(cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(j, "mounts")));
        cJSON_Delete(j);
        reply_free(&r);

        char mk_body[1024];
        snprintf(mk_body, sizeof mk_body, "{\"path\":\"%s/sub\"}", dl_root);
        r = http_post_json("/api/mkdir", mk_body);
        CHECK(r.status == 200);
        reply_free(&r);

        char q[1024];
        snprintf(q, sizeof q, "/api/browse?path=%s", dl_root);
        r = http_get(q);
        CHECK(r.status == 200);
        CHECK(r.body && strstr(r.body, "\"sub\"") != NULL);
        reply_free(&r);
    }

    /* 4. /api/logs & /api/client-log & /api/logs/clear */
    {
        http_reply_t r = http_post_json("/api/client-log",
                                        "{\"level\":\"info\",\"source\":\"test\",\"message\":\"hello-log\"}");
        CHECK(r.status == 200);
        reply_free(&r);

        r = http_get("/api/logs");
        CHECK(r.status == 200);
        CHECK(r.body && strstr(r.body, "hello-log") != NULL);
        reply_free(&r);

        r = http_post_json("/api/logs/clear", "{}");
        CHECK(r.status == 200);
        reply_free(&r);
    }

    /* 5. /api/sources/upload, /api/library, /api/sources/enabled, /api/sources/delete */
    {
        const char *cat_json =
            "{\"name\":\"Test Source\",\"packages\":[{"
            "\"title\":\"Sample Game\",\"titleId\":\"PPSA00001\",\"version\":\"01.00\","
            "\"links\":[{\"name\":\"Part 1\",\"url\":\"http://127.0.0.1/fake.pkg\",\"sizeBytes\":1234}]"
            "}]}";
        http_reply_t r = http_post_json("/api/sources/upload", cat_json);
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        const cJSON *srcs = cJSON_GetObjectItemCaseSensitive(j, "sources");
        CHECK(cJSON_IsArray(srcs) && cJSON_GetArraySize(srcs) == 1);
        int64_t sid = (int64_t)cJSON_GetNumberValue(
            cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(srcs, 0), "id"));
        CHECK(sid > 0);
        cJSON_Delete(j);
        reply_free(&r);

        r = http_get("/api/library");
        CHECK(r.status == 200);
        CHECK(r.body && strstr(r.body, "Sample Game") != NULL);
        reply_free(&r);

        char eb[128];
        snprintf(eb, sizeof eb, "{\"sourceId\":%lld,\"enabled\":false}", (long long)sid);
        r = http_post_json("/api/sources/enabled", eb);
        CHECK(r.status == 200);
        reply_free(&r);

        r = http_get("/api/library");
        CHECK(r.status == 200);
        CHECK(r.body && strstr(r.body, "Sample Game") == NULL);
        reply_free(&r);

        snprintf(eb, sizeof eb, "{\"sourceId\":%lld}", (long long)sid);
        r = http_post_json("/api/sources/delete", eb);
        CHECK(r.status == 200);
        reply_free(&r);
    }

    /* 6. /api/queue/direct multi-chunk download & byte-exact verification */
    {
        char qbody[512];
        snprintf(qbody, sizeof qbody,
                 "{\"url\":\"http://127.0.0.1:%u/blob.bin\",\"fileName\":\"downloaded.bin\"}",
                 (unsigned)g_file_port);
        http_reply_t r = http_post_json("/api/queue/direct", qbody);
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        const cJSON *dr = cJSON_GetObjectItemCaseSensitive(j, "dispatchResult");
        int64_t job_id = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(dr, "jobId"));
        CHECK(job_id > 0);
        cJSON_Delete(j);
        reply_free(&r);

        bool done = false;
        for (int ms = 0; ms < 15000; ms += 50)
        {
            r = http_get("/api/queue");
            cJSON *q = cJSON_Parse(r.body);
            reply_free(&r);
            if (q)
            {
                const cJSON *jobs = cJSON_GetObjectItemCaseSensitive(q, "jobs");
                const cJSON *it = NULL;
                cJSON_ArrayForEach(it, jobs)
                {
                    if ((int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(it, "id")) == job_id)
                    {
                        const char *st = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "status"));
                        if (st && strcmp(st, "completed") == 0)
                            done = true;
                        else if (st && strcmp(st, "failed") == 0)
                        {
                            fprintf(stderr, "Download job failed: %s\n",
                                    cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "error")));
                            ms = 15000;
                        }
                    }
                }
                cJSON_Delete(q);
            }
            if (done)
                break;
            usleep(50000);
        }
        CHECK(done);

        char out_path[512];
        snprintf(out_path, sizeof out_path, "%s/downloaded.bin", dl_root);
        struct stat st;
        CHECK(stat(out_path, &st) == 0 && (size_t)st.st_size == TEST_FILE_SIZE);
        if (stat(out_path, &st) == 0 && (size_t)st.st_size == TEST_FILE_SIZE)
        {
            FILE *fp = fopen(out_path, "rb");
            CHECK(fp != NULL);
            unsigned char *got_buf = malloc(TEST_FILE_SIZE);
            CHECK(got_buf != NULL && fread(got_buf, 1, TEST_FILE_SIZE, fp) == TEST_FILE_SIZE);
            CHECK(memcmp(got_buf, g_test_payload, TEST_FILE_SIZE) == 0);
            free(got_buf);
            fclose(fp);
        }

        r = http_post_json("/api/queue/clear-finished", "{}");
        CHECK(r.status == 200);
        reply_free(&r);
    }

    /* 7. File manager endpoints: upload, download, rename, copy, move, extract, delete */
    {
        char up_q[1024];
        snprintf(up_q, sizeof up_q, "/api/files/upload?directory=%s&name=note.txt", dl_root);
        const char *note = "wings-native-backend-ok";
        http_reply_t r = http_call("PUT", up_q, "application/octet-stream", note, strlen(note));
        CHECK(r.status == 200);
        reply_free(&r);

        char dl_q[1024];
        snprintf(dl_q, sizeof dl_q, "/api/files/download?path=%s/note.txt", dl_root);
        r = http_get(dl_q);
        CHECK(r.status == 200 && r.body_len == strlen(note) && memcmp(r.body, note, strlen(note)) == 0);
        reply_free(&r);

        char ren_body[1024];
        snprintf(ren_body, sizeof ren_body, "{\"path\":\"%s/note.txt\",\"name\":\"renamed.txt\"}", dl_root);
        r = http_post_json("/api/files/rename", ren_body);
        CHECK(r.status == 200);
        reply_free(&r);

        char cp_body[1024];
        snprintf(cp_body, sizeof cp_body,
                 "{\"paths\":[\"%s/renamed.txt\"],\"destination\":\"%s/sub\",\"collision\":\"overwrite\"}",
                 dl_root, dl_root);
        r = http_post_json("/api/files/copy", cp_body);
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        int64_t cp_op = last_op_id(j);
        CHECK(cp_op > 0);
        cJSON_Delete(j);
        reply_free(&r);
        CHECK(wait_file_op_done(cp_op, 5000));

        /* ZIP extraction via /api/files/extract */
        char zip_path[512], ext_dir[512];
        snprintf(zip_path, sizeof zip_path, "%s/test.zip", dl_root);
        snprintf(ext_dir, sizeof ext_dir, "%s/extracted", dl_root);
        CHECK(wb_mkdir_p(ext_dir, 0755) == 0);
        CHECK(create_test_zip(zip_path, "inner/hello.txt", "extracted-payload"));

        char ex_body[1024];
        snprintf(ex_body, sizeof ex_body,
                 "{\"paths\":[\"%s\"],\"destination\":\"%s\",\"collision\":\"overwrite\"}",
                 zip_path, ext_dir);
        r = http_post_json("/api/files/extract", ex_body);
        CHECK(r.status == 200);
        j = cJSON_Parse(r.body);
        int64_t ex_op = last_op_id(j);
        CHECK(ex_op > 0);
        cJSON_Delete(j);
        reply_free(&r);
        CHECK(wait_file_op_done(ex_op, 5000));

        char inner_path[512];
        snprintf(inner_path, sizeof inner_path, "%s/inner/hello.txt", ext_dir);
        size_t ilen = 0;
        char ierr[128] = {0};
        char *ibuf = wb_read_file_bounded(inner_path, 1024, &ilen, ierr, sizeof ierr);
        CHECK(ibuf != NULL && ilen == strlen("extracted-payload") &&
              memcmp(ibuf, "extracted-payload", ilen) == 0);
        free(ibuf);

        char del_body[1024];
        snprintf(del_body, sizeof del_body, "{\"paths\":[\"%s/renamed.txt\"]}", dl_root);
        r = http_post_json("/api/files/delete", del_body);
        CHECK(r.status == 200);
        reply_free(&r);
    }

    /* 7a. lanAccess setting: default on (Pegasus DL parity), persisted, type-checked */
    {
        http_reply_t r = http_get("/api/settings");
        CHECK(r.body && strstr(r.body, "\"lanAccess\":true") != NULL);
        reply_free(&r);
        r = http_post_json("/api/settings", "{\"lanAccess\":false}");
        CHECK(r.status == 200 && r.body && strstr(r.body, "\"lanAccess\":false") != NULL);
        reply_free(&r);
        r = http_post_json("/api/settings", "{\"lanAccess\":\"yes\"}");
        CHECK(r.status == 400);
        reply_free(&r);
        wb_settings_snapshot_t snap;
        wb_config_snapshot(&snap);
        CHECK(!snap.lan_access);
        r = http_post_json("/api/settings", "{\"lanAccess\":true}");
        CHECK(r.status == 200);
        reply_free(&r);
    }

    /* 7b. Native PKG install (Files "Install"), staging, URL handoff, installed-game delete */
    {
        wb_pkg_set_test_hook(pkg_hook);
        wb_pkg_set_test_prefix(data_dir);
        CHECK(wb_pkg_url_is_native_pkg("http://h/x/Game.pkg?sig=1"));
        CHECK(wb_pkg_url_is_native_pkg("https://h/leaf.PKG"));
        CHECK(!wb_pkg_url_is_native_pkg("http://h/x/Game.fpkg"));
        CHECK(!wb_pkg_url_is_native_pkg("http://h/x/Game.ffpkg"));
        CHECK(!wb_pkg_url_is_native_pkg("ftp://h/x/Game.pkg"));
        char ip[256];
        wb_pkg_installer_path("/data/a/b.pkg", ip, sizeof ip);
        CHECK(strcmp(ip, "/user/data/a/b.pkg") == 0);

        /* In place: a package under the installable prefix. */
        char in_place[512];
        snprintf(in_place, sizeof in_place, "%s/game.pkg", data_dir);
        FILE *fp = fopen(in_place, "wb");
        CHECK(fp != NULL);
        if (fp) { fputs("PKGDATA", fp); fclose(fp); }
        char body[1024];
        snprintf(body, sizeof body, "{\"path\":\"%s\"}", in_place);
        http_reply_t r = http_post_json("/api/files/pkg/install", body);
        CHECK(r.status == 200);
        cJSON *j = cJSON_Parse(r.body);
        int64_t op = last_op_id(j);
        cJSON_Delete(j);
        reply_free(&r);
        CHECK(op > 0 && wait_file_op_done(op, 5000));
        CHECK(g_pkg_calls[0] == 1 && strcmp(g_pkg_last_target, in_place) == 0);
        r = http_get("/api/files/operations");
        CHECK(r.body && strstr(r.body, "UP0000-PPSA00001_00-TESTTESTTESTTEST") != NULL);
        reply_free(&r);

        /* Outside the prefix (like USB): copied into <data>/pkg-stage first. */
        char usb_pkg[512];
        snprintf(usb_pkg, sizeof usb_pkg, "%s/usbgame.pkg", dl_root);
        fp = fopen(usb_pkg, "wb");
        CHECK(fp != NULL);
        if (fp) { fputs("PKGDATA2", fp); fclose(fp); }
        snprintf(body, sizeof body, "{\"path\":\"%s\"}", usb_pkg);
        r = http_post_json("/api/files/pkg/install", body);
        CHECK(r.status == 200);
        j = cJSON_Parse(r.body);
        op = last_op_id(j);
        cJSON_Delete(j);
        reply_free(&r);
        CHECK(op > 0 && wait_file_op_done(op, 5000));
        CHECK(g_pkg_calls[0] == 2 && strstr(g_pkg_last_target, "/pkg-stage/pkg-") != NULL);
        struct stat sst;
        CHECK(stat(g_pkg_last_target, &sst) == 0 && sst.st_size == 8);

        /* Refused by the PS5: op fails with the code. */
        char bad_pkg[512];
        snprintf(bad_pkg, sizeof bad_pkg, "%s/bad.pkg", data_dir);
        fp = fopen(bad_pkg, "wb");
        if (fp) { fputs("X", fp); fclose(fp); }
        snprintf(body, sizeof body, "{\"path\":\"%s\"}", bad_pkg);
        r = http_post_json("/api/files/pkg/install", body);
        j = cJSON_Parse(r.body);
        op = last_op_id(j);
        cJSON_Delete(j);
        reply_free(&r);
        CHECK(op > 0 && !wait_file_op_done(op, 5000));

        /* /api/queue on a plain .pkg link: native handoff, not a queue job. */
        r = http_post_json("/api/sources/upload",
                           "{\"name\":\"Pkg Source\",\"packages\":[{\"title\":\"Handoff Game\","
                           "\"titleId\":\"PPSA00002\",\"downloadLinks\":[{\"name\":\"Game.pkg\","
                           "\"url\":\"http://127.0.0.1:1/Game.pkg\"}]}]}");
        CHECK(r.status == 200);
        reply_free(&r);
        r = http_get("/api/library");
        j = cJSON_Parse(r.body);
        reply_free(&r);
        int64_t hand_pid = -1;
        const cJSON *pk = NULL;
        cJSON_ArrayForEach(pk, cJSON_GetObjectItemCaseSensitive(j, "packages"))
        {
            const char *t = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(pk, "title"));
            if (t && strcmp(t, "Handoff Game") == 0)
                hand_pid = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(pk, "id"));
        }
        cJSON_Delete(j);
        CHECK(hand_pid >= 0);
        snprintf(body, sizeof body, "{\"packageId\":%lld,\"linkIndex\":0}", (long long)hand_pid);
        r = http_post_json("/api/queue", body);
        if (r.status != 200)
            fprintf(stderr, "queue handoff: pid=%lld status=%d body=%s\n", (long long)hand_pid, r.status, r.body ? r.body : "");
        CHECK(r.status == 200);
        CHECK(r.body && strstr(r.body, "\"kind\":\"native-pkg\"") != NULL);
        reply_free(&r);
        CHECK(g_pkg_calls[1] == 1 && strstr(g_pkg_last_target, "/api/native-pkg/proxy/") != NULL);

        /* Installed-game delete job. */
        r = http_post_json("/api/installed-games/delete", "{\"titleId\":\"PPSA00001\"}");
        CHECK(r.status == 200);
        reply_free(&r);
        bool del_done = false;
        for (int i = 0; i < 100 && !del_done; i++)
        {
            r = http_get("/api/installed-games/delete/status?titleId=PPSA00001");
            del_done = r.body && strstr(r.body, "\"completed\"") != NULL;
            reply_free(&r);
            if (!del_done)
                usleep(20000);
        }
        CHECK(del_done && g_pkg_calls[2] == 1);
        r = http_post_json("/api/installed-games/delete", "{\"titleId\":\"../etc\"}");
        CHECK(r.status == 200);
        reply_free(&r);
        bool del_failed = false;
        for (int i = 0; i < 100 && !del_failed; i++)
        {
            r = http_get("/api/installed-games/delete/status?titleId=../etc");
            del_failed = r.body && strstr(r.body, "\"failed\"") != NULL;
            reply_free(&r);
            if (!del_failed)
                usleep(20000);
        }
        CHECK(del_failed && g_pkg_calls[2] == 1);
        wb_pkg_set_test_hook(NULL);
    }

    /* 7c. URL normalizer, provider parity, and multipart archive detection */
    {
        char out[2048];
        CHECK(wb_normalize_download_url("  https://example.com/a?x=1&amp;y=2#My Game.rar  ", out, sizeof out));
        CHECK(strcmp(out, "https://example.com/a?x=1&y=2") == 0);
        CHECK(wb_normalize_download_url("https://example.com/f?a=1&#38;b=2&#x26;c=3", out, sizeof out));
        CHECK(strcmp(out, "https://example.com/f?a=1&b=2&c=3") == 0);
        /* base64("https://example.com/b64.pkg#frag") */
        CHECK(wb_normalize_download_url("aHR0cHM6Ly9leGFtcGxlLmNvbS9iNjQucGtnI2ZyYWc=", out, sizeof out));
        CHECK(strcmp(out, "https://example.com/b64.pkg") == 0);
        CHECK(!wb_normalize_download_url("javascript:alert(1)", out, sizeof out));
        CHECK(!wb_normalize_download_url("https://example.com/bad\nline", out, sizeof out));

        CHECK(wb_resolver_is_supported_url("https://buzzheavier.com/abc"));
        CHECK(wb_resolver_is_supported_url("https://bzzhr.co/abc"));
        CHECK(wb_resolver_is_supported_url("https://bzzhr.to/abc"));
        CHECK(wb_resolver_is_supported_url("https://datanodes.to/abc"));
        CHECK(wb_resolver_is_supported_url("https://www.mediafire.com/file/abc"));
        CHECK(wb_resolver_is_supported_url("https://pixeldrain.com/u/abc"));
        CHECK(!wb_resolver_is_supported_url("https://vik1ngf1le.online/f/abc"));

        int part_idx = 0;
        CHECK(wb_archive_is_multipart_name("Game.part01.rar", &part_idx) && part_idx == 1);
        CHECK(wb_archive_is_multipart_name("Game.7z.003", &part_idx) && part_idx == 3);
        CHECK(wb_archive_is_multipart_name("Game.r00", &part_idx) && part_idx == 2);
        CHECK(!wb_archive_is_multipart_name("Game.zip", &part_idx));
    }

    /* 7d. Native PS5 browser open, guard page, direct redirect, and capture session flow */
    {
        wb_browser_set_test_hook(browser_hook);
        g_browser_launches = 0;
        g_browser_last_uri[0] = '\0';

        /* Browser-only direct open */
        http_reply_t r = http_post_json("/api/browser/open",
                                        "{\"url\":\"https://vik1ngf1le.online/f/test#Game File\",\"guarded\":false}");
        CHECK(r.status == 200);
        CHECK(r.body && strstr(r.body, "\"sessionId\":0") != NULL);
        CHECK(g_browser_launches == 1 && strcmp(g_browser_last_uri, "https://vik1ngf1le.online/f/test") == 0);
        reply_free(&r);

        /* Browser-only guarded open */
        r = http_post_json("/api/browser/open",
                           "{\"url\":\"https://rootz.so/d/xyz\",\"guarded\":true}");
        CHECK(r.status == 200);
        CHECK(g_browser_launches == 2 && strstr(g_browser_last_uri, "/api/browser/guard?url=") != NULL);
        reply_free(&r);

        /* Guard HTML, guard status, and direct 302 redirect */
        char q[1024];
        snprintf(q, sizeof q, "/api/browser/guard?url=http://127.0.0.1:%u/blob.bin", (unsigned)g_file_port);
        r = http_get(q);
        CHECK(r.status == 200 && r.body && strstr(r.body, "Wings Browser Guard") != NULL);
        reply_free(&r);

        snprintf(q, sizeof q, "/api/browser/guard/status?url=http://127.0.0.1:%u/blob.bin", (unsigned)g_file_port);
        r = http_get(q);
        CHECK(r.status == 200 && r.body && strstr(r.body, "\"reachable\":true") != NULL);
        reply_free(&r);

        snprintf(q, sizeof q, "/api/browser/direct?url=http://127.0.0.1:%u/blob.bin", (unsigned)g_file_port);
        r = http_get(q);
        CHECK(r.status == 302);
        reply_free(&r);

        /* Manual capture session: open -> auth -> noise reject -> real candidate -> completed */
        char cap_open[512];
        snprintf(cap_open, sizeof cap_open,
                 "{\"url\":\"http://127.0.0.1:%u/blob.bin\",\"guarded\":true,\"packageId\":99,\"linkIndex\":0}",
                 (unsigned)g_file_port);
        r = http_post_json("/api/browser/open", cap_open);
        CHECK(r.status == 200);
        cJSON *cj = cJSON_Parse(r.body);
        int64_t csid = (int64_t)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(cj, "sessionId"));
        CHECK(csid > 0);
        cJSON_Delete(cj);
        reply_free(&r);

        snprintf(q, sizeof q, "/api/browser/capture/status?sessionId=%lld", (long long)csid);
        r = http_get(q);
        CHECK(r.status == 200 && r.body && strstr(r.body, "\"status\":\"watching\"") != NULL);
        reply_free(&r);

        char auth_body[512];
        snprintf(auth_body, sizeof auth_body,
                 "{\"sessionId\":%lld,\"host\":\"127.0.0.1\",\"headers\":\"Cookie: sid=1\\nUser-Agent: TestUA\"}",
                 (long long)csid);
        r = http_post_json("/api/browser/capture/auth", auth_body);
        CHECK(r.status == 200);
        reply_free(&r);

        snprintf(q, sizeof q, "/api/browser/capture/auth/status?sessionId=%lld", (long long)csid);
        r = http_get(q);
        CHECK(r.status == 200 && r.body && strstr(r.body, "\"authCaptured\":true") != NULL);
        reply_free(&r);

        char cand_body[512];
        snprintf(cand_body, sizeof cand_body,
                 "{\"sessionId\":%lld,\"url\":\"https://google-analytics.com/collect.js\"}",
                 (long long)csid);
        r = http_post_json("/api/browser/capture/candidate", cand_body);
        CHECK(r.status == 200);
        reply_free(&r);

        snprintf(cand_body, sizeof cand_body,
                 "{\"sessionId\":%lld,\"url\":\"http://127.0.0.1:%u/blob.bin\"}",
                 (long long)csid, (unsigned)g_file_port);
        r = http_post_json("/api/browser/capture/candidate", cand_body);
        CHECK(r.status == 200);
        reply_free(&r);

        snprintf(q, sizeof q, "/api/browser/capture/status?sessionId=%lld", (long long)csid);
        r = http_get(q);
        CHECK(r.status == 200 && r.body && strstr(r.body, "\"status\":\"completed\"") != NULL);
        reply_free(&r);

        r = http_get("/api/browser/inject/ping?sessionId=0&type=installed");
        CHECK(r.status == 200);
        reply_free(&r);
        wb_browser_set_test_hook(NULL);
    }

    /* 7e. Loopback PKG streaming proxy: HEAD, 200 OK, 206 Partial Content, 416, 404 */
    {
        char up_url[256], proxy_url[256], perr[128] = {0};
        snprintf(up_url, sizeof up_url, "http://127.0.0.1:%u/game.pkg", (unsigned)g_file_port);
        CHECK(wb_pkg_proxy_register(up_url, NULL, NULL, NULL, "TestGame.pkg",
                                    NULL, NULL, proxy_url, sizeof proxy_url, perr, sizeof perr) == 0);
        const char *proxy_path = strstr(proxy_url, "/api/native-pkg/proxy/");
        CHECK(proxy_path != NULL);
        if (proxy_path)
        {
            http_reply_t r = http_call_hdr("HEAD", proxy_path, NULL);
            CHECK(r.status == 200 && r.body_len == 0);
            reply_free(&r);

            r = http_call_hdr("GET", proxy_path, "Range: bytes=100-199");
            CHECK(r.status == 206 && r.body_len == 100 && memcmp(r.body, g_test_payload + 100, 100) == 0);
            reply_free(&r);

            r = http_call_hdr("GET", proxy_path, "Range: bytes=99999999-");
            CHECK(r.status == 416);
            reply_free(&r);

            r = http_call_hdr("GET", proxy_path, NULL);
            CHECK(r.status == 200 && r.body_len == TEST_FILE_SIZE &&
                  memcmp(r.body, g_test_payload, TEST_FILE_SIZE) == 0);
            reply_free(&r);
        }
        http_reply_t r404 = http_get("/api/native-pkg/proxy/0000000000000000000000000000000000000000000000000000000000000000.pkg");
        CHECK(r404.status == 404);
        reply_free(&r404);
    }

    /* 7f. 1.01x streaming ZIP extraction & rolling-delete multipart extraction */
    {
        char stream_dir[512], stream_url[256];
        snprintf(stream_dir, sizeof stream_dir, "%s/stream-out", dl_root);
        snprintf(stream_url, sizeof stream_url, "http://127.0.0.1:%u/stream.zip", (unsigned)g_file_port);
        wb_archive_stream_req_t sreq;
        memset(&sreq, 0, sizeof sreq);
        sreq.url = stream_url;
        sreq.filename = "stream.zip";
        sreq.dest_dir = stream_dir;
        sreq.collision = WB_COLLISION_OVERWRITE;
        sreq.stage_atomic = true;
        wb_archive_extract_out_t sout;
        CHECK(wb_archive_extract_stream(&sreq, &sout) == WB_ARCH_OK);
        CHECK(sout.files_extracted == 1);

        char check_path[512];
        snprintf(check_path, sizeof check_path, "%s/streamed/data.txt", stream_dir);
        size_t slen = 0;
        char serr[128] = {0};
        char *sbuf = wb_read_file_bounded(check_path, 1024, &slen, serr, sizeof serr);
        CHECK(sbuf != NULL && strcmp(sbuf, "wings-stream-extract-payload-0123456789") == 0);
        free(sbuf);

        /* Rolling-delete 2-part split ZIP */
        char mp_dir[512], p1[256], p2[256];
        snprintf(mp_dir, sizeof mp_dir, "%s/mp-out", dl_root);
        snprintf(p1, sizeof p1, "http://127.0.0.1:%u/split.zip.001", (unsigned)g_file_port);
        snprintf(p2, sizeof p2, "http://127.0.0.1:%u/split.zip.002", (unsigned)g_file_port);
        wb_archive_part_t parts[2] = {
            {p1, "split.zip.001", 0},
            {p2, "split.zip.002", 0}
        };
        wb_archive_multipart_req_t mreq;
        memset(&mreq, 0, sizeof mreq);
        mreq.parts = parts;
        mreq.part_count = 2;
        mreq.dest_dir = mp_dir;
        mreq.collision = WB_COLLISION_OVERWRITE;
        mreq.stage_atomic = true;
        wb_archive_extract_out_t mout;
        CHECK(wb_archive_extract_multipart_rolling(&mreq, &mout) == WB_ARCH_OK);
        CHECK(mout.files_extracted == 1);
        snprintf(check_path, sizeof check_path, "%s/streamed/data.txt", mp_dir);
        sbuf = wb_read_file_bounded(check_path, 1024, &slen, serr, sizeof serr);
        CHECK(sbuf != NULL && strcmp(sbuf, "wings-stream-extract-payload-0123456789") == 0);
        free(sbuf);
    }

    /* 8. /api/shutdown */
    {
        http_reply_t r = http_post_json("/api/shutdown", "{}");
        CHECK(r.status == 200);
        reply_free(&r);
    }

    pthread_join(backend_tid, NULL);

    wb_files_shutdown();
    wb_queue_shutdown();
    wb_pkg_proxy_shutdown();
    wb_resolver_shutdown();
    wb_debrid_shutdown();
    wb_catalog_shutdown();
    wb_config_shutdown();
    close(listen_fd);
    curl_global_cleanup();
    wb_log_shutdown();

    g_file_server_stop = 1;
    shutdown(g_file_listen_fd, SHUT_RDWR);
    close(g_file_listen_fd);
    pthread_join(file_srv_tid, NULL);
    free(g_test_payload);
    free(g_test_zip_buf);

    rm_rf(tmp_root);

    if (g_failures > 0)
    {
        fprintf(stderr, "backend_test: %d check(s) failed\n", g_failures);
        return 1;
    }
    printf("backend_test: all checks passed\n");
    return 0;
}
