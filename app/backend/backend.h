/* Wings native backend - shared definitions and module interfaces.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_H
#define WINGS_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#define WINGS_BACKEND_PORT 6970
#define WINGS_BACKEND_VERSION "1.0.0"
#ifndef WINGS_BACKEND_BUILD
#define WINGS_BACKEND_BUILD "dev"
#endif
#define WINGS_BACKEND_NAME "wings-backend"
#define WINGS_BACKEND_DEFAULT_DATA_DIR "/data/wings-dl"
/* Pegasus DL's settings, read once when Wings DL has none of its own. */
#define WINGS_BACKEND_PEGASUS_CONFIG "/data/pegasus-dl/config.json"
#define WINGS_BACKEND_DEFAULT_DOWNLOAD_ROOT "/data/homebrew"
#define WINGS_BACKEND_DEFAULT_CONNECTIONS 8
#define WINGS_BACKEND_MAX_CONNECTIONS 16

/* Runtime configuration paths (overridable via WINGS_BACKEND_DATA_DIR for host tests). */
const char *wb_data_dir(void);
void wb_set_data_dir(const char *dir);

/* Embedded CA bundle (generated into build/backend/ca.h from assets/ca-bundle.crt). */
const char *wb_ca_bundle_pem(void);
size_t wb_ca_bundle_len(void);

/* Logging (ring buffer exposed via /api/logs). */
void wb_log_init(void);
void wb_log_shutdown(void);
void wb_log(const char *level, const char *component, const char *fmt, ...);
void wb_log_clear(void);
cJSON *wb_log_snapshot_json(int64_t since_seq);

/* Monotonic & wall-clock time helpers. */
int64_t wb_now_sec(void);
int64_t wb_now_ms(void);
int64_t wb_mono_ms(void);

/* Filesystem & string helpers. */
int wb_mkdir_p(const char *path, unsigned mode);
int wb_write_file_atomic(const char *path, const void *data, size_t len, char *err, size_t err_sz);
char *wb_read_file_bounded(const char *path, size_t max_bytes, size_t *out_len, char *err, size_t err_sz);
bool wb_normalize_path(const char *in, char *out, size_t out_sz);
bool wb_valid_filename(const char *name);
void wb_url_decode(const char *src, char *dst, size_t dst_sz);
bool wb_query_param(const char *query, const char *key, char *out, size_t out_sz);
bool wb_normalize_download_url(const char *raw, char *out, size_t out_sz);

#endif /* WINGS_BACKEND_H */
