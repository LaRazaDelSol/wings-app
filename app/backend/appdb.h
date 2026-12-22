/* Wings native backend - installed PS5 titles (/appdb) and art serving.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_APPDB_H
#define WINGS_BACKEND_APPDB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

/* Build JSON response for GET /appdb (reads /system_data/priv/mms/app.db via sqlite3
 * when available, plus /user/appmeta/<TITLE_ID>/param.json metadata). */
cJSON *wb_appdb_list_json(void);

/* Serve /appdb/icon?id=<TITLE_ID> or /appdb/pic0?id=<TITLE_ID> over HTTP fd.
 * Returns true if the request matched an art route and a response was sent. */
bool wb_appdb_serve_art(int fd, const char *path, const char *query);

/* GET /api/apr-emu/versions */
cJSON *wb_appdb_apr_versions_json(void);

/* POST /api/apr-emu/update/start */
cJSON *wb_appdb_apr_update_start(const char *title_id, const char *version_id,
                                 int *out_status, char *err, size_t err_sz);

/* GET /api/apr-emu/update/status or /api/apr-emu/restore/status */
cJSON *wb_appdb_apr_status_json(const char *query, int *out_status, char *err, size_t err_sz);

/* POST /api/installed-games/delete */
cJSON *wb_appdb_delete_game_start(const char *title_id, int *out_status, char *err, size_t err_sz);

/* GET /api/installed-games/delete/status */
cJSON *wb_appdb_delete_game_status(const char *query, int *out_status, char *err, size_t err_sz);

#endif /* WINGS_BACKEND_APPDB_H */
