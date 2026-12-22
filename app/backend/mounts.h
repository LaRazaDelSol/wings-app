/* Wings native backend - mount points, storage stats, and directory browsing.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_MOUNTS_H
#define WINGS_BACKEND_MOUNTS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

/* Query filesystem capacity/usage for a path. Returns true on success. */
bool wb_stat_fs(const char *path, int64_t *total_bytes, int64_t *free_bytes, int64_t *used_bytes);

/* Build JSON object {"<array_key>": [...]} listing available storage roots
 * ("mounts" for /api/mounts, "locations" for /api/files/locations). */
cJSON *wb_mounts_json(const char *array_key);

/* Build a single FileEntry JSON object for full_path (returns NULL on stat failure). */
cJSON *wb_entry_json(const char *full_path, const char *name);

/* Build directory listing JSON for /api/browse and /api/files/list. */
cJSON *wb_browse_json(const char *raw_path, bool include_writable, int *out_status, char *err, size_t err_sz);

#endif /* WINGS_BACKEND_MOUNTS_H */
