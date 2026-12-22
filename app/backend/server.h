/* Wings native backend - HTTP/1.1 server interface.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_SERVER_H
#define WINGS_BACKEND_SERVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#define WB_SERVER_IN_USE (-2)

typedef struct
{
    int fd;
    char method[16];
    char path[1024];
    char query[2048];
    char host[128];
    char range[128];
    char content_type[128];
    char *body;
    size_t body_len;
} wb_http_req_t;

typedef void (*wb_http_handler_fn)(const wb_http_req_t *req);

int wb_server_open(uint16_t port, bool bind_any);
uint16_t wb_server_port(int listen_fd);
void wb_server_run(int listen_fd, wb_http_handler_fn handler);
void wb_server_request_stop(void);
void wb_server_reset(void);
bool wb_server_stopping(void);

/* Response helpers (all send Connection: close). */
bool wb_http_send_all(int fd, const void *buf, size_t len);
void wb_http_send_json(int fd, int status, cJSON *body);
void wb_http_send_json_str(int fd, int status, const char *json, size_t len);
void wb_http_send_error(int fd, int status, const char *message);
void wb_http_send_raw(int fd, int status, const char *content_type, const void *data, size_t len);
void wb_http_send_file(int fd, const char *file_path, const char *content_type, const char *attachment_name);

#endif /* WINGS_BACKEND_SERVER_H */
