/* Wings native backend - high-speed archive extraction (libarchive: ZIP, 7z, RAR/RAR5, TAR).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Uses 2-4 MiB aligned write buffers to stay near /data UFS sequential ceiling,
 * zip-slip path sanitization, password retry support, and ShadowMountPlus-safe
 * hidden temp staging with atomic rename on completion.
 */
#ifndef WINGS_BACKEND_ARCHIVE_H
#define WINGS_BACKEND_ARCHIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum
{
    WB_ARCH_FMT_NONE = 0,
    WB_ARCH_FMT_ZIP,
    WB_ARCH_FMT_7Z,
    WB_ARCH_FMT_RAR,
    WB_ARCH_FMT_TAR
} wb_archive_format_t;

typedef enum
{
    WB_ARCH_OK = 0,
    WB_ARCH_NEED_PASSWORD = 1,
    WB_ARCH_CANCELLED = 2,
    WB_ARCH_STREAM_UNSUPPORTED = 3,
    WB_ARCH_ERROR = -1
} wb_archive_result_t;

typedef enum
{
    WB_COLLISION_OVERWRITE = 0,
    WB_COLLISION_SKIP,
    WB_COLLISION_RENAME
} wb_collision_policy_t;

typedef struct
{
    int64_t extracted_bytes_done;
    int64_t extracted_total_bytes;
    int64_t current_entry_bytes_done;
    int64_t current_entry_size;
    int64_t files_done;
    char current_entry[256];
} wb_archive_progress_t;

typedef bool (*wb_archive_cancel_fn)(void *userdata);
typedef void (*wb_archive_progress_fn)(const wb_archive_progress_t *progress, void *userdata);

typedef struct
{
    const char *archive_path;
    const char *dest_dir;
    const char *password;            /* Optional (NULL or empty if none) */
    wb_collision_policy_t collision;
    bool stage_atomic;               /* Extract into hidden dir on same FS, rename on success */
    wb_archive_cancel_fn cancel_cb;
    wb_archive_progress_fn progress_cb;
    void *userdata;
} wb_archive_extract_req_t;

typedef struct
{
    wb_archive_result_t result;
    wb_archive_format_t format;
    int64_t bytes_extracted;
    int64_t files_extracted;
    char output_path[512];
    char error[256];
} wb_archive_extract_out_t;

/* Detect archive format by filename extension (case-insensitive). */
wb_archive_format_t wb_archive_detect_format(const char *path_or_name);
const char *wb_archive_format_name(wb_archive_format_t fmt);
wb_collision_policy_t wb_collision_from_string(const char *s);

/* Returns true for multi-part archive names (.part01.rar, .7z.001, .zip.001, .r00).
 * When out_part_index is non-NULL, writes the 1-based part number. */
bool wb_archive_is_multipart_name(const char *filename, int *out_part_index);

/* Extract an archive synchronously on the calling worker thread. */
wb_archive_result_t wb_archive_extract(const wb_archive_extract_req_t *req,
                                       wb_archive_extract_out_t *out);

typedef struct
{
    const char *url;
    const char *filename;
    const char *dest_dir;
    const char *cookie;
    const char *referer;
    const char *user_agent;
    const char *password;
    int64_t expected_size;
    wb_collision_policy_t collision;
    bool stage_atomic;
    wb_archive_cancel_fn cancel_cb;
    wb_archive_progress_fn progress_cb;
    void *userdata;
} wb_archive_stream_req_t;

/* Stream-extract a single remote archive directly over HTTP(S) into dest_dir (~1.01x disk).
 * Uses HTTP Range requests for seekable containers (ZIP/7z/RAR) and returns
 * WB_ARCH_STREAM_UNSUPPORTED when upstream does not support Range seeks so callers
 * can fall back to standard download-then-extract. */
wb_archive_result_t wb_archive_extract_stream(const wb_archive_stream_req_t *req,
                                              wb_archive_extract_out_t *out);

typedef struct
{
    const char *url;
    const char *filename;
    int64_t expected_size;
} wb_archive_part_t;

typedef struct
{
    const wb_archive_part_t *parts;
    size_t part_count;
    const char *dest_dir;
    const char *cookie;
    const char *referer;
    const char *user_agent;
    const char *password;
    wb_collision_policy_t collision;
    bool stage_atomic;
    wb_archive_cancel_fn cancel_cb;
    wb_archive_progress_fn progress_cb;
    void *userdata;
} wb_archive_multipart_req_t;

/* Rolling-window download -> extract -> delete for multi-part archive sets
 * (.part01.rar..partN.rar, .7z.001..N, .zip.001..N). Deletes each volume once
 * libarchive advances past it to keep peak temporary disk usage to ~1-2 volumes. */
wb_archive_result_t wb_archive_extract_multipart_rolling(const wb_archive_multipart_req_t *req,
                                                         wb_archive_extract_out_t *out);

#endif /* WINGS_BACKEND_ARCHIVE_H */
