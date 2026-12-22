/* Wings native backend - file manager operations (/api/files).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "files.h"
#include "backend.h"
#include "extract.h"
#include "mounts.h"
#include "pkg_install.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define WB_FILES_MAX_OPS 32
#define WB_FILES_COPY_BUF (2u * 1024u * 1024u)
#define WB_FILES_MAX_PATHS 64

typedef enum
{
    WB_OP_DELETE = 0,
    WB_OP_COPY,
    WB_OP_MOVE,
    WB_OP_EXTRACT,
    WB_OP_PKG_INSTALL
} wb_op_type_t;

typedef struct
{
    bool in_use;
    bool active;
    bool cancel_requested;
    bool cancelable;
    int64_t op_id;
    wb_op_type_t type;
    char status[32];
    char collision[16];
    char source[512];
    char destination[512];
    char current_path[512];
    char error[256];
    char content_id[64];
    char password[128];
    char **paths;
    size_t path_count;
    int64_t total_items;
    int64_t done_items;
    int64_t total_bytes;
    int64_t done_bytes;
    int64_t started_at;
    int64_t updated_at;
} wb_file_op_t;

static pthread_mutex_t g_f_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_file_op_t g_ops[WB_FILES_MAX_OPS];
static int64_t g_next_op_id = 1;
static bool g_f_stopping = false;

static void copy_str(char *dst, size_t sz, const char *src)
{
    if (!dst || sz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, sz, "%s", src);
}

static void set_err(char *err, size_t err_sz, const char *msg)
{
    if (err && err_sz > 0)
        snprintf(err, err_sz, "%s", msg ? msg : "");
}

static const char *op_type_str(wb_op_type_t t)
{
    switch (t)
    {
    case WB_OP_DELETE:      return "delete";
    case WB_OP_COPY:        return "copy";
    case WB_OP_MOVE:        return "move";
    case WB_OP_EXTRACT:     return "extract";
    case WB_OP_PKG_INSTALL: return "pkg-install";
    default:                return "unknown";
    }
}

static void free_op_paths(wb_file_op_t *op)
{
    if (op->paths)
    {
        for (size_t i = 0; i < op->path_count; i++)
            free(op->paths[i]);
        free(op->paths);
        op->paths = NULL;
        op->path_count = 0;
    }
}

static wb_file_op_t *find_op_locked(int64_t op_id)
{
    for (int i = 0; i < WB_FILES_MAX_OPS; i++)
    {
        if (g_ops[i].in_use && g_ops[i].op_id == op_id)
            return &g_ops[i];
    }
    return NULL;
}

static cJSON *op_to_json_locked(const wb_file_op_t *op)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    cJSON_AddNumberToObject(o, "operationId", (double)op->op_id);
    cJSON_AddStringToObject(o, "type", op_type_str(op->type));
    cJSON_AddStringToObject(o, "status", op->status);
    cJSON_AddStringToObject(o, "collision", op->collision);
    cJSON_AddStringToObject(o, "source", op->source);
    cJSON_AddStringToObject(o, "destination", op->destination);
    cJSON_AddStringToObject(o, "currentPath", op->current_path);
    cJSON_AddStringToObject(o, "error", op->error);
    cJSON_AddStringToObject(o, "contentId", op->content_id);
    cJSON_AddNumberToObject(o, "totalItems", (double)op->total_items);
    cJSON_AddNumberToObject(o, "doneItems", (double)op->done_items);
    cJSON_AddNumberToObject(o, "totalBytes", (double)op->total_bytes);
    cJSON_AddNumberToObject(o, "doneBytes", (double)op->done_bytes);
    cJSON_AddNumberToObject(o, "startedAt", (double)op->started_at);
    cJSON_AddNumberToObject(o, "updatedAt", (double)op->updated_at);
    cJSON_AddBoolToObject(o, "cancelRequested", op->cancel_requested);
    cJSON_AddBoolToObject(o, "cancelable", op->cancelable);
    return o;
}

static cJSON *build_ops_json_locked(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return NULL;
    }
    for (int i = 0; i < WB_FILES_MAX_OPS; i++)
    {
        if (!g_ops[i].in_use)
            continue;
        cJSON *jo = op_to_json_locked(&g_ops[i]);
        if (jo)
            cJSON_AddItemToArray(arr, jo);
    }
    cJSON_AddItemToObject(root, "operations", arr);
    return root;
}

static const char *path_basename(const char *path)
{
    if (!path)
        return "";
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

static void make_unique_path(const char *path, char *out, size_t out_sz)
{
    struct stat st;
    if (lstat(path, &st) != 0)
    {
        copy_str(out, out_sz, path);
        return;
    }
    const char *base = path_basename(path);
    const char *dot = strrchr(base, '.');
    size_t prefix_len = (dot && dot != base) ? (size_t)(dot - path) : strlen(path);
    const char *ext = (dot && dot != base) ? dot : "";
    for (int n = 1; n < 10000; n++)
    {
        snprintf(out, out_sz, "%.*s (%d)%s", (int)prefix_len, path, n, ext);
        if (lstat(out, &st) != 0)
            return;
    }
    copy_str(out, out_sz, path);
}

static bool op_cancelled(int64_t op_id)
{
    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    bool c = (!op) || op->cancel_requested || g_f_stopping;
    pthread_mutex_unlock(&g_f_lock);
    return c;
}

static void measure_tree(const char *path, int64_t *items, int64_t *bytes)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return;
    (*items)++;
    if (S_ISREG(st.st_mode))
    {
        if (st.st_size > 0)
            (*bytes) += (int64_t)st.st_size;
        return;
    }
    if (!S_ISDIR(st.st_mode))
        return;
    DIR *d = opendir(path);
    if (!d)
        return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char child[1024];
        int n = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
        if (n > 0 && (size_t)n < sizeof child)
            measure_tree(child, items, bytes);
    }
    closedir(d);
}

static int rm_tree(int64_t op_id, const char *path, char *err, size_t err_sz)
{
    if (op_cancelled(op_id))
        return 1;
    struct stat st;
    if (lstat(path, &st) != 0)
    {
        if (errno == ENOENT)
            return 0;
        snprintf(err, err_sz, "Could not stat %s: %s", path, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode))
    {
        pthread_mutex_lock(&g_f_lock);
        wb_file_op_t *op = find_op_locked(op_id);
        if (op)
        {
            copy_str(op->current_path, sizeof op->current_path, path);
            op->updated_at = wb_now_sec();
        }
        pthread_mutex_unlock(&g_f_lock);
        if (unlink(path) != 0)
        {
            snprintf(err, err_sz, "Could not delete %s: %s", path, strerror(errno));
            return -1;
        }
        pthread_mutex_lock(&g_f_lock);
        op = find_op_locked(op_id);
        if (op)
        {
            op->done_items++;
            if (S_ISREG(st.st_mode) && st.st_size > 0)
                op->done_bytes += (int64_t)st.st_size;
            op->updated_at = wb_now_sec();
        }
        pthread_mutex_unlock(&g_f_lock);
        return 0;
    }

    DIR *d = opendir(path);
    if (!d)
    {
        snprintf(err, err_sz, "Could not open %s: %s", path, strerror(errno));
        return -1;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char child[1024];
        int n = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
        if (n > 0 && (size_t)n < sizeof child)
        {
            int rc = rm_tree(op_id, child, err, err_sz);
            if (rc != 0)
            {
                closedir(d);
                return rc;
            }
        }
    }
    closedir(d);
    if (rmdir(path) != 0)
    {
        snprintf(err, err_sz, "Could not remove %s: %s", path, strerror(errno));
        return -1;
    }
    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (op)
    {
        op->done_items++;
        op->updated_at = wb_now_sec();
    }
    pthread_mutex_unlock(&g_f_lock);
    return 0;
}

static int copy_file(int64_t op_id, const char *src, const char *dst,
                     unsigned char *buf, size_t buf_sz, char *err, size_t err_sz)
{
    int in_fd = open(src, O_RDONLY);
    if (in_fd < 0)
    {
        snprintf(err, err_sz, "Could not open %s: %s", src, strerror(errno));
        return -1;
    }
    int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0)
    {
        snprintf(err, err_sz, "Could not create %s: %s", dst, strerror(errno));
        close(in_fd);
        return -1;
    }

    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (op)
    {
        copy_str(op->current_path, sizeof op->current_path, src);
        op->updated_at = wb_now_sec();
    }
    pthread_mutex_unlock(&g_f_lock);

    int rc = 0;
    for (;;)
    {
        if (op_cancelled(op_id))
        {
            rc = 1;
            break;
        }
        ssize_t r = read(in_fd, buf, buf_sz);
        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            snprintf(err, err_sz, "Read failed on %s: %s", src, strerror(errno));
            rc = -1;
            break;
        }
        if (r == 0)
            break;
        size_t off = 0;
        while (off < (size_t)r)
        {
            ssize_t w = write(out_fd, buf + off, (size_t)r - off);
            if (w < 0)
            {
                if (errno == EINTR)
                    continue;
                snprintf(err, err_sz, "Write failed on %s: %s", dst, strerror(errno));
                rc = -1;
                break;
            }
            off += (size_t)w;
        }
        if (rc != 0)
            break;
        pthread_mutex_lock(&g_f_lock);
        op = find_op_locked(op_id);
        if (op)
        {
            op->done_bytes += (int64_t)r;
            op->updated_at = wb_now_sec();
        }
        pthread_mutex_unlock(&g_f_lock);
    }
    close(in_fd);
    close(out_fd);
    if (rc != 0)
        unlink(dst);
    else
    {
        pthread_mutex_lock(&g_f_lock);
        op = find_op_locked(op_id);
        if (op)
        {
            op->done_items++;
            op->updated_at = wb_now_sec();
        }
        pthread_mutex_unlock(&g_f_lock);
    }
    return rc;
}

static int copy_tree(int64_t op_id, const char *src, const char *dst,
                     wb_collision_policy_t collision, bool remove_src,
                     unsigned char *buf, size_t buf_sz, char *err, size_t err_sz)
{
    if (op_cancelled(op_id))
        return 1;
    struct stat st;
    if (lstat(src, &st) != 0)
    {
        snprintf(err, err_sz, "Could not stat %s: %s", src, strerror(errno));
        return -1;
    }
    char target[1024];
    copy_str(target, sizeof target, dst);
    struct stat dst_st;
    bool exists = (lstat(target, &dst_st) == 0);
    if (exists && !S_ISDIR(st.st_mode))
    {
        if (collision == WB_COLLISION_SKIP)
            return 0;
        if (collision == WB_COLLISION_RENAME)
            make_unique_path(dst, target, sizeof target);
    }

    if (remove_src && !exists)
    {
        if (rename(src, target) == 0)
        {
            pthread_mutex_lock(&g_f_lock);
            wb_file_op_t *op = find_op_locked(op_id);
            if (op)
            {
                op->done_items++;
                if (S_ISREG(st.st_mode) && st.st_size > 0)
                    op->done_bytes += (int64_t)st.st_size;
                op->updated_at = wb_now_sec();
            }
            pthread_mutex_unlock(&g_f_lock);
            return 0;
        }
        /* Fall back to copy+remove across filesystems. */
    }

    if (!S_ISDIR(st.st_mode))
    {
        int rc = copy_file(op_id, src, target, buf, buf_sz, err, err_sz);
        if (rc == 0 && remove_src)
            unlink(src);
        return rc;
    }

    if (wb_mkdir_p(target, 0755) != 0)
    {
        snprintf(err, err_sz, "Could not create %s: %s", target, strerror(errno));
        return -1;
    }
    DIR *d = opendir(src);
    if (!d)
    {
        snprintf(err, err_sz, "Could not open %s: %s", src, strerror(errno));
        return -1;
    }
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char csrc[1024];
        char cdst[1024];
        int ns = snprintf(csrc, sizeof csrc, "%s/%s", src, ent->d_name);
        int nd = snprintf(cdst, sizeof cdst, "%s/%s", target, ent->d_name);
        if (ns > 0 && (size_t)ns < sizeof csrc && nd > 0 && (size_t)nd < sizeof cdst)
        {
            int rc = copy_tree(op_id, csrc, cdst, collision, remove_src, buf, buf_sz, err, err_sz);
            if (rc != 0)
            {
                closedir(d);
                return rc;
            }
        }
    }
    closedir(d);
    if (remove_src)
        rmdir(src);
    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (op)
    {
        op->done_items++;
        op->updated_at = wb_now_sec();
    }
    pthread_mutex_unlock(&g_f_lock);
    return 0;
}

typedef struct
{
    int64_t op_id;
} wb_file_op_ctx_t;

static bool ext_cancel_cb(void *userdata)
{
    return op_cancelled(((wb_file_op_ctx_t *)userdata)->op_id);
}

static void ext_progress_cb(const wb_archive_progress_t *p, void *userdata)
{
    int64_t op_id = ((wb_file_op_ctx_t *)userdata)->op_id;
    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (op)
    {
        op->done_bytes = p->extracted_bytes_done;
        op->total_bytes = p->extracted_total_bytes;
        copy_str(op->current_path, sizeof op->current_path, p->current_entry);
        op->updated_at = wb_now_sec();
    }
    pthread_mutex_unlock(&g_f_lock);
}

static void *op_worker_thread(void *arg)
{
    int64_t op_id = (int64_t)(intptr_t)arg;
    wb_op_type_t type;
    char dest[512], collision_str[16], pw[128];
    char **paths = NULL;
    size_t path_count = 0;

    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (!op)
    {
        pthread_mutex_unlock(&g_f_lock);
        return NULL;
    }
    type = op->type;
    copy_str(dest, sizeof dest, op->destination);
    copy_str(collision_str, sizeof collision_str, op->collision);
    copy_str(pw, sizeof pw, op->password);
    copy_str(op->status, sizeof op->status, "running");
    op->updated_at = wb_now_sec();
    path_count = op->path_count;
    if (path_count > 0)
    {
        paths = (char **)calloc(path_count, sizeof(char *));
        if (paths)
        {
            for (size_t i = 0; i < path_count; i++)
                paths[i] = strdup(op->paths[i]);
        }
    }
    pthread_mutex_unlock(&g_f_lock);

    wb_collision_policy_t collision = wb_collision_from_string(collision_str);
    int64_t total_items = 0, total_bytes = 0;
    if (paths && (type == WB_OP_DELETE || type == WB_OP_COPY || type == WB_OP_MOVE))
    {
        for (size_t i = 0; i < path_count; i++)
            measure_tree(paths[i], &total_items, &total_bytes);
        pthread_mutex_lock(&g_f_lock);
        op = find_op_locked(op_id);
        if (op)
        {
            op->total_items = total_items;
            op->total_bytes = total_bytes;
            op->updated_at = wb_now_sec();
        }
        pthread_mutex_unlock(&g_f_lock);
    }

    int rc = 0;
    char err[256] = {0};
    bool need_pw = false;

    if (type == WB_OP_DELETE)
    {
        for (size_t i = 0; paths && i < path_count; i++)
        {
            rc = rm_tree(op_id, paths[i], err, sizeof err);
            if (rc != 0)
                break;
        }
    }
    else if (type == WB_OP_COPY || type == WB_OP_MOVE)
    {
        unsigned char *buf = (unsigned char *)malloc(WB_FILES_COPY_BUF);
        if (!buf)
        {
            rc = -1;
            set_err(err, sizeof err, "Out of memory allocating copy buffer");
        }
        else
        {
            for (size_t i = 0; paths && i < path_count; i++)
            {
                char target[1024];
                snprintf(target, sizeof target, "%s/%s", dest, path_basename(paths[i]));
                rc = copy_tree(op_id, paths[i], target, collision, (type == WB_OP_MOVE), buf, WB_FILES_COPY_BUF, err, sizeof err);
                if (rc != 0)
                    break;
            }
            free(buf);
        }
    }
    else if (type == WB_OP_EXTRACT)
    {
        wb_file_op_ctx_t ctx = { op_id };
        for (size_t i = 0; paths && i < path_count; i++)
        {
            wb_archive_extract_req_t req;
            memset(&req, 0, sizeof req);
            req.archive_path = paths[i];
            req.dest_dir = dest;
            req.password = pw[0] ? pw : NULL;
            req.collision = collision;
            req.stage_atomic = true;
            req.cancel_cb = ext_cancel_cb;
            req.progress_cb = ext_progress_cb;
            req.userdata = &ctx;

            wb_archive_extract_out_t out;
            wb_archive_result_t erc = wb_archive_extract(&req, &out);
            if (erc == WB_ARCH_NEED_PASSWORD)
            {
                need_pw = true;
                rc = 2;
                copy_str(err, sizeof err, out.error);
                break;
            }
            if (erc == WB_ARCH_CANCELLED)
            {
                rc = 1;
                copy_str(err, sizeof err, "Cancelled");
                break;
            }
            if (erc != WB_ARCH_OK)
            {
                rc = -1;
                copy_str(err, sizeof err, out.error[0] ? out.error : "Extraction failed");
                break;
            }
            pthread_mutex_lock(&g_f_lock);
            op = find_op_locked(op_id);
            if (op)
            {
                op->done_items++;
                op->updated_at = wb_now_sec();
            }
            pthread_mutex_unlock(&g_f_lock);
        }
    }
    else if (type == WB_OP_PKG_INSTALL)
    {
        const char *src = (paths && path_count > 0) ? paths[0] : NULL;
        char staged[1024] = {0};
        struct stat st;
        if (!src || stat(src, &st) != 0 || !S_ISREG(st.st_mode))
        {
            rc = -1;
            set_err(err, sizeof err, "Package file not found");
        }
        else if (!wb_pkg_path_installable_in_place(src))
        {
            /* USB/ext packages: the installer only reads /user/data, so copy into a stage dir. */
            pthread_mutex_lock(&g_f_lock);
            op = find_op_locked(op_id);
            if (op)
            {
                op->total_items = 1;
                op->total_bytes = (int64_t)st.st_size;
                copy_str(op->status, sizeof op->status, "copying");
                op->updated_at = wb_now_sec();
            }
            pthread_mutex_unlock(&g_f_lock);
            char stage_dir[512];
            wb_pkg_stage_dir(stage_dir, sizeof stage_dir);
            snprintf(staged, sizeof staged, "%s/pkg-%lld.pkg", stage_dir, (long long)op_id);
            unsigned char *buf = (unsigned char *)malloc(WB_FILES_COPY_BUF);
            if (!buf || wb_mkdir_p(stage_dir, 0755) != 0)
            {
                rc = -1;
                set_err(err, sizeof err, buf ? "Could not create the package stage folder" : "Out of memory");
            }
            else
            {
                rc = copy_file(op_id, src, staged, buf, WB_FILES_COPY_BUF, err, sizeof err);
            }
            free(buf);
            if (rc == 0)
                src = staged;
            else if (!op_cancelled(op_id))
                unlink(staged);
            else
            {
                unlink(staged);
                rc = 1;
            }
        }
        if (rc == 0)
        {
            pthread_mutex_lock(&g_f_lock);
            op = find_op_locked(op_id);
            if (op)
            {
                copy_str(op->status, sizeof op->status, "installing");
                op->cancelable = false;
                op->updated_at = wb_now_sec();
            }
            pthread_mutex_unlock(&g_f_lock);
            const char *slash = strrchr(paths[0], '/');
            char name[256];
            snprintf(name, sizeof name, "%s", slash ? slash + 1 : paths[0]);
            char *dot = strrchr(name, '.');
            if (dot && dot != name)
                *dot = '\0';
            char cid[64] = {0};
            rc = wb_pkg_install_local(src, name, cid, sizeof cid, err, sizeof err);
            pthread_mutex_lock(&g_f_lock);
            op = find_op_locked(op_id);
            if (op)
            {
                copy_str(op->content_id, sizeof op->content_id, cid);
                if (rc == 0)
                    op->done_items = 1;
            }
            pthread_mutex_unlock(&g_f_lock);
            /* A staged copy stays until the PS5 finishes reading it; Wings/Files can delete it later. */
        }
    }

    if (paths)
    {
        for (size_t i = 0; i < path_count; i++)
            free(paths[i]);
        free(paths);
    }

    pthread_mutex_lock(&g_f_lock);
    op = find_op_locked(op_id);
    if (op)
    {
        op->active = false;
        op->cancelable = false;
        op->updated_at = wb_now_sec();
        if (need_pw)
        {
            copy_str(op->status, sizeof op->status, "waiting-password");
            copy_str(op->error, sizeof op->error, err);
            op->cancelable = true;
        }
        else if (rc == 1 || op->cancel_requested)
        {
            copy_str(op->status, sizeof op->status, "cancelled");
            copy_str(op->error, sizeof op->error, "Cancelled");
        }
        else if (rc != 0)
        {
            copy_str(op->status, sizeof op->status, "failed");
            copy_str(op->error, sizeof op->error, err[0] ? err : "Operation failed");
        }
        else
        {
            copy_str(op->status, sizeof op->status, type == WB_OP_PKG_INSTALL ? "accepted" : "completed");
            op->error[0] = '\0';
        }
    }
    pthread_mutex_unlock(&g_f_lock);
    return NULL;
}

static cJSON *spawn_op(wb_op_type_t type, const cJSON *paths_json, const char *dest,
                       const char *collision, int *out_status, char *err, size_t err_sz)
{
    if (!cJSON_IsArray(paths_json) || cJSON_GetArraySize(paths_json) == 0)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "No items selected");
        return NULL;
    }
    int n = cJSON_GetArraySize(paths_json);
    if (n > WB_FILES_MAX_PATHS)
        n = WB_FILES_MAX_PATHS;

    char norm_dest[512] = {0};
    if (dest && *dest)
    {
        if (!wb_normalize_path(dest, norm_dest, sizeof norm_dest))
        {
            if (out_status) *out_status = 400;
            set_err(err, err_sz, "Invalid destination path");
            return NULL;
        }
    }

    char **list = (char **)calloc((size_t)n, sizeof(char *));
    size_t count = 0;
    if (!list)
    {
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, paths_json)
    {
        if (count >= (size_t)n)
            break;
        if (!cJSON_IsString(item) || !item->valuestring || !*item->valuestring)
            continue;
        char np[512];
        if (wb_normalize_path(item->valuestring, np, sizeof np))
            list[count++] = strdup(np);
    }
    if (count == 0)
    {
        free(list);
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "No valid paths selected");
        return NULL;
    }

    pthread_mutex_lock(&g_f_lock);
    int slot = -1;
    for (int i = 0; i < WB_FILES_MAX_OPS; i++)
    {
        if (!g_ops[i].in_use)
        {
            slot = i;
            break;
        }
    }
    if (slot < 0)
    {
        int64_t oldest = INT64_MAX;
        for (int i = 0; i < WB_FILES_MAX_OPS; i++)
        {
            if (!g_ops[i].active && g_ops[i].op_id < oldest)
            {
                oldest = g_ops[i].op_id;
                slot = i;
            }
        }
    }
    if (slot < 0)
    {
        pthread_mutex_unlock(&g_f_lock);
        for (size_t i = 0; i < count; i++) free(list[i]);
        free(list);
        if (out_status) *out_status = 409;
        set_err(err, err_sz, "Too many active file operations");
        return NULL;
    }

    wb_file_op_t *op = &g_ops[slot];
    free_op_paths(op);
    memset(op, 0, sizeof *op);
    op->in_use = true;
    op->active = true;
    op->cancelable = true;
    op->op_id = g_next_op_id++;
    op->type = type;
    op->paths = list;
    op->path_count = count;
    op->total_items = (int64_t)count;
    op->started_at = wb_now_sec();
    op->updated_at = op->started_at;
    copy_str(op->status, sizeof op->status, "running");
    copy_str(op->collision, sizeof op->collision, (collision && *collision) ? collision : "overwrite");
    copy_str(op->source, sizeof op->source, list[0]);
    copy_str(op->destination, sizeof op->destination, norm_dest);
    int64_t op_id = op->op_id;

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, op_worker_thread, (void *)(intptr_t)op_id) != 0)
    {
        pthread_attr_destroy(&attr);
        op->active = false;
        op->cancelable = false;
        copy_str(op->status, sizeof op->status, "failed");
        copy_str(op->error, sizeof op->error, "Could not spawn worker thread");
        pthread_mutex_unlock(&g_f_lock);
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Could not spawn worker thread");
        return NULL;
    }
    pthread_attr_destroy(&attr);

    cJSON *resp = build_ops_json_locked();
    pthread_mutex_unlock(&g_f_lock);
    if (out_status) *out_status = 200;
    return resp;
}

int wb_files_init(void)
{
    pthread_mutex_lock(&g_f_lock);
    memset(g_ops, 0, sizeof g_ops);
    g_next_op_id = 1;
    g_f_stopping = false;
    pthread_mutex_unlock(&g_f_lock);
    return 0;
}

void wb_files_shutdown(void)
{
    pthread_mutex_lock(&g_f_lock);
    g_f_stopping = true;
    for (int i = 0; i < WB_FILES_MAX_OPS; i++)
    {
        g_ops[i].cancel_requested = true;
        free_op_paths(&g_ops[i]);
    }
    pthread_mutex_unlock(&g_f_lock);
}

cJSON *wb_files_operations_json(void)
{
    pthread_mutex_lock(&g_f_lock);
    cJSON *j = build_ops_json_locked();
    pthread_mutex_unlock(&g_f_lock);
    return j;
}

cJSON *wb_files_mkdir(const char *parent, const char *name, int *out_status, char *err, size_t err_sz)
{
    if (!wb_valid_filename(name))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Invalid folder name");
        return NULL;
    }
    char norm_parent[512];
    if (!wb_normalize_path((parent && *parent) ? parent : "/", norm_parent, sizeof norm_parent))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Invalid parent path");
        return NULL;
    }
    char full[1024];
    if (strcmp(norm_parent, "/") == 0)
        snprintf(full, sizeof full, "/%s", name);
    else
        snprintf(full, sizeof full, "%s/%s", norm_parent, name);
    if (wb_mkdir_p(full, 0755) != 0)
    {
        if (out_status) *out_status = 500;
        snprintf(err, err_sz, "Could not create folder: %s", strerror(errno));
        return NULL;
    }
    cJSON *entry = wb_entry_json(full, name);
    if (out_status) *out_status = entry ? 200 : 500;
    return entry;
}


cJSON *wb_files_rename(const char *path, const char *name, int *out_status, char *err, size_t err_sz)
{
    if (!wb_valid_filename(name))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Invalid name");
        return NULL;
    }
    char norm[512];
    if (!wb_normalize_path(path, norm, sizeof norm) || strcmp(norm, "/") == 0)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Invalid path");
        return NULL;
    }
    char parent[512];
    copy_str(parent, sizeof parent, norm);
    char *slash = strrchr(parent, '/');
    if (!slash)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Invalid path");
        return NULL;
    }
    if (slash == parent)
        parent[1] = '\0';
    else
        *slash = '\0';

    char next[1024];
    if (strcmp(parent, "/") == 0)
        snprintf(next, sizeof next, "/%s", name);
    else
        snprintf(next, sizeof next, "%s/%s", parent, name);
    if (rename(norm, next) != 0)
    {
        if (out_status) *out_status = 500;
        snprintf(err, err_sz, "Could not rename: %s", strerror(errno));
        return NULL;
    }
    cJSON *entry = wb_entry_json(next, name);
    if (out_status) *out_status = entry ? 200 : 500;
    return entry;
}

cJSON *wb_files_delete(const cJSON *paths, int *out_status, char *err, size_t err_sz)
{
    return spawn_op(WB_OP_DELETE, paths, NULL, "overwrite", out_status, err, err_sz);
}

cJSON *wb_files_copy(const cJSON *paths, const char *dest, const char *collision,
                     int *out_status, char *err, size_t err_sz)
{
    return spawn_op(WB_OP_COPY, paths, dest, collision, out_status, err, err_sz);
}


cJSON *wb_files_move(const cJSON *paths, const char *dest, const char *collision,
                     int *out_status, char *err, size_t err_sz)
{
    return spawn_op(WB_OP_MOVE, paths, dest, collision, out_status, err, err_sz);
}

cJSON *wb_files_extract(const cJSON *paths, const char *dest, const char *collision,
                        int *out_status, char *err, size_t err_sz)
{
    return spawn_op(WB_OP_EXTRACT, paths, dest, collision, out_status, err, err_sz);
}

cJSON *wb_files_extract_password(int64_t op_id, const char *password,
                                 int *out_status, char *err, size_t err_sz)
{
    if (!password || !*password)
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Archive password is required");
        return NULL;
    }
    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (!op)
    {
        pthread_mutex_unlock(&g_f_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Operation not found");
        return NULL;
    }
    copy_str(op->password, sizeof op->password, password);
    copy_str(op->status, sizeof op->status, "running");
    op->error[0] = '\0';
    op->active = true;
    op->cancel_requested = false;
    op->updated_at = wb_now_sec();

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, op_worker_thread, (void *)(intptr_t)op_id) != 0)
    {
        pthread_attr_destroy(&attr);
        op->active = false;
        copy_str(op->status, sizeof op->status, "failed");
        copy_str(op->error, sizeof op->error, "Could not spawn worker thread");
        pthread_mutex_unlock(&g_f_lock);
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Could not spawn worker thread");
        return NULL;
    }
    pthread_attr_destroy(&attr);
    cJSON *resp = build_ops_json_locked();
    pthread_mutex_unlock(&g_f_lock);
    if (out_status) *out_status = 200;
    return resp;
}

cJSON *wb_files_pkg_install(const char *path, int *out_status, char *err, size_t err_sz)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr)
    {
        if (out_status) *out_status = 500;
        set_err(err, err_sz, "Out of memory");
        return NULL;
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(path ? path : ""));
    cJSON *resp = spawn_op(WB_OP_PKG_INSTALL, arr, NULL, "overwrite", out_status, err, err_sz);
    cJSON_Delete(arr);
    return resp;
}

int wb_files_operation_cancel(int64_t op_id, int *out_status, char *err, size_t err_sz)
{
    pthread_mutex_lock(&g_f_lock);
    wb_file_op_t *op = find_op_locked(op_id);
    if (!op)
    {
        pthread_mutex_unlock(&g_f_lock);
        if (out_status) *out_status = 404;
        set_err(err, err_sz, "Operation not found");
        return -1;
    }
    op->cancel_requested = true;
    op->updated_at = wb_now_sec();
    pthread_mutex_unlock(&g_f_lock);
    if (out_status) *out_status = 200;
    return 0;
}

int wb_files_upload(const char *directory, const char *name, const char *relative_path,
                    const char *data, size_t len, int *out_status, char *err, size_t err_sz)
{
    char norm_dir[512];
    if (!wb_normalize_path((directory && *directory) ? directory : "/", norm_dir, sizeof norm_dir))
    {
        if (out_status) *out_status = 400;
        set_err(err, err_sz, "Invalid directory");
        return -1;
    }
    char target[1024];
    if (relative_path && *relative_path)
    {
        char norm_rel[512];
        if (!wb_normalize_path(relative_path, norm_rel, sizeof norm_rel))
        {
            if (out_status) *out_status = 400;
            set_err(err, err_sz, "Invalid relative path");
            return -1;
        }
        snprintf(target, sizeof target, "%s%s", norm_dir, norm_rel);
    }
    else
    {
        if (!wb_valid_filename(name))
        {
            if (out_status) *out_status = 400;
            set_err(err, err_sz, "Invalid file name");
            return -1;
        }
        if (strcmp(norm_dir, "/") == 0)
            snprintf(target, sizeof target, "/%s", name);
        else
            snprintf(target, sizeof target, "%s/%s", norm_dir, name);
    }
    char *slash = strrchr(target, '/');
    if (slash && slash != target)
    {
        *slash = '\0';
        wb_mkdir_p(target, 0755);
        *slash = '/';
    }
    if (wb_write_file_atomic(target, data ? data : "", len, err, err_sz) != 0)
    {
        if (out_status) *out_status = 500;
        return -1;
    }
    if (out_status) *out_status = 200;
    return 0;
}
