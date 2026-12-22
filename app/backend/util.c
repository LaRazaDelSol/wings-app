/* Wings native backend - core utilities, logging ring buffer, and filesystem helpers.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "backend.h"
#include "ca.h"

#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WB_LOG_CAPACITY 512
#define WB_LOG_MSG_MAX 512

static char g_data_dir[512] = WINGS_BACKEND_DEFAULT_DATA_DIR;

const char *wb_data_dir(void)
{
    return g_data_dir;
}

void wb_set_data_dir(const char *dir)
{
    if (!dir || !*dir)
        return;
    snprintf(g_data_dir, sizeof g_data_dir, "%s", dir);
    size_t n = strlen(g_data_dir);
    while (n > 1 && g_data_dir[n - 1] == '/')
        g_data_dir[--n] = '\0';
}

const char *wb_ca_bundle_pem(void)
{
    return wings_backend_ca;
}

size_t wb_ca_bundle_len(void)
{
    return sizeof(wings_backend_ca) - 1;
}

/* ------------------------------------------------------------------- time -- */

int64_t wb_now_sec(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return (int64_t)time(NULL);
    return (int64_t)ts.tv_sec;
}

int64_t wb_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return (int64_t)time(NULL) * 1000;
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

int64_t wb_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return wb_now_ms();
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
}

/* ---------------------------------------------------------------- logging -- */

typedef struct
{
    int64_t seq;
    int64_t ts;
    char level[16];
    char component[32];
    char message[WB_LOG_MSG_MAX];
} wb_log_entry_t;

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static wb_log_entry_t g_log_ring[WB_LOG_CAPACITY];
static size_t g_log_head = 0;
static size_t g_log_count = 0;
static int64_t g_log_seq = 0;

void wb_log_init(void)
{
    pthread_mutex_lock(&g_log_lock);
    g_log_head = 0;
    g_log_count = 0;
    g_log_seq = 0;
    pthread_mutex_unlock(&g_log_lock);
}

void wb_log_shutdown(void)
{
    /* Static mutex; nothing to free. */
}

void wb_log(const char *level, const char *component, const char *fmt, ...)
{
    char msg[WB_LOG_MSG_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt ? fmt : "", ap);
    va_end(ap);

    const char *lvl = (level && *level) ? level : "info";
    const char *comp = (component && *component) ? component : "backend";
    int64_t now = wb_now_sec();

    pthread_mutex_lock(&g_log_lock);
    size_t idx = (g_log_head + g_log_count) % WB_LOG_CAPACITY;
    if (g_log_count == WB_LOG_CAPACITY)
        g_log_head = (g_log_head + 1) % WB_LOG_CAPACITY;
    else
        g_log_count++;
    g_log_seq++;
    wb_log_entry_t *e = &g_log_ring[idx];
    e->seq = g_log_seq;
    e->ts = now;
    snprintf(e->level, sizeof e->level, "%s", lvl);
    snprintf(e->component, sizeof e->component, "%s", comp);
    snprintf(e->message, sizeof e->message, "%s", msg);
    pthread_mutex_unlock(&g_log_lock);
}

void wb_log_clear(void)
{
    pthread_mutex_lock(&g_log_lock);
    g_log_head = 0;
    g_log_count = 0;
    pthread_mutex_unlock(&g_log_lock);
}

cJSON *wb_log_snapshot_json(int64_t since_seq)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (!root || !arr)
    {
        cJSON_Delete(root);
        cJSON_Delete(arr);
        return NULL;
    }
    pthread_mutex_lock(&g_log_lock);
    int64_t last_seq = g_log_seq;
    size_t matched = 0;
    for (size_t i = 0; i < g_log_count; i++)
    {
        const wb_log_entry_t *e = &g_log_ring[(g_log_head + i) % WB_LOG_CAPACITY];
        if (e->seq <= since_seq)
            continue;
        cJSON *item = cJSON_CreateObject();
        if (!item)
            continue;
        cJSON_AddNumberToObject(item, "seq", (double)e->seq);
        cJSON_AddNumberToObject(item, "ts", (double)e->ts);
        cJSON_AddStringToObject(item, "level", e->level);
        cJSON_AddStringToObject(item, "component", e->component);
        cJSON_AddStringToObject(item, "message", e->message);
        cJSON_AddItemToArray(arr, item);
        matched++;
    }
    pthread_mutex_unlock(&g_log_lock);
    cJSON_AddNumberToObject(root, "count", (double)matched);
    cJSON_AddNumberToObject(root, "capacity", (double)WB_LOG_CAPACITY);
    cJSON_AddNumberToObject(root, "lastSeq", (double)last_seq);
    cJSON_AddItemToObject(root, "logs", arr);
    return root;
}

/* ------------------------------------------------------------- filesystem -- */

int wb_mkdir_p(const char *path, unsigned mode)
{
    if (!path || !*path)
        return -1;
    char tmp[1024];
    int n = snprintf(tmp, sizeof tmp, "%s", path);
    if (n <= 0 || (size_t)n >= sizeof tmp)
        return -1;
    while (n > 1 && tmp[n - 1] == '/')
        tmp[--n] = '\0';
    for (char *p = tmp + 1; *p; p++)
    {
        if (*p == '/')
        {
            *p = '\0';
            if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }
    if (mkdir(tmp, (mode_t)mode) != 0 && errno != EEXIST)
        return -1;
    return 0;
}

int wb_write_file_atomic(const char *path, const void *data, size_t len, char *err, size_t err_sz)
{
    if (!path || !*path || (!data && len > 0))
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Invalid file write arguments");
        return -1;
    }
    char dir[1024];
    snprintf(dir, sizeof dir, "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir)
    {
        *slash = '\0';
        if (wb_mkdir_p(dir, 0755) != 0)
        {
            if (err && err_sz)
                snprintf(err, err_sz, "Could not create directory %s: %s", dir, strerror(errno));
            return -1;
        }
    }
    char tmp[1088];
    int n = snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof tmp)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Temporary file path too long");
        return -1;
    }
    FILE *fp = fopen(tmp, "wb");
    if (!fp)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Could not open %s: %s", tmp, strerror(errno));
        return -1;
    }
    if (len > 0 && fwrite(data, 1, len, fp) != len)
    {
        int saved = errno;
        fclose(fp);
        unlink(tmp);
        if (err && err_sz)
            snprintf(err, err_sz, "Could not write %s: %s", tmp, strerror(saved));
        return -1;
    }
    if (fclose(fp) != 0)
    {
        int saved = errno;
        unlink(tmp);
        if (err && err_sz)
            snprintf(err, err_sz, "Could not close %s: %s", tmp, strerror(saved));
        return -1;
    }
    if (rename(tmp, path) != 0)
    {
        int saved = errno;
        unlink(tmp);
        if (err && err_sz)
            snprintf(err, err_sz, "Could not replace %s: %s", path, strerror(saved));
        return -1;
    }
    return 0;
}

char *wb_read_file_bounded(const char *path, size_t max_bytes, size_t *out_len, char *err, size_t err_sz)
{
    if (out_len)
        *out_len = 0;
    struct stat st;
    if (!path || stat(path, &st) != 0)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Could not read %s: %s", path ? path : "", strerror(errno));
        return NULL;
    }
    if (!S_ISREG(st.st_mode) || st.st_size < 0)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Not a regular file: %s", path);
        return NULL;
    }
    if ((uint64_t)st.st_size > (uint64_t)max_bytes)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "File exceeds size limit: %s", path);
        return NULL;
    }
    size_t sz = (size_t)st.st_size;
    char *buf = malloc(sz + 1);
    if (!buf)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Out of memory");
        return NULL;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Could not open %s: %s", path, strerror(errno));
        free(buf);
        return NULL;
    }
    if (sz > 0 && fread(buf, 1, sz, fp) != sz)
    {
        if (err && err_sz)
            snprintf(err, err_sz, "Could not read %s", path);
        fclose(fp);
        free(buf);
        return NULL;
    }
    fclose(fp);
    buf[sz] = '\0';
    if (out_len)
        *out_len = sz;
    return buf;
}

bool wb_normalize_path(const char *in, char *out, size_t out_sz)
{
    if (!in || !out || out_sz < 2)
        return false;
    const char *segs[128];
    size_t lens[128];
    size_t depth = 0;
    const char *p = in;
    while (*p)
    {
        while (*p == '/')
            p++;
        if (!*p)
            break;
        const char *start = p;
        while (*p && *p != '/')
            p++;
        size_t len = (size_t)(p - start);
        if (len == 1 && start[0] == '.')
            continue;
        if (len == 2 && start[0] == '.' && start[1] == '.')
        {
            if (depth > 0)
                depth--;
            continue;
        }
        if (depth >= 128)
            return false;
        segs[depth] = start;
        lens[depth] = len;
        depth++;
    }
    if (depth == 0)
    {
        out[0] = '/';
        out[1] = '\0';
        return true;
    }
    size_t pos = 0;
    for (size_t i = 0; i < depth; i++)
    {
        if (pos + 1 + lens[i] >= out_sz)
            return false;
        out[pos++] = '/';
        memcpy(out + pos, segs[i], lens[i]);
        pos += lens[i];
    }
    out[pos] = '\0';
    return true;
}

bool wb_valid_filename(const char *name)
{
    if (!name || !*name)
        return false;
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
    {
        if (*p < 0x20 || *p == '/' || *p == '\\')
            return false;
    }
    return true;
}

/* ----------------------------------------------------------- URL helpers -- */

static int hex_val(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
        return 10 + (c - 'A');
    return -1;
}

static void url_decode_impl(const char *src, char *dst, size_t dst_sz, bool plus_as_space)
{
    if (!dst || dst_sz == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    size_t out = 0;
    for (size_t i = 0; src[i] && out + 1 < dst_sz; i++)
    {
        if (src[i] == '%' && src[i + 1] && src[i + 2])
        {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                dst[out++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        if (plus_as_space && src[i] == '+')
            dst[out++] = ' ';
        else
            dst[out++] = src[i];
    }
    dst[out] = '\0';
}

void wb_url_decode(const char *src, char *dst, size_t dst_sz)
{
    url_decode_impl(src, dst, dst_sz, false);
}

bool wb_query_param(const char *query, const char *key, char *out, size_t out_sz)
{
    if (!query || !key || !*key || !out || out_sz == 0)
        return false;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p)
    {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        const char *eq = memchr(p, '=', seg_len);
        if (eq)
        {
            size_t name_len = (size_t)(eq - p);
            if (name_len == klen && memcmp(p, key, klen) == 0)
            {
                size_t vlen = seg_len - name_len - 1;
                char raw[1024];
                if (vlen >= sizeof raw)
                    vlen = sizeof(raw) - 1;
                memcpy(raw, eq + 1, vlen);
                raw[vlen] = '\0';
                url_decode_impl(raw, out, out_sz, true);
                return true;
            }
        }
        if (!amp)
            break;
        p = amp + 1;
    }
    return false;
}

static bool starts_with_ci(const char *s, const char *prefix)
{
    while (*prefix)
    {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*prefix))
            return false;
        s++;
        prefix++;
    }
    return true;
}

static int b64_val(unsigned char c)
{
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return 26 + (c - 'a');
    if (c >= '0' && c <= '9')
        return 52 + (c - '0');
    if (c == '+' || c == '-')
        return 62;
    if (c == '/' || c == '_')
        return 63;
    return -1;
}

static bool try_decode_base64_url(const char *in, size_t in_len, char *dst, size_t dst_sz)
{
    if (in_len < 12)
        return false;

    size_t out_len = 0;
    uint32_t acc = 0;
    int bits = 0;
    bool seen_pad = false;

    for (size_t i = 0; i < in_len; i++)
    {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        if (c == '=')
        {
            seen_pad = true;
            continue;
        }
        if (seen_pad)
            return false;
        int v = b64_val(c);
        if (v < 0)
            return false;
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            unsigned char byte = (unsigned char)((acc >> bits) & 0xFFu);
            if (byte == 0 || out_len + 1 >= dst_sz)
                return false;
            dst[out_len++] = (char)byte;
        }
    }
    dst[out_len] = '\0';
    return out_len >= 10;
}

bool wb_normalize_download_url(const char *raw, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return false;
    out[0] = '\0';
    if (!raw || !*raw)
        return false;

    const char *start = raw;
    while (*start && isspace((unsigned char)*start))
        start++;
    size_t len = strlen(start);
    while (len > 0 && isspace((unsigned char)start[len - 1]))
        len--;
    if (len == 0)
        return false;

    char work[2048];
    if (len >= sizeof work)
        return false;
    memcpy(work, start, len);
    work[len] = '\0';

    /* Decode base64 / base64url wrapped catalog links when not already http(s)://. */
    if (!starts_with_ci(work, "http://") && !starts_with_ci(work, "https://"))
    {
        char decoded[2048];
        if (!try_decode_base64_url(work, len, decoded, sizeof decoded))
            return false;
        const char *ds = decoded;
        while (*ds && isspace((unsigned char)*ds))
            ds++;
        size_t dlen = strlen(ds);
        while (dlen > 0 && isspace((unsigned char)ds[dlen - 1]))
            dlen--;
        if (dlen == 0 || dlen >= sizeof work)
            return false;
        memcpy(work, ds, dlen);
        work[dlen] = '\0';
    }

    /* Unescape common HTML ampersand entities and strip #fragment. */
    char clean[2048];
    size_t ci = 0;
    for (size_t i = 0; work[i]; i++)
    {
        if (work[i] == '#')
            break;
        if (work[i] == '&')
        {
            if (starts_with_ci(work + i, "&amp;"))
            {
                if (ci + 1 >= sizeof clean)
                    return false;
                clean[ci++] = '&';
                i += 4;
                continue;
            }
            if (starts_with_ci(work + i, "&#38;"))
            {
                if (ci + 1 >= sizeof clean)
                    return false;
                clean[ci++] = '&';
                i += 4;
                continue;
            }
            if (starts_with_ci(work + i, "&#x26;"))
            {
                if (ci + 1 >= sizeof clean)
                    return false;
                clean[ci++] = '&';
                i += 5;
                continue;
            }
        }
        unsigned char c = (unsigned char)work[i];
        if (c < 0x20 || c == 0x7F)
            return false;
        if (ci + 1 >= sizeof clean)
            return false;
        clean[ci++] = (char)c;
    }
    while (ci > 0 && isspace((unsigned char)clean[ci - 1]))
        ci--;
    clean[ci] = '\0';

    size_t scheme_len = 0;
    if (starts_with_ci(clean, "https://"))
        scheme_len = 8;
    else if (starts_with_ci(clean, "http://"))
        scheme_len = 7;
    else
        return false;

    /* Require a non-empty authority/host and reject interior whitespace. */
    if (clean[scheme_len] == '\0' || clean[scheme_len] == '/' ||
        clean[scheme_len] == '?' || isspace((unsigned char)clean[scheme_len]))
        return false;
    for (size_t i = 0; i < ci; i++)
    {
        if (isspace((unsigned char)clean[i]))
            return false;
    }

    if (ci + 1 > out_sz)
        return false;
    memcpy(out, clean, ci + 1);
    return true;
}
