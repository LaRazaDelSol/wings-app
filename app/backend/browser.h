/* Wings native backend - PS5 browser launcher, guard page, and probe ELF helper.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_BROWSER_H
#define WINGS_BACKEND_BROWSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "server.h"

void wb_browser_set_port(uint16_t port);
uint16_t wb_browser_get_port(void);

/* Build the loopback guarded URL http://127.0.0.1:<port>/api/browser/guard?url=...(&sessionId=...). */
bool wb_browser_build_guard_url(const char *target_url, int64_t session_id,
                                char *out, size_t out_sz);

/* Launch the PS5 system web browser at target_url (or via the loopback guard page when guarded=true).
 * On PS5, loads libSceUserService.sprx and libSceSystemService.sprx lazily via sceKernelLoadStartModule. */
int wb_browser_open_url(const char *target_url, bool guarded, int64_t session_id,
                        char *err, size_t err_sz);

/* Stream a helper probe ELF (if present on disk) to elfldr on 127.0.0.1:9021. */
int wb_browser_spawn_probe_elf(const char *elf_path, char *err, size_t err_sz);

/* HTTP handlers for the browser guard interstitial flow. */
void wb_browser_handle_guard(const wb_http_req_t *req);
void wb_browser_handle_guard_status(const wb_http_req_t *req);
void wb_browser_handle_direct(const wb_http_req_t *req);

#ifdef WINGS_BACKEND_TEST
typedef int (*wb_browser_test_hook_t)(const char *launched_uri);
void wb_browser_set_test_hook(wb_browser_test_hook_t hook);
#endif

#endif /* WINGS_BACKEND_BROWSER_H */
