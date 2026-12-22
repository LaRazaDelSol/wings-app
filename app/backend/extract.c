/* Wings native backend - high-speed archive extraction (libarchive: ZIP, 7z, RAR/RAR5, TAR).
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "extract.h"
#include "backend.h"
#include "download.h"
#include "http_client.h"

#include <archive.h>
#include <archive_entry.h>
#include <ctype.h>
#include <curl/curl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define WB_EXTRACT_WRITE_BUF (2u * 1024u * 1024u)
#define WB_EXTRACT_READ_BLK  (256u * 1024u)

static void set_err(char *dst, size_t sz, const char *msg)
{
    if (dst && sz > 0)
        snprintf(dst, sz, "%s", msg ? msg : "");
}

static bool ci_ends_with(const char *s, const char *suffix)
{
    if (!s || !suffix)
        return false;
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (suflen > slen)
        return false;
    return strcasecmp(s + (slen - suflen), suffix) == 0;
}

static bool ci_contains(const char *haystack, const char *needle)
{
    if (!haystack || !needle || !*needle)
        return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++)
    {
        if (strncasecmp(p, needle, nlen) == 0)
            return true;
    }
    return false;
}

wb_archive_format_t wb_archive_detect_format(const char *path_or_name)
{
    if (!path_or_name || !*path_or_name)
        return WB_ARCH_FMT_NONE;
    if (ci_ends_with(path_or_name, ".zip") || ci_ends_with(path_or_name, ".zipx") ||
        ci_contains(path_or_name, ".zip."))
        return WB_ARCH_FMT_ZIP;
    if (ci_ends_with(path_or_name, ".7z") || ci_contains(path_or_name, ".7z."))
        return WB_ARCH_FMT_7Z;
    if (ci_ends_with(path_or_name, ".rar") || ci_contains(path_or_name, ".rar."))
        return WB_ARCH_FMT_RAR;
    if (ci_ends_with(path_or_name, ".tar") ||
        ci_ends_with(path_or_name, ".tar.gz") ||
        ci_ends_with(path_or_name, ".tgz") ||
        ci_ends_with(path_or_name, ".tar.bz2") ||
        ci_ends_with(path_or_name, ".tar.xz") ||
        ci_ends_with(path_or_name, ".tar.zst"))
        return WB_ARCH_FMT_TAR;
    return WB_ARCH_FMT_NONE;
}

bool wb_archive_is_multipart_name(const char *filename, int *out_part_index)
{
    if (out_part_index)
        *out_part_index = 0;
    if (!filename || !*filename)
        return false;

    const char *base = strrchr(filename, '/');
    base = base ? base + 1 : filename;
    size_t len = strlen(base);

    /* Pattern 1: .part01.rar / .part1.rar */
    if (len > 9 && strcasecmp(base + len - 4, ".rar") == 0)
    {
        const char *dot = base + len - 4;
        const char *p = dot;
        while (p > base && isdigit((unsigned char)p[-1]))
            p--;
        if (p < dot && p - base >= 5 && strncasecmp(p - 5, ".part", 5) == 0)
        {
            int idx = atoi(p);
            if (idx > 0)
            {
                if (out_part_index)
                    *out_part_index = idx;
                return true;
            }
        }
    }

    /* Pattern 2: .7z.001 / .zip.001 / .rar.001 */
    if (len > 7)
    {
        const char *last_dot = strrchr(base, '.');
        if (last_dot && strlen(last_dot + 1) == 3 &&
            isdigit((unsigned char)last_dot[1]) &&
            isdigit((unsigned char)last_dot[2]) &&
            isdigit((unsigned char)last_dot[3]))
        {
            size_t prefix_len = (size_t)(last_dot - base);
            bool is_known = (prefix_len >= 3 && strncasecmp(last_dot - 3, ".7z", 3) == 0) ||
                            (prefix_len >= 4 && strncasecmp(last_dot - 4, ".zip", 4) == 0) ||
                            (prefix_len >= 4 && strncasecmp(last_dot - 4, ".rar", 4) == 0);
            if (is_known)
            {
                int idx = atoi(last_dot + 1);
                if (idx > 0)
                {
                    if (out_part_index)
                        *out_part_index = idx;
                    return true;
                }
            }
        }
    }

    /* Pattern 3: legacy RAR .r00, .r01, ... */
    if (len > 4 && base[len - 4] == '.' &&
        (base[len - 3] == 'r' || base[len - 3] == 'R') &&
        isdigit((unsigned char)base[len - 2]) &&
        isdigit((unsigned char)base[len - 1]))
    {
        int idx = atoi(base + len - 2) + 2;
        if (out_part_index)
            *out_part_index = idx;
        return true;
    }

    return false;
}

const char *wb_archive_format_name(wb_archive_format_t fmt)
{
    switch (fmt)
    {
    case WB_ARCH_FMT_ZIP: return "zip";
    case WB_ARCH_FMT_7Z:  return "7z";
    case WB_ARCH_FMT_RAR: return "rar";
    case WB_ARCH_FMT_TAR: return "tar";
    default:              return "";
    }
}

wb_collision_policy_t wb_collision_from_string(const char *s)
{
    if (!s || !*s)
        return WB_COLLISION_OVERWRITE;
    if (strcasecmp(s, "skip") == 0)
        return WB_COLLISION_SKIP;
    if (strcasecmp(s, "rename") == 0)
        return WB_COLLISION_RENAME;
    return WB_COLLISION_OVERWRITE;
}

/* Sanitize an archive entry path against zip-slip and invalid components.
 * Returns true and writes clean relative path into out, or false to skip. */
static bool sanitize_entry_path(const char *raw, char *out, size_t out_sz)
{
    if (!raw || !*raw || !out || out_sz < 2)
        return false;

    char tmp[1024];
    size_t j = 0;
    for (size_t i = 0; raw[i] && j + 1 < sizeof tmp; i++)
    {
        char c = raw[i];
        if (c == '\\')
            c = '/';
        if ((unsigned char)c < 0x20)
            return false;
        tmp[j++] = c;
    }
    tmp[j] = '\0';

    const char *p = tmp;
    while (*p == '/')
        p++;

    size_t out_len = 0;
    out[0] = '\0';
    while (*p)
    {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *slash = strchr(p, '/');
        size_t seg_len = slash ? (size_t)(slash - p) : strlen(p);
        if (seg_len == 1 && p[0] == '.')
        {
            p += seg_len;
            continue;
        }
        if (seg_len == 2 && p[0] == '.' && p[1] == '.')
            return false; /* zip-slip attempt */
        if (seg_len == 0)
            break;
        if (out_len > 0)
        {
            if (out_len + 1 >= out_sz)
                return false;
            out[out_len++] = '/';
        }
        if (out_len + seg_len >= out_sz)
            return false;
        memcpy(out + out_len, p, seg_len);
        out_len += seg_len;
        out[out_len] = '\0';
        p += seg_len;
    }
    return out_len > 0;
}

static void make_unique_path(const char *path, char *out, size_t out_sz)
{
    struct stat st;
    if (lstat(path, &st) != 0)
    {
        snprintf(out, out_sz, "%s", path);
        return;
    }
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t prefix_len = dot && dot != base ? (size_t)(dot - path) : strlen(path);
    const char *ext = (dot && dot != base) ? dot : "";

    for (int n = 1; n < 10000; n++)
    {
        snprintf(out, out_sz, "%.*s (%d)%s", (int)prefix_len, path, n, ext);
        if (lstat(out, &st) != 0)
            return;
    }
    snprintf(out, out_sz, "%s", path);
}

static int rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0)
        return 0;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    DIR *d = opendir(path);
    if (!d)
        return rmdir(path);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char child[1024];
        int n = snprintf(child, sizeof child, "%s/%s", path, ent->d_name);
        if (n > 0 && (size_t)n < sizeof child)
            rm_rf(child);
    }
    closedir(d);
    return rmdir(path);
}

static int write_all_fd(int fd, const unsigned char *buf, size_t len)
{
    size_t off = 0;
    while (off < len)
    {
        ssize_t w = write(fd, buf + off, len - off);
        if (w < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (w == 0)
            return -1;
        off += (size_t)w;
    }
    return 0;
}

static bool is_password_error(struct archive *a)
{
    if (archive_read_has_encrypted_entries(a) > 0)
        return true;
    const char *s = archive_error_string(a);
    if (!s)
        return false;
    return ci_contains(s, "passphrase") || ci_contains(s, "password") || ci_contains(s, "encrypted");
}

static struct archive *open_reader(const char *path, const char *password, char *err, size_t err_sz)
{
    struct archive *a = archive_read_new();
    if (!a)
    {
        set_err(err, err_sz, "Out of memory creating archive reader");
        return NULL;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (password && *password)
        archive_read_add_passphrase(a, password);
    if (archive_read_open_filename(a, path, WB_EXTRACT_READ_BLK) != ARCHIVE_OK)
    {
        set_err(err, err_sz, archive_error_string(a) ? archive_error_string(a) : "Could not open archive");
        archive_read_free(a);
        return NULL;
    }
    return a;
}

static int64_t prescan_total_bytes(const char *path, const char *password, bool *out_encrypted)
{
    if (out_encrypted)
        *out_encrypted = false;
    char ignore[128];
    struct archive *a = open_reader(path, password, ignore, sizeof ignore);
    if (!a)
        return 0;
    int64_t total = 0;
    struct archive_entry *entry = NULL;
    int count = 0;
    while (count < 200000 && archive_read_next_header(a, &entry) == ARCHIVE_OK)
    {
        count++;
        if (archive_entry_is_data_encrypted(entry) || archive_entry_is_metadata_encrypted(entry))
        {
            if (out_encrypted)
                *out_encrypted = true;
        }
        if (archive_entry_filetype(entry) == AE_IFREG)
        {
            int64_t sz = archive_entry_size(entry);
            if (sz > 0)
                total += sz;
        }
        archive_read_data_skip(a);
    }
    if (archive_read_has_encrypted_entries(a) > 0 && out_encrypted)
        *out_encrypted = true;
    archive_read_free(a);
    return total;
}

/* Move everything from staging_dir into dest_dir according to collision policy. */
static int commit_staged_dir(const char *staging_dir, const char *dest_dir,
                             wb_collision_policy_t collision,
                             char *primary_out, size_t primary_out_sz,
                             char *err, size_t err_sz)
{
    DIR *d = opendir(staging_dir);
    if (!d)
    {
        snprintf(err, err_sz, "Could not open staging dir: %s", strerror(errno));
        return -1;
    }
    int top_count = 0;
    char first_dest[512] = {0};
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL)
    {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        char src[1024];
        char dst[1024];
        int ns = snprintf(src, sizeof src, "%s/%s", staging_dir, ent->d_name);
        int nd = snprintf(dst, sizeof dst, "%s/%s", dest_dir, ent->d_name);
        if (ns <= 0 || (size_t)ns >= sizeof src || nd <= 0 || (size_t)nd >= sizeof dst)
            continue;

        char target[1024];
        snprintf(target, sizeof target, "%s", dst);
        struct stat st;
        if (lstat(target, &st) == 0)
        {
            if (collision == WB_COLLISION_SKIP)
            {
                rm_rf(src);
                continue;
            }
            if (collision == WB_COLLISION_RENAME)
            {
                make_unique_path(dst, target, sizeof target);
            }
            else
            {
                /* Overwrite: remove existing destination tree or file first. */
                rm_rf(target);
            }
        }
        if (rename(src, target) != 0)
        {
            snprintf(err, err_sz, "Could not move %s to %s: %s", src, target, strerror(errno));
            closedir(d);
            return -1;
        }
        top_count++;
        if (top_count == 1)
            snprintf(first_dest, sizeof first_dest, "%s", target);
    }
    closedir(d);
    rmdir(staging_dir);

    if (primary_out && primary_out_sz > 0)
    {
        if (top_count == 1 && first_dest[0])
            snprintf(primary_out, primary_out_sz, "%s", first_dest);
        else
            snprintf(primary_out, primary_out_sz, "%s", dest_dir);
    }
    return 0;
}

wb_archive_result_t wb_archive_extract(const wb_archive_extract_req_t *req,
                                       wb_archive_extract_out_t *out)
{
    if (out)
        memset(out, 0, sizeof *out);
    if (!req || !req->archive_path || !*req->archive_path || !req->dest_dir || !*req->dest_dir)
    {
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Invalid extraction arguments");
        }
        return WB_ARCH_ERROR;
    }

    wb_archive_format_t fmt = wb_archive_detect_format(req->archive_path);
    if (out)
        out->format = fmt;

    if (wb_mkdir_p(req->dest_dir, 0755) != 0)
    {
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            snprintf(out->error, sizeof out->error, "Could not create destination %s: %s",
                     req->dest_dir, strerror(errno));
        }
        return WB_ARCH_ERROR;
    }

    char work_dir[1024];
    bool using_stage = false;
    if (req->stage_atomic)
    {
        int n = snprintf(work_dir, sizeof work_dir, "%s/.wings-extract-%lld",
                         req->dest_dir, (long long)wb_mono_ms());
        if (n > 0 && (size_t)n < sizeof work_dir && wb_mkdir_p(work_dir, 0755) == 0)
            using_stage = true;
    }
    if (!using_stage)
        snprintf(work_dir, sizeof work_dir, "%s", req->dest_dir);

    bool prescan_encrypted = false;
    int64_t total_bytes = prescan_total_bytes(req->archive_path, req->password, &prescan_encrypted);
    if (prescan_encrypted && (!req->password || !*req->password))
    {
        if (using_stage)
            rm_rf(work_dir);
        if (out)
        {
            out->result = WB_ARCH_NEED_PASSWORD;
            set_err(out->error, sizeof out->error, "Archive password required");
        }
        return WB_ARCH_NEED_PASSWORD;
    }

    char open_err[256] = {0};
    struct archive *a = open_reader(req->archive_path, req->password, open_err, sizeof open_err);
    if (!a)
    {
        if (using_stage)
            rm_rf(work_dir);
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, open_err);
        }
        return WB_ARCH_ERROR;
    }

    unsigned char *wbuf = (unsigned char *)malloc(WB_EXTRACT_WRITE_BUF);
    if (!wbuf)
    {
        archive_read_free(a);
        if (using_stage)
            rm_rf(work_dir);
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Out of memory allocating write buffer");
        }
        return WB_ARCH_ERROR;
    }

    wb_archive_progress_t prog;
    memset(&prog, 0, sizeof prog);
    prog.extracted_total_bytes = total_bytes;
    int64_t last_cb_ms = 0;

    wb_archive_result_t result = WB_ARCH_OK;
    char err_msg[256] = {0};
    struct archive_entry *entry = NULL;

    for (;;)
    {
        if (req->cancel_cb && req->cancel_cb(req->userdata))
        {
            result = WB_ARCH_CANCELLED;
            set_err(err_msg, sizeof err_msg, "Extraction cancelled");
            break;
        }

        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        if (r != ARCHIVE_OK && r != ARCHIVE_WARN)
        {
            if (is_password_error(a))
            {
                result = WB_ARCH_NEED_PASSWORD;
                set_err(err_msg, sizeof err_msg, "Archive password required or incorrect");
            }
            else
            {
                result = WB_ARCH_ERROR;
                set_err(err_msg, sizeof err_msg,
                        archive_error_string(a) ? archive_error_string(a) : "Failed reading archive header");
            }
            break;
        }

        if ((archive_entry_is_data_encrypted(entry) || archive_entry_is_metadata_encrypted(entry)) &&
            (!req->password || !*req->password))
        {
            result = WB_ARCH_NEED_PASSWORD;
            set_err(err_msg, sizeof err_msg, "Archive password required");
            break;
        }

        const char *raw_name = archive_entry_pathname(entry);
        char rel[768];
        if (!sanitize_entry_path(raw_name, rel, sizeof rel))
        {
            archive_read_data_skip(a);
            continue;
        }

        char full[1024];
        int fn = snprintf(full, sizeof full, "%s/%s", work_dir, rel);
        if (fn <= 0 || (size_t)fn >= sizeof full)
        {
            archive_read_data_skip(a);
            continue;
        }

        mode_t ftype = archive_entry_filetype(entry);
        if (ftype == AE_IFDIR)
        {
            if (wb_mkdir_p(full, 0755) != 0)
            {
                result = WB_ARCH_ERROR;
                snprintf(err_msg, sizeof err_msg, "Could not create directory %s: %s", full, strerror(errno));
                break;
            }
            continue;
        }
        if (ftype != AE_IFREG)
        {
            /* Skip symlinks, FIFOs, devices for safety. */
            archive_read_data_skip(a);
            continue;
        }

        /* Ensure parent directories exist. */
        char *last_slash = strrchr(full, '/');
        if (last_slash && last_slash != full)
        {
            *last_slash = '\0';
            if (wb_mkdir_p(full, 0755) != 0)
            {
                *last_slash = '/';
                result = WB_ARCH_ERROR;
                snprintf(err_msg, sizeof err_msg, "Could not create parent dir for %s", rel);
                break;
            }
            *last_slash = '/';
        }

        char target[1024];
        snprintf(target, sizeof target, "%s", full);
        if (!using_stage)
        {
            struct stat st;
            if (lstat(target, &st) == 0)
            {
                if (req->collision == WB_COLLISION_SKIP)
                {
                    archive_read_data_skip(a);
                    continue;
                }
                if (req->collision == WB_COLLISION_RENAME)
                    make_unique_path(full, target, sizeof target);
            }
        }

        int fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0)
        {
            result = WB_ARCH_ERROR;
            snprintf(err_msg, sizeof err_msg, "Could not open %s: %s", target, strerror(errno));
            break;
        }

        snprintf(prog.current_entry, sizeof prog.current_entry, "%s", rel);
        prog.current_entry_size = archive_entry_size(entry);
        if (prog.current_entry_size < 0)
            prog.current_entry_size = 0;
        prog.current_entry_bytes_done = 0;

        size_t wlen = 0;
        const void *blk = NULL;
        size_t blk_sz = 0;
        la_int64_t blk_off = 0;
        bool file_ok = true;

        for (;;)
        {
            if (req->cancel_cb && req->cancel_cb(req->userdata))
            {
                result = WB_ARCH_CANCELLED;
                set_err(err_msg, sizeof err_msg, "Extraction cancelled");
                file_ok = false;
                break;
            }

            int dr = archive_read_data_block(a, &blk, &blk_sz, &blk_off);
            if (dr == ARCHIVE_EOF)
                break;
            if (dr != ARCHIVE_OK && dr != ARCHIVE_WARN)
            {
                if (is_password_error(a))
                {
                    result = WB_ARCH_NEED_PASSWORD;
                    set_err(err_msg, sizeof err_msg, "Archive password required or incorrect");
                }
                else
                {
                    result = WB_ARCH_ERROR;
                    set_err(err_msg, sizeof err_msg,
                            archive_error_string(a) ? archive_error_string(a) : "Corrupt archive data");
                }
                file_ok = false;
                break;
            }

            const unsigned char *src = (const unsigned char *)blk;
            size_t rem = blk_sz;
            while (rem > 0)
            {
                size_t space = WB_EXTRACT_WRITE_BUF - wlen;
                size_t take = rem < space ? rem : space;
                memcpy(wbuf + wlen, src, take);
                wlen += take;
                src += take;
                rem -= take;
                if (wlen == WB_EXTRACT_WRITE_BUF)
                {
                    if (write_all_fd(fd, wbuf, wlen) != 0)
                    {
                        result = WB_ARCH_ERROR;
                        snprintf(err_msg, sizeof err_msg, "Write failed on %s: %s", rel, strerror(errno));
                        file_ok = false;
                        break;
                    }
                    wlen = 0;
                }
            }
            if (!file_ok)
                break;

            prog.current_entry_bytes_done += (int64_t)blk_sz;
            prog.extracted_bytes_done += (int64_t)blk_sz;
            if (prog.extracted_bytes_done > prog.extracted_total_bytes)
                prog.extracted_total_bytes = prog.extracted_bytes_done;

            int64_t now = wb_mono_ms();
            if (req->progress_cb && (now - last_cb_ms >= 200))
            {
                last_cb_ms = now;
                req->progress_cb(&prog, req->userdata);
            }
        }

        if (file_ok && wlen > 0)
        {
            if (write_all_fd(fd, wbuf, wlen) != 0)
            {
                result = WB_ARCH_ERROR;
                snprintf(err_msg, sizeof err_msg, "Write failed on %s: %s", rel, strerror(errno));
                file_ok = false;
            }
        }
        close(fd);

        if (!file_ok)
        {
            unlink(target);
            break;
        }

        prog.files_done++;
    }

    free(wbuf);
    archive_read_free(a);

    if (result == WB_ARCH_OK)
    {
        if (req->progress_cb)
            req->progress_cb(&prog, req->userdata);

        if (using_stage)
        {
            char commit_err[256] = {0};
            char primary[512] = {0};
            if (commit_staged_dir(work_dir, req->dest_dir, req->collision,
                                  primary, sizeof primary, commit_err, sizeof commit_err) != 0)
            {
                rm_rf(work_dir);
                result = WB_ARCH_ERROR;
                set_err(err_msg, sizeof err_msg, commit_err);
            }
            else if (out)
            {
                snprintf(out->output_path, sizeof out->output_path, "%s", primary);
            }
        }
        else if (out)
        {
            snprintf(out->output_path, sizeof out->output_path, "%s", req->dest_dir);
        }
    }
    else if (using_stage)
    {
        rm_rf(work_dir);
    }

    if (out)
    {
        out->result = result;
        out->bytes_extracted = prog.extracted_bytes_done;
        out->files_extracted = prog.files_done;
        if (err_msg[0])
            set_err(out->error, sizeof out->error, err_msg);
    }
    return result;
}

/* ----------------------------------------- shared open-reader extractor -- */

static wb_archive_result_t extract_open_archive(struct archive *a,
                                                const char *dest_dir,
                                                const char *password,
                                                wb_collision_policy_t collision,
                                                bool stage_atomic,
                                                wb_archive_cancel_fn cancel_cb,
                                                wb_archive_progress_fn progress_cb,
                                                void *userdata,
                                                int64_t expected_total_bytes,
                                                wb_archive_format_t fmt,
                                                wb_archive_extract_out_t *out)
{
    if (out)
    {
        memset(out, 0, sizeof *out);
        out->format = fmt;
    }
    if (wb_mkdir_p(dest_dir, 0755) != 0)
    {
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            snprintf(out->error, sizeof out->error, "Could not create destination %s: %s",
                     dest_dir, strerror(errno));
        }
        return WB_ARCH_ERROR;
    }

    char work_dir[1024];
    bool using_stage = false;
    if (stage_atomic)
    {
        int n = snprintf(work_dir, sizeof work_dir, "%s/.wings-extract-%lld",
                         dest_dir, (long long)wb_mono_ms());
        if (n > 0 && (size_t)n < sizeof work_dir && wb_mkdir_p(work_dir, 0755) == 0)
            using_stage = true;
    }
    if (!using_stage)
        snprintf(work_dir, sizeof work_dir, "%s", dest_dir);

    unsigned char *wbuf = (unsigned char *)malloc(WB_EXTRACT_WRITE_BUF);
    if (!wbuf)
    {
        if (using_stage)
            rm_rf(work_dir);
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Out of memory allocating write buffer");
        }
        return WB_ARCH_ERROR;
    }

    wb_archive_progress_t prog;
    memset(&prog, 0, sizeof prog);
    prog.extracted_total_bytes = expected_total_bytes > 0 ? expected_total_bytes : 0;
    int64_t last_cb_ms = 0;

    wb_archive_result_t result = WB_ARCH_OK;
    char err_msg[256] = {0};
    struct archive_entry *entry = NULL;

    for (;;)
    {
        if (cancel_cb && cancel_cb(userdata))
        {
            result = WB_ARCH_CANCELLED;
            set_err(err_msg, sizeof err_msg, "Extraction cancelled");
            break;
        }

        int r = archive_read_next_header(a, &entry);
        if (r == ARCHIVE_EOF)
            break;
        if (r != ARCHIVE_OK && r != ARCHIVE_WARN)
        {
            if (is_password_error(a))
            {
                result = WB_ARCH_NEED_PASSWORD;
                set_err(err_msg, sizeof err_msg, "Archive password required or incorrect");
            }
            else
            {
                result = WB_ARCH_ERROR;
                set_err(err_msg, sizeof err_msg,
                        archive_error_string(a) ? archive_error_string(a) : "Failed reading archive header");
            }
            break;
        }

        if ((archive_entry_is_data_encrypted(entry) || archive_entry_is_metadata_encrypted(entry)) &&
            (!password || !*password))
        {
            result = WB_ARCH_NEED_PASSWORD;
            set_err(err_msg, sizeof err_msg, "Archive password required");
            break;
        }

        const char *raw_name = archive_entry_pathname(entry);
        char rel[768];
        if (!sanitize_entry_path(raw_name, rel, sizeof rel))
        {
            archive_read_data_skip(a);
            continue;
        }

        char full[1024];
        int fn = snprintf(full, sizeof full, "%s/%s", work_dir, rel);
        if (fn <= 0 || (size_t)fn >= sizeof full)
        {
            archive_read_data_skip(a);
            continue;
        }

        mode_t ftype = archive_entry_filetype(entry);
        if (ftype == AE_IFDIR)
        {
            if (wb_mkdir_p(full, 0755) != 0)
            {
                result = WB_ARCH_ERROR;
                snprintf(err_msg, sizeof err_msg, "Could not create directory %s: %s", full, strerror(errno));
                break;
            }
            continue;
        }
        if (ftype != AE_IFREG)
        {
            archive_read_data_skip(a);
            continue;
        }

        char *last_slash = strrchr(full, '/');
        if (last_slash && last_slash != full)
        {
            *last_slash = '\0';
            if (wb_mkdir_p(full, 0755) != 0)
            {
                *last_slash = '/';
                result = WB_ARCH_ERROR;
                snprintf(err_msg, sizeof err_msg, "Could not create parent dir for %s", rel);
                break;
            }
            *last_slash = '/';
        }

        char target[1024];
        snprintf(target, sizeof target, "%s", full);
        if (!using_stage)
        {
            struct stat st;
            if (lstat(target, &st) == 0)
            {
                if (collision == WB_COLLISION_SKIP)
                {
                    archive_read_data_skip(a);
                    continue;
                }
                if (collision == WB_COLLISION_RENAME)
                    make_unique_path(full, target, sizeof target);
            }
        }

        int fd = open(target, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0)
        {
            result = WB_ARCH_ERROR;
            snprintf(err_msg, sizeof err_msg, "Could not open %s: %s", target, strerror(errno));
            break;
        }

        snprintf(prog.current_entry, sizeof prog.current_entry, "%s", rel);
        prog.current_entry_size = archive_entry_size(entry);
        if (prog.current_entry_size < 0)
            prog.current_entry_size = 0;
        prog.current_entry_bytes_done = 0;

        size_t wlen = 0;
        const void *blk = NULL;
        size_t blk_sz = 0;
        la_int64_t blk_off = 0;
        bool file_ok = true;

        for (;;)
        {
            if (cancel_cb && cancel_cb(userdata))
            {
                result = WB_ARCH_CANCELLED;
                set_err(err_msg, sizeof err_msg, "Extraction cancelled");
                file_ok = false;
                break;
            }

            int dr = archive_read_data_block(a, &blk, &blk_sz, &blk_off);
            if (dr == ARCHIVE_EOF)
                break;
            if (dr != ARCHIVE_OK && dr != ARCHIVE_WARN)
            {
                if (is_password_error(a))
                {
                    result = WB_ARCH_NEED_PASSWORD;
                    set_err(err_msg, sizeof err_msg, "Archive password required or incorrect");
                }
                else
                {
                    result = WB_ARCH_ERROR;
                    set_err(err_msg, sizeof err_msg,
                            archive_error_string(a) ? archive_error_string(a) : "Corrupt archive data");
                }
                file_ok = false;
                break;
            }

            const unsigned char *src = (const unsigned char *)blk;
            size_t rem = blk_sz;
            while (rem > 0)
            {
                size_t space = WB_EXTRACT_WRITE_BUF - wlen;
                size_t take = rem < space ? rem : space;
                memcpy(wbuf + wlen, src, take);
                wlen += take;
                src += take;
                rem -= take;
                if (wlen == WB_EXTRACT_WRITE_BUF)
                {
                    if (write_all_fd(fd, wbuf, wlen) != 0)
                    {
                        result = WB_ARCH_ERROR;
                        snprintf(err_msg, sizeof err_msg, "Write failed on %s: %s", rel, strerror(errno));
                        file_ok = false;
                        break;
                    }
                    wlen = 0;
                }
            }
            if (!file_ok)
                break;

            prog.current_entry_bytes_done += (int64_t)blk_sz;
            prog.extracted_bytes_done += (int64_t)blk_sz;
            if (prog.extracted_bytes_done > prog.extracted_total_bytes)
                prog.extracted_total_bytes = prog.extracted_bytes_done;

            int64_t now = wb_mono_ms();
            if (progress_cb && (now - last_cb_ms >= 200))
            {
                last_cb_ms = now;
                progress_cb(&prog, userdata);
            }
        }

        if (file_ok && wlen > 0)
        {
            if (write_all_fd(fd, wbuf, wlen) != 0)
            {
                result = WB_ARCH_ERROR;
                snprintf(err_msg, sizeof err_msg, "Write failed on %s: %s", rel, strerror(errno));
                file_ok = false;
            }
        }
        close(fd);

        if (!file_ok)
        {
            unlink(target);
            break;
        }
        prog.files_done++;
    }

    free(wbuf);

    if (result == WB_ARCH_OK)
    {
        if (progress_cb)
            progress_cb(&prog, userdata);
        if (using_stage)
        {
            char commit_err[256] = {0};
            char primary[512] = {0};
            if (commit_staged_dir(work_dir, dest_dir, collision,
                                  primary, sizeof primary, commit_err, sizeof commit_err) != 0)
            {
                rm_rf(work_dir);
                result = WB_ARCH_ERROR;
                set_err(err_msg, sizeof err_msg, commit_err);
            }
            else if (out)
            {
                snprintf(out->output_path, sizeof out->output_path, "%s", primary);
            }
        }
        else if (out)
        {
            snprintf(out->output_path, sizeof out->output_path, "%s", dest_dir);
        }
    }
    else if (using_stage)
    {
        rm_rf(work_dir);
    }

    if (out)
    {
        out->result = result;
        out->bytes_extracted = prog.extracted_bytes_done;
        out->files_extracted = prog.files_done;
        if (err_msg[0])
            set_err(out->error, sizeof out->error, err_msg);
    }
    return result;
}

/* ---------------------------------------- HTTP-to-libarchive streaming -- */

#define WB_STREAM_BUF_SIZE (256u * 1024u)

typedef struct
{
    int64_t total_bytes;
    bool supports_range;
} wb_stream_probe_t;

static size_t stream_probe_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    (void)ptr;
    (void)userdata;
    return size * nmemb;
}

static size_t stream_probe_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
    wb_stream_probe_t *p = (wb_stream_probe_t *)userdata;
    size_t total = size * nitems;
    if (!p || total == 0)
        return total;
    if (total >= 5 && strncasecmp(buf, "HTTP/", 5) == 0)
    {
        p->total_bytes = 0;
        p->supports_range = false;
        return total;
    }
    char *colon = memchr(buf, ':', total);
    if (!colon)
        return total;
    size_t nlen = (size_t)(colon - buf);
    const char *val = colon + 1;
    size_t vlen = total - nlen - 1;
    while (vlen > 0 && (*val == ' ' || *val == '\t')) { val++; vlen--; }
    while (vlen > 0 && (val[vlen - 1] == '\r' || val[vlen - 1] == '\n' || val[vlen - 1] == ' '))
        vlen--;
    char tmp[128];
    if (vlen >= sizeof tmp)
        vlen = sizeof(tmp) - 1;
    memcpy(tmp, val, vlen);
    tmp[vlen] = '\0';

    if (nlen == 13 && strncasecmp(buf, "Content-Range", 13) == 0)
    {
        const char *slash = strchr(tmp, '/');
        if (slash && slash[1] && slash[1] != '*')
        {
            char *ep = NULL;
            long long sz = strtoll(slash + 1, &ep, 10);
            if (ep && *ep == '\0' && sz > 0)
            {
                p->total_bytes = (int64_t)sz;
                p->supports_range = true;
            }
        }
    }
    else if (nlen == 13 && strncasecmp(buf, "Accept-Ranges", 13) == 0)
    {
        if (strcasecmp(tmp, "bytes") == 0)
            p->supports_range = true;
    }
    else if (nlen == 14 && strncasecmp(buf, "Content-Length", 14) == 0 && !p->supports_range)
    {
        char *ep = NULL;
        long long sz = strtoll(tmp, &ep, 10);
        if (ep && *ep == '\0' && sz > 0)
            p->total_bytes = (int64_t)sz;
    }
    return total;
}

typedef struct
{
    CURL *easy;
    char url[2048];
    char cookie[4096];
    char referer[2048];
    char user_agent[512];
    int64_t total_bytes;
    int64_t pos;
    unsigned char *buf;
    size_t buf_cap;
    size_t buf_len;
    wb_archive_cancel_fn cancel_cb;
    void *userdata;
} wb_http_arch_ctx_t;

static size_t http_arch_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    wb_http_arch_ctx_t *ctx = (wb_http_arch_ctx_t *)userdata;
    size_t n = size * nmemb;
    if (n == 0)
        return 0;
    if (ctx->cancel_cb && ctx->cancel_cb(ctx->userdata))
        return 0;
    if (ctx->buf_len + n > ctx->buf_cap)
        return 0;
    memcpy(ctx->buf + ctx->buf_len, ptr, n);
    ctx->buf_len += n;
    return n;
}

static la_ssize_t http_arch_read_cb(struct archive *a, void *client_data, const void **buff)
{
    wb_http_arch_ctx_t *ctx = (wb_http_arch_ctx_t *)client_data;
    if (ctx->cancel_cb && ctx->cancel_cb(ctx->userdata))
    {
        archive_set_error(a, ECANCELED, "Extraction cancelled");
        return -1;
    }
    if (ctx->pos >= ctx->total_bytes)
        return 0;

    int64_t rem = ctx->total_bytes - ctx->pos;
    size_t want = rem < (int64_t)ctx->buf_cap ? (size_t)rem : ctx->buf_cap;
    int64_t end = ctx->pos + (int64_t)want - 1;

    char rbuf[64];
    snprintf(rbuf, sizeof rbuf, "%lld-%lld", (long long)ctx->pos, (long long)end);
    ctx->buf_len = 0;
    curl_easy_setopt(ctx->easy, CURLOPT_RANGE, rbuf);
    CURLcode rc = curl_easy_perform(ctx->easy);
    long code = 0;
    curl_easy_getinfo(ctx->easy, CURLINFO_RESPONSE_CODE, &code);
    if (rc != CURLE_OK || (code != 206 && code != 200) || ctx->buf_len == 0)
    {
        archive_set_error(a, EIO, "HTTP range read failed (curl=%d http=%ld)", (int)rc, code);
        return -1;
    }
    ctx->pos += (int64_t)ctx->buf_len;
    *buff = ctx->buf;
    return (la_ssize_t)ctx->buf_len;
}

static la_int64_t http_arch_skip_cb(struct archive *a, void *client_data, la_int64_t request)
{
    (void)a;
    wb_http_arch_ctx_t *ctx = (wb_http_arch_ctx_t *)client_data;
    if (request <= 0 || ctx->pos >= ctx->total_bytes)
        return 0;
    int64_t rem = ctx->total_bytes - ctx->pos;
    int64_t skip = request < rem ? request : rem;
    ctx->pos += skip;
    return skip;
}

static la_int64_t http_arch_seek_cb(struct archive *a, void *client_data, la_int64_t offset, int whence)
{
    (void)a;
    wb_http_arch_ctx_t *ctx = (wb_http_arch_ctx_t *)client_data;
    int64_t next = ctx->pos;
    if (whence == SEEK_SET)
        next = offset;
    else if (whence == SEEK_CUR)
        next = ctx->pos + offset;
    else if (whence == SEEK_END)
        next = ctx->total_bytes + offset;
    else
        return ARCHIVE_FATAL;
    if (next < 0)
        next = 0;
    if (next > ctx->total_bytes)
        next = ctx->total_bytes;
    ctx->pos = next;
    return next;
}

static int http_arch_close_cb(struct archive *a, void *client_data)
{
    (void)a;
    wb_http_arch_ctx_t *ctx = (wb_http_arch_ctx_t *)client_data;
    if (ctx)
    {
        if (ctx->easy)
            curl_easy_cleanup(ctx->easy);
        free(ctx->buf);
        free(ctx);
    }
    return ARCHIVE_OK;
}

wb_archive_result_t wb_archive_extract_stream(const wb_archive_stream_req_t *req,
                                              wb_archive_extract_out_t *out)
{
    if (out)
        memset(out, 0, sizeof *out);
    if (!req || !req->url || !*req->url || !req->dest_dir || !*req->dest_dir)
    {
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Invalid streaming extraction arguments");
        }
        return WB_ARCH_ERROR;
    }
    char norm[2048];
    if (!wb_normalize_download_url(req->url, norm, sizeof norm))
    {
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Invalid archive URL");
        }
        return WB_ARCH_ERROR;
    }

    wb_archive_format_t fmt = wb_archive_detect_format(req->filename ? req->filename : norm);

    /* Probe upstream for Range support + exact size. */
    wb_stream_probe_t pr;
    memset(&pr, 0, sizeof pr);
    CURL *probe = curl_easy_init();
    if (!probe)
        return WB_ARCH_STREAM_UNSUPPORTED;
    wb_http_apply_tls(probe);
    curl_easy_setopt(probe, CURLOPT_URL, norm);
    curl_easy_setopt(probe, CURLOPT_USERAGENT,
                     (req->user_agent && *req->user_agent) ? req->user_agent : "wings-dl/1.0");
    curl_easy_setopt(probe, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(probe, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(probe, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(probe, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(probe, CURLOPT_RANGE, "0-0");
    curl_easy_setopt(probe, CURLOPT_WRITEFUNCTION, stream_probe_write_cb);
    curl_easy_setopt(probe, CURLOPT_HEADERFUNCTION, stream_probe_header_cb);
    curl_easy_setopt(probe, CURLOPT_HEADERDATA, &pr);
    if (req->cookie && *req->cookie)
        curl_easy_setopt(probe, CURLOPT_COOKIE, req->cookie);
    if (req->referer && *req->referer)
        curl_easy_setopt(probe, CURLOPT_REFERER, req->referer);

    CURLcode prc = curl_easy_perform(probe);
    long pcode = 0;
    char *eff = NULL;
    if (prc == CURLE_OK)
    {
        curl_easy_getinfo(probe, CURLINFO_RESPONSE_CODE, &pcode);
        curl_easy_getinfo(probe, CURLINFO_EFFECTIVE_URL, &eff);
    }
    char final_url[2048];
    snprintf(final_url, sizeof final_url, "%s", (eff && *eff) ? eff : norm);
    curl_easy_cleanup(probe);

    if (prc != CURLE_OK || pcode != 206 || !pr.supports_range || pr.total_bytes <= 0)
    {
        if (out)
            out->result = WB_ARCH_STREAM_UNSUPPORTED;
        return WB_ARCH_STREAM_UNSUPPORTED;
    }

    wb_http_arch_ctx_t *ctx = (wb_http_arch_ctx_t *)calloc(1, sizeof *ctx);
    if (!ctx)
        return WB_ARCH_ERROR;
    ctx->buf = (unsigned char *)malloc(WB_STREAM_BUF_SIZE);
    ctx->easy = curl_easy_init();
    if (!ctx->buf || !ctx->easy)
    {
        if (ctx->easy) curl_easy_cleanup(ctx->easy);
        free(ctx->buf);
        free(ctx);
        return WB_ARCH_ERROR;
    }
    ctx->buf_cap = WB_STREAM_BUF_SIZE;
    ctx->total_bytes = pr.total_bytes;
    ctx->cancel_cb = req->cancel_cb;
    ctx->userdata = req->userdata;
    snprintf(ctx->url, sizeof ctx->url, "%s", final_url);
    if (req->cookie && *req->cookie)
        snprintf(ctx->cookie, sizeof ctx->cookie, "%s", req->cookie);
    if (req->referer && *req->referer)
        snprintf(ctx->referer, sizeof ctx->referer, "%s", req->referer);
    snprintf(ctx->user_agent, sizeof ctx->user_agent, "%s",
             (req->user_agent && *req->user_agent) ? req->user_agent : "wings-dl/1.0");

    wb_http_apply_tls(ctx->easy);
    curl_easy_setopt(ctx->easy, CURLOPT_URL, ctx->url);
    curl_easy_setopt(ctx->easy, CURLOPT_USERAGENT, ctx->user_agent);
    curl_easy_setopt(ctx->easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(ctx->easy, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(ctx->easy, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(ctx->easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(ctx->easy, CURLOPT_LOW_SPEED_TIME, 20L);
    curl_easy_setopt(ctx->easy, CURLOPT_WRITEFUNCTION, http_arch_write_cb);
    curl_easy_setopt(ctx->easy, CURLOPT_WRITEDATA, ctx);
    if (ctx->cookie[0])
        curl_easy_setopt(ctx->easy, CURLOPT_COOKIE, ctx->cookie);
    if (ctx->referer[0])
        curl_easy_setopt(ctx->easy, CURLOPT_REFERER, ctx->referer);

    struct archive *a = archive_read_new();
    if (!a)
    {
        http_arch_close_cb(NULL, ctx);
        return WB_ARCH_ERROR;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (req->password && *req->password)
        archive_read_add_passphrase(a, req->password);
    archive_read_set_read_callback(a, http_arch_read_cb);
    archive_read_set_skip_callback(a, http_arch_skip_cb);
    archive_read_set_seek_callback(a, http_arch_seek_cb);
    archive_read_set_close_callback(a, http_arch_close_cb);
    archive_read_set_callback_data(a, ctx);

    if (archive_read_open1(a) != ARCHIVE_OK)
    {
        wb_archive_result_t rc = is_password_error(a) ? WB_ARCH_NEED_PASSWORD : WB_ARCH_STREAM_UNSUPPORTED;
        if (out)
        {
            out->result = rc;
            out->format = fmt;
            set_err(out->error, sizeof out->error,
                    archive_error_string(a) ? archive_error_string(a) : "Could not open streamed archive");
        }
        archive_read_free(a);
        return rc;
    }

    wb_archive_result_t rc = extract_open_archive(a, req->dest_dir, req->password,
                                                  req->collision, req->stage_atomic,
                                                  req->cancel_cb, req->progress_cb,
                                                  req->userdata,
                                                  req->expected_size > 0 ? req->expected_size : pr.total_bytes,
                                                  fmt, out);
    archive_read_free(a);
    return rc;
}

/* ---------------------------- rolling-delete multi-part volume extract -- */

typedef struct
{
    char stage_dir[1024];
    const wb_archive_multipart_req_t *req;
    size_t part_count;
    char (*part_paths)[1024];
    int64_t *part_sizes;
    int64_t *part_offsets;
    bool *part_on_disk;
    int64_t total_size;
    int64_t pos;
    size_t cur_part;
    int cur_fd;
    int64_t cur_fd_off;
    unsigned char *buf;
    size_t buf_cap;
} wb_mp_ctx_t;

static bool mp_dl_control_cb(void *userdata, bool *out_paused, bool *out_cancelled)
{
    wb_mp_ctx_t *ctx = (wb_mp_ctx_t *)userdata;
    bool c = (ctx->req->cancel_cb && ctx->req->cancel_cb(ctx->req->userdata));
    if (out_paused) *out_paused = false;
    if (out_cancelled) *out_cancelled = c;
    return c;
}

static int mp_ensure_part(wb_mp_ctx_t *ctx, size_t idx)
{
    if (idx >= ctx->part_count)
        return -1;
    if (ctx->part_on_disk[idx] && access(ctx->part_paths[idx], R_OK) == 0)
        return 0;

    wb_dl_request_t dreq;
    memset(&dreq, 0, sizeof dreq);
    dreq.url = ctx->req->parts[idx].url;
    dreq.dest_path = ctx->part_paths[idx];
    dreq.cookie = ctx->req->cookie;
    dreq.referer = ctx->req->referer;
    dreq.user_agent = ctx->req->user_agent;
    dreq.connections = 4;
    dreq.expected_size = ctx->part_sizes[idx];
    dreq.control_cb = mp_dl_control_cb;
    dreq.userdata = ctx;

    wb_dl_outcome_t dout;
    if (wb_download_run(&dreq, &dout) != WB_DL_OK)
        return -1;

    struct stat st;
    if (stat(ctx->part_paths[idx], &st) != 0 || st.st_size <= 0)
        return -1;
    ctx->part_on_disk[idx] = true;
    if (ctx->part_sizes[idx] <= 0)
        ctx->part_sizes[idx] = (int64_t)st.st_size;
    return 0;
}

static void mp_evict_prior_parts(wb_mp_ctx_t *ctx, size_t keep_idx)
{
    for (size_t i = 0; i < keep_idx && i < ctx->part_count; i++)
    {
        if (ctx->part_on_disk[i])
        {
            unlink(ctx->part_paths[i]);
            ctx->part_on_disk[i] = false;
        }
    }
}

static int mp_open_part_fd(wb_mp_ctx_t *ctx, size_t idx, int64_t part_off)
{
    if (ctx->cur_fd >= 0 && ctx->cur_part != idx)
    {
        close(ctx->cur_fd);
        ctx->cur_fd = -1;
    }
    if (mp_ensure_part(ctx, idx) != 0)
        return -1;
    if (ctx->cur_fd < 0)
    {
        ctx->cur_fd = open(ctx->part_paths[idx], O_RDONLY);
        if (ctx->cur_fd < 0)
            return -1;
        ctx->cur_part = idx;
        ctx->cur_fd_off = 0;
    }
    if (ctx->cur_fd_off != part_off)
    {
        if (lseek(ctx->cur_fd, (off_t)part_off, SEEK_SET) < 0)
            return -1;
        ctx->cur_fd_off = part_off;
    }
    /* Rolling delete: once sequential extraction advances past earlier parts, drop them. */
    if (idx > 0)
        mp_evict_prior_parts(ctx, idx);
    return 0;
}

static la_ssize_t mp_read_cb(struct archive *a, void *client_data, const void **buff)
{
    wb_mp_ctx_t *ctx = (wb_mp_ctx_t *)client_data;
    if (ctx->req->cancel_cb && ctx->req->cancel_cb(ctx->req->userdata))
    {
        archive_set_error(a, ECANCELED, "Extraction cancelled");
        return -1;
    }
    if (ctx->pos >= ctx->total_size)
        return 0;

    size_t idx = 0;
    while (idx + 1 < ctx->part_count && ctx->pos >= ctx->part_offsets[idx + 1])
        idx++;
    int64_t local_off = ctx->pos - ctx->part_offsets[idx];
    if (mp_open_part_fd(ctx, idx, local_off) != 0)
    {
        archive_set_error(a, EIO, "Could not read archive part %zu", idx + 1);
        return -1;
    }
    ssize_t r = read(ctx->cur_fd, ctx->buf, ctx->buf_cap);
    if (r < 0)
    {
        archive_set_error(a, errno, "Part read error: %s", strerror(errno));
        return -1;
    }
    if (r == 0)
        return 0;
    ctx->cur_fd_off += r;
    ctx->pos += r;
    *buff = ctx->buf;
    return (la_ssize_t)r;
}

static la_int64_t mp_skip_cb(struct archive *a, void *client_data, la_int64_t request)
{
    (void)a;
    wb_mp_ctx_t *ctx = (wb_mp_ctx_t *)client_data;
    if (request <= 0 || ctx->pos >= ctx->total_size)
        return 0;
    int64_t rem = ctx->total_size - ctx->pos;
    int64_t skip = request < rem ? request : rem;
    ctx->pos += skip;
    return skip;
}

static la_int64_t mp_seek_cb(struct archive *a, void *client_data, la_int64_t offset, int whence)
{
    (void)a;
    wb_mp_ctx_t *ctx = (wb_mp_ctx_t *)client_data;
    int64_t next = ctx->pos;
    if (whence == SEEK_SET)
        next = offset;
    else if (whence == SEEK_CUR)
        next = ctx->pos + offset;
    else if (whence == SEEK_END)
        next = ctx->total_size + offset;
    else
        return ARCHIVE_FATAL;
    if (next < 0)
        next = 0;
    if (next > ctx->total_size)
        next = ctx->total_size;
    ctx->pos = next;
    return next;
}

static int mp_close_cb(struct archive *a, void *client_data)
{
    (void)a;
    wb_mp_ctx_t *ctx = (wb_mp_ctx_t *)client_data;
    if (ctx)
    {
        if (ctx->cur_fd >= 0)
            close(ctx->cur_fd);
        if (ctx->stage_dir[0])
            rm_rf(ctx->stage_dir);
        free(ctx->part_paths);
        free(ctx->part_sizes);
        free(ctx->part_offsets);
        free(ctx->part_on_disk);
        free(ctx->buf);
        free(ctx);
    }
    return ARCHIVE_OK;
}

wb_archive_result_t wb_archive_extract_multipart_rolling(const wb_archive_multipart_req_t *req,
                                                         wb_archive_extract_out_t *out)
{
    if (out)
        memset(out, 0, sizeof *out);
    if (!req || !req->parts || req->part_count == 0 || !req->dest_dir || !*req->dest_dir)
    {
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Invalid multipart extraction arguments");
        }
        return WB_ARCH_ERROR;
    }

    wb_archive_format_t fmt = wb_archive_detect_format(
        req->parts[0].filename ? req->parts[0].filename : req->parts[0].url);

    wb_mp_ctx_t *ctx = (wb_mp_ctx_t *)calloc(1, sizeof *ctx);
    if (!ctx)
        return WB_ARCH_ERROR;
    ctx->req = req;
    ctx->part_count = req->part_count;
    ctx->cur_fd = -1;
    ctx->buf_cap = WB_EXTRACT_READ_BLK;
    ctx->buf = (unsigned char *)malloc(ctx->buf_cap);
    ctx->part_paths = calloc(req->part_count, sizeof(*ctx->part_paths));
    ctx->part_sizes = calloc(req->part_count, sizeof(*ctx->part_sizes));
    ctx->part_offsets = calloc(req->part_count, sizeof(*ctx->part_offsets));
    ctx->part_on_disk = calloc(req->part_count, sizeof(*ctx->part_on_disk));
    if (!ctx->buf || !ctx->part_paths || !ctx->part_sizes || !ctx->part_offsets || !ctx->part_on_disk)
    {
        mp_close_cb(NULL, ctx);
        return WB_ARCH_ERROR;
    }

    snprintf(ctx->stage_dir, sizeof ctx->stage_dir, "%s/.wings-mp-%lld",
             req->dest_dir, (long long)wb_mono_ms());
    if (wb_mkdir_p(ctx->stage_dir, 0755) != 0)
    {
        mp_close_cb(NULL, ctx);
        if (out)
        {
            out->result = WB_ARCH_ERROR;
            set_err(out->error, sizeof out->error, "Could not create multipart staging directory");
        }
        return WB_ARCH_ERROR;
    }

    /* Probe every part size upfront so SEEK_END (7z/ZIP central directory) works without downloading all parts. */
    int64_t running_off = 0;
    for (size_t i = 0; i < req->part_count; i++)
    {
        snprintf(ctx->part_paths[i], sizeof ctx->part_paths[i], "%s/part-%04zu.bin", ctx->stage_dir, i + 1);
        int64_t sz = req->parts[i].expected_size;
        if (sz <= 0)
        {
            wb_stream_probe_t pr;
            memset(&pr, 0, sizeof pr);
            CURL *eh = curl_easy_init();
            if (eh)
            {
                wb_http_apply_tls(eh);
                curl_easy_setopt(eh, CURLOPT_URL, req->parts[i].url);
                curl_easy_setopt(eh, CURLOPT_FOLLOWLOCATION, 1L);
                curl_easy_setopt(eh, CURLOPT_MAXREDIRS, 10L);
                curl_easy_setopt(eh, CURLOPT_CONNECTTIMEOUT, 10L);
                curl_easy_setopt(eh, CURLOPT_TIMEOUT, 20L);
                curl_easy_setopt(eh, CURLOPT_RANGE, "0-0");
                curl_easy_setopt(eh, CURLOPT_WRITEFUNCTION, stream_probe_write_cb);
                curl_easy_setopt(eh, CURLOPT_HEADERFUNCTION, stream_probe_header_cb);
                curl_easy_setopt(eh, CURLOPT_HEADERDATA, &pr);
                if (req->cookie && *req->cookie)
                    curl_easy_setopt(eh, CURLOPT_COOKIE, req->cookie);
                if (req->referer && *req->referer)
                    curl_easy_setopt(eh, CURLOPT_REFERER, req->referer);
                if (curl_easy_perform(eh) == CURLE_OK && pr.total_bytes > 0)
                    sz = pr.total_bytes;
                curl_easy_cleanup(eh);
            }
        }
        if (sz <= 0)
        {
            mp_close_cb(NULL, ctx);
            if (out)
            {
                out->result = WB_ARCH_ERROR;
                snprintf(out->error, sizeof out->error, "Could not determine size of archive part %zu", i + 1);
            }
            return WB_ARCH_ERROR;
        }
        ctx->part_offsets[i] = running_off;
        ctx->part_sizes[i] = sz;
        running_off += sz;
    }
    ctx->total_size = running_off;

    struct archive *a = archive_read_new();
    if (!a)
    {
        mp_close_cb(NULL, ctx);
        return WB_ARCH_ERROR;
    }
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (req->password && *req->password)
        archive_read_add_passphrase(a, req->password);
    archive_read_set_read_callback(a, mp_read_cb);
    archive_read_set_skip_callback(a, mp_skip_cb);
    archive_read_set_seek_callback(a, mp_seek_cb);
    archive_read_set_close_callback(a, mp_close_cb);
    archive_read_set_callback_data(a, ctx);

    if (archive_read_open1(a) != ARCHIVE_OK)
    {
        wb_archive_result_t rc = is_password_error(a) ? WB_ARCH_NEED_PASSWORD : WB_ARCH_ERROR;
        if (out)
        {
            out->result = rc;
            out->format = fmt;
            set_err(out->error, sizeof out->error,
                    archive_error_string(a) ? archive_error_string(a) : "Could not open multipart archive");
        }
        archive_read_free(a);
        return rc;
    }

    wb_archive_result_t rc = extract_open_archive(a, req->dest_dir, req->password,
                                                  req->collision, req->stage_atomic,
                                                  req->cancel_cb, req->progress_cb,
                                                  req->userdata, ctx->total_size, fmt, out);
    archive_read_free(a);
    return rc;
}
