/* Wings native backend - multithreaded HTTP/1.1 server.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "server.h"
#include "backend.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define WB_HTTP_HEAD_LIMIT 16384
#define WB_HTTP_BODY_LIMIT (32u * 1024u * 1024u)
#define WB_HTTP_FILE_CHUNK (256u * 1024u)
#define WB_HTTP_MAX_WORKERS 32

static atomic_bool g_stopping = false;
static atomic_int g_active_workers = 0;

void wb_server_request_stop(void)
{
    atomic_store(&g_stopping, true);
}

void wb_server_reset(void)
{
    atomic_store(&g_stopping, false);
}

bool wb_server_stopping(void)
{
    return atomic_load(&g_stopping);
}

int wb_server_open(uint16_t port, bool bind_any)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(bind_any ? INADDR_ANY : INADDR_LOOPBACK);

    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) != 0)
    {
        int saved = errno;
        close(fd);
        return saved == EADDRINUSE ? WB_SERVER_IN_USE : -1;
    }
    if (listen(fd, 32) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

uint16_t wb_server_port(int listen_fd)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    if (getsockname(listen_fd, (struct sockaddr *)&addr, &len) != 0)
        return 0;
    return ntohs(addr.sin_port);
}

bool wb_http_send_all(int fd, const void *buf, size_t len)
{
    const char *p = (const char *)buf;
    while (len > 0)
    {
        ssize_t w = send(fd, p, len, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            return false;
        p += w;
        len -= (size_t)w;
    }
    return true;
}

static bool send_all(int fd, const void *buf, size_t len)
{
    return wb_http_send_all(fd, buf, len);
}

static const char *reason_phrase(int status)
{
    switch (status)
    {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 400: return "Bad Request";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 415: return "Unsupported Media Type";
    case 416: return "Range Not Satisfiable";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    case 507: return "Insufficient Storage";
    default:  return "OK";
    }
}

void wb_http_send_raw(int fd, int status, const char *content_type, const void *data, size_t len)
{
    const char *ct = (content_type && *content_type) ? content_type : "application/octet-stream";
    char head[512];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %zu\r\n"
                     "Cache-Control: no-store\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Connection: close\r\n\r\n",
                     status, reason_phrase(status), ct, len);
    if (n <= 0)
        return;
    if (!send_all(fd, head, (size_t)n))
        return;
    if (data && len > 0)
        send_all(fd, data, len);
}

void wb_http_send_json_str(int fd, int status, const char *json, size_t len)
{
    if (!json)
    {
        json = "{}";
        len = 2;
    }
    wb_http_send_raw(fd, status, "application/json; charset=utf-8", json, len);
}

void wb_http_send_json(int fd, int status, cJSON *body)
{
    char *text = body ? cJSON_PrintUnformatted(body) : NULL;
    cJSON_Delete(body);
    if (!text)
    {
        wb_http_send_json_str(fd, status, "{}", 2);
        return;
    }
    wb_http_send_json_str(fd, status, text, strlen(text));
    free(text);
}

void wb_http_send_error(int fd, int status, const char *message)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj)
    {
        wb_http_send_json_str(fd, status, "{\"error\":\"Internal error\"}", 26);
        return;
    }
    cJSON_AddStringToObject(obj, "error", (message && *message) ? message : reason_phrase(status));
    wb_http_send_json(fd, status, obj);
}

void wb_http_send_file(int fd, const char *file_path, const char *content_type, const char *attachment_name)
{
    if (!file_path || !*file_path)
    {
        wb_http_send_error(fd, 400, "File path is required");
        return;
    }
    int file_fd = open(file_path, O_RDONLY);
    if (file_fd < 0)
    {
        wb_http_send_error(fd, errno == ENOENT ? 404 : 500, strerror(errno));
        return;
    }
    struct stat st;
    if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode))
    {
        close(file_fd);
        wb_http_send_error(fd, 404, "Not a regular file");
        return;
    }

    const char *ct = (content_type && *content_type) ? content_type : "application/octet-stream";
    char disp[512] = {0};
    if (attachment_name && *attachment_name)
    {
        char safe[256];
        size_t o = 0;
        for (size_t i = 0; attachment_name[i] && o + 1 < sizeof safe; i++)
        {
            unsigned char c = (unsigned char)attachment_name[i];
            if (c < 0x20 || c == '"' || c == '\\' || c == '/')
                continue;
            safe[o++] = (char)c;
        }
        safe[o] = '\0';
        if (o > 0)
            snprintf(disp, sizeof disp, "Content-Disposition: attachment; filename=\"%s\"\r\n", safe);
    }

    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 200 OK\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %lld\r\n"
                     "%s"
                     "Cache-Control: no-store\r\n"
                     "Connection: close\r\n\r\n",
                     ct, (long long)st.st_size, disp);
    if (n <= 0 || !send_all(fd, head, (size_t)n))
    {
        close(file_fd);
        return;
    }

    char *chunk = malloc(WB_HTTP_FILE_CHUNK);
    if (!chunk)
    {
        close(file_fd);
        return;
    }
    for (;;)
    {
        ssize_t r = read(file_fd, chunk, WB_HTTP_FILE_CHUNK);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            break;
        if (!send_all(fd, chunk, (size_t)r))
            break;
    }
    free(chunk);
    close(file_fd);
}

/* ----------------------------------------------------------- client loop -- */

typedef struct
{
    int client_fd;
    wb_http_handler_fn handler;
} wb_client_ctx_t;

static void serve_client(int client_fd, wb_http_handler_fn handler)
{
    int one = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

    char *head_buf = malloc(WB_HTTP_HEAD_LIMIT + 1);
    if (!head_buf)
    {
        close(client_fd);
        return;
    }

    size_t got = 0;
    char *head_end = NULL;
    while (!head_end)
    {
        if (got >= WB_HTTP_HEAD_LIMIT)
        {
            wb_http_send_error(client_fd, 431, "Request headers too large");
            free(head_buf);
            close(client_fd);
            return;
        }
        ssize_t r = recv(client_fd, head_buf + got, WB_HTTP_HEAD_LIMIT - got, 0);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
        {
            free(head_buf);
            close(client_fd);
            return;
        }
        got += (size_t)r;
        head_buf[got] = '\0';
        head_end = strstr(head_buf, "\r\n\r\n");
    }

    size_t head_len = (size_t)(head_end - head_buf) + 4;
    head_end[2] = '\0';

    wb_http_req_t req;
    memset(&req, 0, sizeof req);
    req.fd = client_fd;

    char *line_end = strstr(head_buf, "\r\n");
    if (!line_end)
    {
        wb_http_send_error(client_fd, 400, "Malformed request line");
        free(head_buf);
        close(client_fd);
        return;
    }
    *line_end = '\0';

    char raw_target[3072] = {0};
    char version[16] = {0};
    if (sscanf(head_buf, "%15s %3071s %15s", req.method, raw_target, version) != 3 ||
        strncmp(version, "HTTP/1.", 7) != 0)
    {
        wb_http_send_error(client_fd, 400, "Invalid HTTP request");
        free(head_buf);
        close(client_fd);
        return;
    }

    char *qmark = strchr(raw_target, '?');
    if (qmark)
    {
        *qmark = '\0';
        snprintf(req.query, sizeof req.query, "%s", qmark + 1);
    }
    snprintf(req.path, sizeof req.path, "%s", raw_target);

    size_t content_length = 0;
    bool has_length = false;
    for (char *line = line_end + 2; *line;)
    {
        char *end = strstr(line, "\r\n");
        if (!end)
            break;
        *end = '\0';
        char *colon = strchr(line, ':');
        if (colon)
        {
            *colon = '\0';
            char *val = colon + 1;
            while (*val == ' ' || *val == '\t')
                val++;
            size_t vlen = strlen(val);
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t'))
                val[--vlen] = '\0';
            if (strcasecmp(line, "Content-Length") == 0)
            {
                char *ep = NULL;
                unsigned long long parsed = strtoull(val, &ep, 10);
                if (ep && *ep == '\0' && val[0] != '-')
                {
                    content_length = (size_t)parsed;
                    has_length = true;
                }
            }
            else if (strcasecmp(line, "Content-Type") == 0)
            {
                snprintf(req.content_type, sizeof req.content_type, "%s", val);
            }
            else if (strcasecmp(line, "Host") == 0)
            {
                snprintf(req.host, sizeof req.host, "%s", val);
            }
            else if (strcasecmp(line, "Range") == 0)
            {
                snprintf(req.range, sizeof req.range, "%s", val);
            }
        }
        line = end + 2;
    }

    if (strcmp(req.method, "OPTIONS") == 0)
    {
        const char *opt =
            "HTTP/1.1 204 No Content\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Methods: GET, HEAD, POST, PUT, DELETE, OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type, Range\r\n"
            "Connection: close\r\n\r\n";
        send_all(client_fd, opt, strlen(opt));
        free(head_buf);
        close(client_fd);
        return;
    }

    if (has_length && content_length > WB_HTTP_BODY_LIMIT)
    {
        wb_http_send_error(client_fd, 413, "Request body too large");
        free(head_buf);
        close(client_fd);
        return;
    }

    if (has_length && content_length > 0)
    {
        req.body = malloc(content_length + 1);
        if (!req.body)
        {
            wb_http_send_error(client_fd, 500, "Out of memory");
            free(head_buf);
            close(client_fd);
            return;
        }
        size_t already = got > head_len ? (got - head_len) : 0;
        if (already > content_length)
            already = content_length;
        if (already > 0)
            memcpy(req.body, head_buf + head_len, already);
        size_t have = already;
        while (have < content_length)
        {
            ssize_t r = recv(client_fd, req.body + have, content_length - have, 0);
            if (r < 0 && errno == EINTR)
                continue;
            if (r <= 0)
            {
                free(req.body);
                free(head_buf);
                close(client_fd);
                return;
            }
            have += (size_t)r;
        }
        req.body[content_length] = '\0';
        req.body_len = content_length;
    }

    free(head_buf);
    handler(&req);
    free(req.body);
    close(client_fd);
}

static void *client_thread_main(void *arg)
{
    wb_client_ctx_t *ctx = (wb_client_ctx_t *)arg;
    int fd = ctx->client_fd;
    wb_http_handler_fn handler = ctx->handler;
    free(ctx);
    serve_client(fd, handler);
    atomic_fetch_sub(&g_active_workers, 1);
    return NULL;
}

void wb_server_run(int listen_fd, wb_http_handler_fn handler)
{
    while (!atomic_load(&g_stopping))
    {
        struct pollfd pfd = {.fd = listen_fd, .events = POLLIN};
        int ready = poll(&pfd, 1, 250);
        if (ready < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (ready == 0)
            continue;

        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0)
            continue;

        if (atomic_load(&g_active_workers) >= WB_HTTP_MAX_WORKERS)
        {
            /* Serve inline as backpressure if worker pool is saturated. */
            serve_client(client_fd, handler);
            continue;
        }

        wb_client_ctx_t *ctx = malloc(sizeof *ctx);
        if (!ctx)
        {
            serve_client(client_fd, handler);
            continue;
        }
        ctx->client_fd = client_fd;
        ctx->handler = handler;
        atomic_fetch_add(&g_active_workers, 1);

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attr, 256u * 1024u);
        pthread_t tid;
        if (pthread_create(&tid, &attr, client_thread_main, ctx) != 0)
        {
            atomic_fetch_sub(&g_active_workers, 1);
            free(ctx);
            serve_client(client_fd, handler);
        }
        pthread_attr_destroy(&attr);
    }

    /* Briefly wait for in-flight HTTP handlers to finish before teardown. */
    for (int i = 0; i < 40 && atomic_load(&g_active_workers) > 0; i++)
        usleep(50000);
}
