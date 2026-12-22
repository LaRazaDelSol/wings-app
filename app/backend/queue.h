/* Wings native backend - persistent download queue and worker orchestration.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef WINGS_BACKEND_QUEUE_H
#define WINGS_BACKEND_QUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "catalog.h"

#define WB_QUEUE_DEBRID_NONE (-1)

int wb_queue_init(void);
void wb_queue_shutdown(void);

/* Build {"summary": {...}, "jobs": [...]} for GET /api/queue and mutation replies. */
cJSON *wb_queue_snapshot_json(void);

/* Enqueue an already-resolved direct URL (used by debrid and hoster resolvers).
 * debrid_service is WB_QUEUE_DEBRID_NONE (-1), WB_DEBRID_REAL_DEBRID (0), or WB_DEBRID_TORBOX (1).
 * source_url is the original pre-resolution URL used for mid-transfer 403/410 refresh. */
int wb_queue_enqueue_resolved(const wb_package_link_info_t *pkg,
                              const char *direct_url,
                              const char *filename,
                              const char *cookie,
                              const char *referer,
                              const char *user_agent,
                              int64_t expected_size,
                              int debrid_service,
                              const char *source_url,
                              int64_t *out_job_id,
                              char *err, size_t err_sz);

/* POST /api/queue {packageId, linkIndex} */
cJSON *wb_queue_enqueue_package(int64_t package_id, int64_t link_index,
                                int *out_status, char *err, size_t err_sz);

/* POST /api/queue/direct {url, fileName, contentType} */
cJSON *wb_queue_enqueue_direct(const char *url, const char *filename, const char *content_type,
                               int *out_status, char *err, size_t err_sz);

/* Job lifecycle mutations (all return updated queue snapshot JSON). */
cJSON *wb_queue_pause(int64_t job_id, int *out_status, char *err, size_t err_sz);
cJSON *wb_queue_resume(int64_t job_id, int *out_status, char *err, size_t err_sz);
cJSON *wb_queue_cancel(int64_t job_id, int *out_status, char *err, size_t err_sz);
cJSON *wb_queue_retry(int64_t job_id, int *out_status, char *err, size_t err_sz);
cJSON *wb_queue_clear_finished(void);

/* Interactive archive prompts for a job waiting on password or candidate selection. */
cJSON *wb_queue_submit_archive_password(int64_t job_id, const char *password,
                                        int *out_status, char *err, size_t err_sz);
cJSON *wb_queue_submit_archive_choice(int64_t job_id, int64_t candidate_index,
                                      int *out_status, char *err, size_t err_sz);

#endif /* WINGS_BACKEND_QUEUE_H */
