/* Wings native backend - file manager operations (/api/files).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_FILES_H
#define WINGS_BACKEND_FILES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

int wb_files_init(void);
void wb_files_shutdown(void);

/* GET /api/files/operations -> {"operations": [...]} */
cJSON *wb_files_operations_json(void);

/* POST /api/files/mkdir {parent, name} -> FileEntry */
cJSON *wb_files_mkdir(const char *parent, const char *name, int *out_status, char *err, size_t err_sz);

/* POST /api/files/rename {path, name} -> FileEntry */
cJSON *wb_files_rename(const char *path, const char *name, int *out_status, char *err, size_t err_sz);

/* POST /api/files/delete {paths} -> {"operations": [...]} */
cJSON *wb_files_delete(const cJSON *paths, int *out_status, char *err, size_t err_sz);

/* POST /api/files/copy {paths, destination, collision} -> {"operations": [...]} */
cJSON *wb_files_copy(const cJSON *paths, const char *dest, const char *collision,
                     int *out_status, char *err, size_t err_sz);

/* POST /api/files/move {paths, destination, collision} -> {"operations": [...]} */
cJSON *wb_files_move(const cJSON *paths, const char *dest, const char *collision,
                     int *out_status, char *err, size_t err_sz);

/* POST /api/files/extract {paths, destination, collision} -> {"operations": [...]} */
cJSON *wb_files_extract(const cJSON *paths, const char *dest, const char *collision,
                        int *out_status, char *err, size_t err_sz);

/* POST /api/files/extract/password {operationId, password} -> {"operations": [...]} */
cJSON *wb_files_extract_password(int64_t op_id, const char *password,
                                 int *out_status, char *err, size_t err_sz);

/* POST /api/files/pkg/install {path} -> {"operations": [...]} */
cJSON *wb_files_pkg_install(const char *path, int *out_status, char *err, size_t err_sz);

/* POST /api/files/operation/cancel {operationId} */
int wb_files_operation_cancel(int64_t op_id, int *out_status, char *err, size_t err_sz);

/* PUT /api/files/upload?directory=...&name=...&relativePath=... */
int wb_files_upload(const char *directory, const char *name, const char *relative_path,
                    const char *data, size_t len, int *out_status, char *err, size_t err_sz);

#endif /* WINGS_BACKEND_FILES_H */
