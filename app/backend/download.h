/* Wings native backend - high-throughput multi-core async download engine.
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Architecture (driven by PS5 console benchmarks):
 *  - Decoupled async writer thread with 4 MiB aligned ring slots (48 MiB cap)
 *    draining via pwrite() to hit ~210+ MB/s on /data UFS without blocking curl.
 *  - Multi-worker curl_multi_poll (2 worker threads when connections >= 4) to
 *    spread TLS decryption and socket syscalls across PS5 CPU cores.
 *  - Dynamic range chunking with tail work-stealing (4 MiB floor), 3s stall
 *    reconnects with progress-reset retries, and mid-transfer 403/410 URL refresh.
 *  - Checkpointed .wings.part + .wings.state resume surviving connection changes.
 */
#ifndef WINGS_BACKEND_DOWNLOAD_H
#define WINGS_BACKEND_DOWNLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WB_DL_MAX_CONNECTIONS 16
#define WB_DL_SLOT_SIZE (4u * 1024u * 1024u)
#define WB_DL_RING_SLOTS 12

typedef enum
{
    WB_DL_OK = 0,
    WB_DL_PAUSED = 1,
    WB_DL_CANCELLED = 2,
    WB_DL_ERROR = -1
} wb_dl_result_t;

typedef struct
{
    int64_t bytes_done;
    int64_t total_bytes;
    int64_t speed_bps;
    int64_t eta_seconds;
    bool supports_resume;
    bool resumed;
    int active_connections;
} wb_dl_progress_t;

/* Return true to pause or cancel an active transfer. */
typedef bool (*wb_dl_control_fn)(void *userdata, bool *out_paused, bool *out_cancelled);

/* Periodic progress notification (~4 Hz). */
typedef void (*wb_dl_progress_fn)(const wb_dl_progress_t *progress, void *userdata);

/* Optional callback invoked on HTTP 403/410 to refresh an expiring hoster/debrid URL.
 * Return 0 and populate new_url (and optional new_cookie/new_referer) to hot-swap. */
typedef int (*wb_dl_refresh_url_fn)(void *userdata, char *new_url, size_t new_url_sz,
                                    char *new_cookie, size_t new_cookie_sz,
                                    char *new_referer, size_t new_referer_sz);

typedef struct
{
    const char *url;
    const char *dest_path;          /* Final destination file path */
    const char *cookie;             /* Optional Cookie header */
    const char *referer;            /* Optional Referer header */
    const char *user_agent;         /* Optional User-Agent override */
    int connections;                /* 1..WB_DL_MAX_CONNECTIONS */
    int64_t expected_size;          /* Optional hint (0 if unknown) */
    wb_dl_control_fn control_cb;
    wb_dl_progress_fn progress_cb;
    wb_dl_refresh_url_fn refresh_cb;
    void *userdata;
} wb_dl_request_t;

typedef struct
{
    wb_dl_result_t result;
    int64_t bytes_done;
    int64_t total_bytes;
    bool supports_resume;
    bool resumed;
    char final_url[2048];
    char detected_filename[256];
    char content_type[128];
    char error[256];
} wb_dl_outcome_t;

/* Run a download synchronously on the calling worker thread. */
wb_dl_result_t wb_download_run(const wb_dl_request_t *req, wb_dl_outcome_t *out);

/* Remove any .wings.part / .wings.state sidecar files for dest_path. */
void wb_download_cleanup_partial(const char *dest_path);

#endif /* WINGS_BACKEND_DOWNLOAD_H */
