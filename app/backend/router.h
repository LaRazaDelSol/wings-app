/* Wings native backend - HTTP route dispatcher.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_ROUTER_H
#define WINGS_BACKEND_ROUTER_H

#include "server.h"

/* Dispatch an incoming HTTP request to the matching API or appdb handler. */
void wb_router_handle(const wb_http_req_t *req);

#endif /* WINGS_BACKEND_ROUTER_H */
