/* Wings native backend - mount points, storage stats, and directory browsing.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "mounts.h"
#include "backend.h"
#include "config.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

bool wb_stat_fs(const char *path, int64_t *total_bytes, int64_t *free_bytes, int64_t *used_bytes)
{
    if (total_bytes)
        *total_bytes = 0;
    if (free_bytes)
        *free_bytes = 0;
    if (used_bytes)
        *used_bytes = 0;
    if (!path || !*path)
        return false;

    struct statvfs vfs;
    if (statvfs(path, &vfs) != 0)
        return false;

    uint64_t block = vfs.f_frsize ? (uint64_t)vfs.f_frsize : (uint64_t)vfs.f_bsize;
    if (block == 0)
        block = 4096;
    uint64_t total = (uint64_t)vfs.f_blocks * block;
    uint64_t avail = (uint64_t)vfs.f_bavail * block;
    uint64_t used = total > avail ? (total - avail) : 0;

    if (total_bytes)
        *total_bytes = (int64_t)total;
    if (free_bytes)
        *free_bytes = (int64_t)avail;
    if (used_bytes)
        *used_bytes = (int64_t)used;
    return true;
}

static void add_mount_if_dir(cJSON *arr, const char *path, const char *name,
                             const char *source, const char *type)
{
    struct stat st;
    if (!path || !*path || stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
        return;

    /* Deduplicate by path. */
    const cJSON *existing = NULL;
    cJSON_ArrayForEach(existing, arr)
    {
        const cJSON *ep = cJSON_GetObjectItemCaseSensitive(existing, "path");
        if (cJSON_IsString(ep) && ep->valuestring && strcmp(ep->valuestring, path) == 0)
            return;
    }

    int64_t total = 0, avail = 0, used = 0;
    wb_stat_fs(path, &total, &avail, &used);

    cJSON *o = cJSON_CreateObject();
    if (!o)
        return;
    cJSON_AddStringToObject(o, "path", path);
    cJSON_AddStringToObject(o, "name", name ? name : path);
    cJSON_AddStringToObject(o, "source", source ? source : "local");
    cJSON_AddStringToObject(o, "type", type ? type : "fs");
    cJSON_AddBoolToObject(o, "writable", access(path, W_OK) == 0);
    cJSON_AddNumberToObject(o, "totalBytes", (double)total);
    cJSON_AddNumberToObject(o, "freeBytes", (double)avail);
    cJSON_AddNumberToObject(o, "usedBytes", (double)used);
    cJSON_AddItemToArray(arr, o);
}

cJSON *wb_mounts_json(const char *array_key)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return NULL;
    }

    wb_settings_snapshot_t cfg;
    wb_config_snapshot(&cfg);
    if (cfg.download_root[0])
        add_mount_if_dir(arr, cfg.download_root, "Download Folder", "configured", "fs");

    static const struct
    {
        const char *path;
        const char *name;
        const char *source;
        const char *type;
    } kCandidates[] = {
        {"/data/homebrew", "Internal Homebrew (/data/homebrew)", "internal", "ufs"},
        {"/data", "Internal Storage (/data)", "internal", "ufs"},
        {"/mnt/ext0", "Extended Storage (ext0)", "ext", "ufs"},
        {"/mnt/ext1", "Extended Storage (ext1)", "ext", "ufs"},
        {"/mnt/usb0", "USB Storage (usb0)", "usb", "exfat"},
        {"/mnt/usb1", "USB Storage (usb1)", "usb", "exfat"},
        {"/mnt/usb2", "USB Storage (usb2)", "usb", "exfat"},
        {"/mnt/usb3", "USB Storage (usb3)", "usb", "exfat"},
        {"/mnt/usb4", "USB Storage (usb4)", "usb", "exfat"},
        {"/mnt/usb5", "USB Storage (usb5)", "usb", "exfat"},
        {"/mnt/usb6", "USB Storage (usb6)", "usb", "exfat"},
        {"/mnt/usb7", "USB Storage (usb7)", "usb", "exfat"},
    };

    for (size_t i = 0; i < sizeof(kCandidates) / sizeof(kCandidates[0]); i++)
    {
        add_mount_if_dir(arr, kCandidates[i].path, kCandidates[i].name,
                         kCandidates[i].source, kCandidates[i].type);
    }

    if (cJSON_GetArraySize(arr) == 0)
        add_mount_if_dir(arr, "/", "Root (/)", "local", "fs");

    cJSON_AddItemToObject(root, (array_key && *array_key) ? array_key : "mounts", arr);
    return root;
}

cJSON *wb_entry_json(const char *full_path, const char *name)
{
    if (!full_path || !*full_path)
        return NULL;
    struct stat lst;
    if (lstat(full_path, &lst) != 0)
        return NULL;

    bool is_sym = S_ISLNK(lst.st_mode);
    struct stat st = lst;
    if (is_sym)
    {
        struct stat target;
        if (stat(full_path, &target) == 0)
            st = target;
    }

    bool is_dir = S_ISDIR(st.st_mode);
    bool is_file = S_ISREG(st.st_mode);
    const char *type = is_dir ? "directory" : (is_file ? "file" : (is_sym ? "symlink" : "other"));

    const char *leaf = name;
    if (!leaf || !*leaf)
    {
        const char *slash = strrchr(full_path, '/');
        leaf = (slash && slash[1]) ? (slash + 1) : full_path;
    }

    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    cJSON_AddStringToObject(o, "name", leaf);
    cJSON_AddStringToObject(o, "path", full_path);
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddBoolToObject(o, "directory", is_dir);
    cJSON_AddBoolToObject(o, "file", is_file);
    cJSON_AddBoolToObject(o, "symlink", is_sym);
    cJSON_AddNumberToObject(o, "mode", (double)(st.st_mode & 07777));
    cJSON_AddNumberToObject(o, "modifiedTime", (double)st.st_mtime);
    cJSON_AddNumberToObject(o, "sizeBytes", is_file ? (double)st.st_size : 0.0);
    cJSON_AddBoolToObject(o, "writable", access(full_path, W_OK) == 0);
    return o;
}

typedef struct
{
    char name[256];
    bool is_dir;
} wb_dir_item_t;

static int cmp_dir_item(const void *a, const void *b)
{
    const wb_dir_item_t *ia = (const wb_dir_item_t *)a;
    const wb_dir_item_t *ib = (const wb_dir_item_t *)b;
    if (ia->is_dir != ib->is_dir)
        return ia->is_dir ? -1 : 1;
    return strcasecmp(ia->name, ib->name);
}

cJSON *wb_browse_json(const char *raw_path, bool include_writable, int *out_status, char *err, size_t err_sz)
{
    if (out_status)
        *out_status = 500;

    char norm[1024];
    if (!wb_normalize_path((raw_path && *raw_path) ? raw_path : "/", norm, sizeof norm))
    {
        if (out_status)
            *out_status = 400;
        if (err && err_sz)
            snprintf(err, err_sz, "Invalid path");
        return NULL;
    }

    DIR *dp = opendir(norm);
    if (!dp)
    {
        int saved = errno;
        if (out_status)
            *out_status = (saved == ENOENT) ? 404 : (saved == ENOTDIR ? 400 : (saved == EACCES ? 403 : 500));
        if (err && err_sz)
            snprintf(err, err_sz, "Could not open %s: %s", norm, strerror(saved));
        return NULL;
    }

    wb_dir_item_t *items = NULL;
    size_t count = 0;
    size_t cap = 0;

    struct dirent *de;
    while ((de = readdir(dp)) != NULL)
    {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (count == cap)
        {
            size_t next = cap ? cap * 2 : 64;
            wb_dir_item_t *grown = realloc(items, next * sizeof *items);
            if (!grown)
                break;
            items = grown;
            cap = next;
        }
        wb_dir_item_t *it = &items[count];
        snprintf(it->name, sizeof it->name, "%s", de->d_name);
        char child[1400];
        if (strcmp(norm, "/") == 0)
            snprintf(child, sizeof child, "/%s", it->name);
        else
            snprintf(child, sizeof child, "%s/%s", norm, it->name);
        struct stat st;
        it->is_dir = (stat(child, &st) == 0 && S_ISDIR(st.st_mode));
        count++;
    }
    closedir(dp);

    if (count > 1)
        qsort(items, count, sizeof *items, cmp_dir_item);

    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        free(items);
        cJSON_Delete(root);
        cJSON_Delete(arr);
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }

    for (size_t i = 0; i < count; i++)
    {
        char child[1400];
        if (strcmp(norm, "/") == 0)
            snprintf(child, sizeof child, "/%s", items[i].name);
        else
            snprintf(child, sizeof child, "%s/%s", norm, items[i].name);
        cJSON *entry = wb_entry_json(child, items[i].name);
        if (entry)
            cJSON_AddItemToArray(arr, entry);
    }
    free(items);

    cJSON_AddStringToObject(root, "path", norm);
    if (include_writable)
        cJSON_AddBoolToObject(root, "writable", access(norm, W_OK) == 0);
    cJSON_AddItemToObject(root, "entries", arr);

    if (out_status)
        *out_status = 200;
    return root;
}
