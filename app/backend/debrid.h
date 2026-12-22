/* Wings native backend - Real-Debrid and TorBox API integration.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_DEBRID_H
#define WINGS_BACKEND_DEBRID_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "config.h"

typedef enum
{
    WB_DEBRID_REAL_DEBRID = 0,
    WB_DEBRID_TORBOX = 1
} wb_debrid_service_t;

typedef struct
{
    char url[2048];
    char filename[256];
    char host[128];
    int64_t filesize;
} wb_debrid_resolved_t;

int wb_debrid_init(void);
void wb_debrid_shutdown(void);

/* Parse "real-debrid" / "realdebrid" / "torbox". */
bool wb_debrid_parse_service(const char *name, wb_debrid_service_t *out);

/* Before GET /api/settings (as Pegasus DL did): re-check each service that has a token and was never
 * checked, was checked over 6 h ago, or failed over 60 s ago. Without this the app sees
 * valid=false / no domains after every start and sends debrid-capable links to the browser. */
void wb_debrid_ensure_fresh(void);

/* POST /api/debrid/refresh: validates token + fetches supported hosters/domains. */
cJSON *wb_debrid_refresh_json(wb_debrid_service_t service, int *out_status, char *err, size_t err_sz);

/* Resolve a single hoster or magnet/torrent URL to a direct CDN download link. */
int wb_debrid_unrestrict_url(wb_debrid_service_t service, const char *link_url,
                             wb_debrid_resolved_t *out, char *err, size_t err_sz);

/* POST /api/debrid/queue (initial packageId/linkIndex or selectionId/indexes). */
cJSON *wb_debrid_queue_request(const cJSON *body, int *out_status, char *err, size_t err_sz);

#endif /* WINGS_BACKEND_DEBRID_H */
