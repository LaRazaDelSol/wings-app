/* Wings native backend - persistent settings and debrid credentials.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_CONFIG_H
#define WINGS_BACKEND_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

typedef struct
{
    bool configured;
    bool valid;
    bool premium;
    char account_type[64];
    int64_t hoster_count;
    int64_t domain_count;
    int64_t last_checked_at;
    char error[256];
    char **domains;
    size_t domains_len;
} wb_debrid_status_t;

typedef struct
{
    char download_root[512];
    int download_connections;
    char real_debrid_token[512];
    char torbox_token[512];
    bool lan_access; /* listen on all interfaces (Pegasus DL did; phone/PC access). Applies at next start. */
} wb_settings_snapshot_t;

int wb_config_init(void);
void wb_config_shutdown(void);

/* Thread-safe snapshot of current settings. */
void wb_config_snapshot(wb_settings_snapshot_t *out);

/* Update debrid validation status cached in memory (called by debrid module). */
void wb_config_set_debrid_status(bool is_torbox, const wb_debrid_status_t *status);

/* When the stored status of a service was last checked, and whether a token is set / it was valid. */
void wb_config_debrid_check_info(bool is_torbox, bool *configured, bool *valid, int64_t *last_checked_at);

/* Build JSON for GET /api/settings (and POST /api/settings reply). */
cJSON *wb_config_settings_json(void);

/* Apply POST /api/settings JSON body. Returns 0 on success, or -1 with err populated. */
int wb_config_apply_json(const cJSON *body, char *err, size_t err_sz);

/* Free heap fields inside a wb_debrid_status_t. */
void wb_debrid_status_free(wb_debrid_status_t *st);

#endif /* WINGS_BACKEND_CONFIG_H */
