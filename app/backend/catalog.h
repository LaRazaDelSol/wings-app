/* Wings native backend - catalog sources, default-sources manifest, and library index.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_CATALOG_H
#define WINGS_BACKEND_CATALOG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

typedef struct
{
    int64_t package_id;
    int64_t link_index;
    int64_t source_id;
    char title_id[32];
    char title[256];
    char version[64];
    char source_name[128];
    char link_name[256];
    char url[2048];
    int64_t size_bytes;
} wb_package_link_info_t;

int wb_catalog_init(void);
void wb_catalog_shutdown(void);

/* Sources API (/api/sources*). */
cJSON *wb_catalog_sources_json(void);
int wb_catalog_add_url(const char *url, char *err, size_t err_sz);
int wb_catalog_upload_json(const char *raw_json, size_t raw_len, char *err, size_t err_sz);
int wb_catalog_delete_source(int64_t source_id, char *err, size_t err_sz);
int wb_catalog_refresh_source(int64_t source_id, char *err, size_t err_sz);
int wb_catalog_set_enabled(int64_t source_id, bool enabled, char *err, size_t err_sz);

/* Default managed sources API (/api/default-sources*). */
cJSON *wb_catalog_default_sources_json(bool force_refresh, int *out_status, char *err, size_t err_sz);
cJSON *wb_catalog_apply_default_sources(int64_t revision, const cJSON *selected_ids,
                                        int *out_status, char *err, size_t err_sz);
void wb_catalog_mark_default_sources_seen(void);

/* Library API (/api/library) - returns heap-allocated JSON string {"packages":[...]}. */
char *wb_catalog_library_json_str(size_t *out_len);

/* Look up a package + download link by ID/index for queue/debrid/resolver dispatch. */
bool wb_catalog_find_link(int64_t package_id, int64_t link_index, wb_package_link_info_t *out);

#endif /* WINGS_BACKEND_CATALOG_H */
