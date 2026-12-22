/* Wings native backend - loopback streaming proxy for native PS5 PKG installs.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Exposes upstream .pkg URLs as plain http://127.0.0.1:<port>/api/native-pkg/proxy/<token>.pkg
 * with HEAD, 200 OK, 206 Partial Content, 416 Range Not Satisfiable, multi-connection
 * read-ahead into a bounded RAM ring buffer, and mid-stream 403/410 URL refresh so
 * sceAppInstUtilInstallByPackage can stream-install at ~1.01x disk usage.
 */
#ifndef WINGS_BACKEND_PKG_PROXY_H
#define WINGS_BACKEND_PKG_PROXY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "server.h"

typedef int (*wb_pkg_proxy_refresh_fn)(void *userdata,
                                       char *new_url, size_t new_url_sz,
                                       char *new_cookie, size_t new_cookie_sz,
                                       char *new_referer, size_t new_referer_sz);

int wb_pkg_proxy_init(void);
void wb_pkg_proxy_shutdown(void);
void wb_pkg_proxy_set_port(uint16_t port);

/* Returns true when a .pkg URL benefits from loopback proxying (all valid http/https URLs
 * except URLs already pointing at our own loopback proxy). */
bool wb_pkg_proxy_should_wrap(const char *url);

/* Register an upstream .pkg URL and write the loopback proxy URL into out_proxy_url.
 * Probes upstream size/range support lazily or on first request. */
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
                          size_t err_sz);

/* Handle GET / HEAD /api/native-pkg/proxy/<token>.pkg */
void wb_pkg_proxy_handle_request(const wb_http_req_t *req);

#endif /* WINGS_BACKEND_PKG_PROXY_H */
