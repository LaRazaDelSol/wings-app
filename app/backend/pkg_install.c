/* Wings native backend - native PS5 package install (sceAppInstUtil).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Console behaviour (matches what Pegasus DL 1.11.0 did, verified against its binary):
 *  - local install: switch this process to the SYSTEM AuthID (needs kstuff kernel R/W),
 *    sceAppInstUtilInitialize once, sceAppInstUtilInstallByPackage with uri=/user/data/...,
 *    then uri=file:///user/data/... as a fallback, then restore the previous AuthID.
 *  - URL handoff: sceAppInstUtilInstallByPackage with the http(s) URL under the current
 *    AuthID; the PS5's own Downloads fetches and installs it.
 */
#include "pkg_install.h"
#include "backend.h"
#include "pkg_proxy.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

static pthread_mutex_t g_pkg_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_err(char *err, size_t sz, const char *msg)
{
    if (err && sz > 0)
        snprintf(err, sz, "%s", msg ? msg : "");
}

#ifdef WINGS_BACKEND_TEST
static char g_test_prefix[512] = {0};
void wb_pkg_set_test_prefix(const char *prefix)
{
    snprintf(g_test_prefix, sizeof g_test_prefix, "%s", prefix ? prefix : "");
}
#endif

void wb_pkg_stage_dir(char *out, size_t out_sz)
{
    if (out && out_sz > 0)
        snprintf(out, out_sz, "%s/pkg-stage", wb_data_dir());
}

bool wb_pkg_path_installable_in_place(const char *path)
{
    if (!path)
        return false;
#ifdef WINGS_BACKEND_TEST
    size_t n = strlen(g_test_prefix);
    if (n > 0 && strncmp(path, g_test_prefix, n) == 0 && path[n] == '/')
        return true;
#endif
    return strncmp(path, "/data/", 6) == 0 || strncmp(path, "/user/data/", 11) == 0;
}

void wb_pkg_installer_path(const char *path, char *out, size_t out_sz)
{
    if (!out || out_sz == 0)
        return;
    if (path && strncmp(path, "/data/", 6) == 0)
        snprintf(out, out_sz, "/user%s", path);
    else
        snprintf(out, out_sz, "%s", path ? path : "");
}

bool wb_pkg_url_is_native_pkg(const char *url)
{
    if (!url || (strncasecmp(url, "http://", 7) != 0 && strncasecmp(url, "https://", 8) != 0))
        return false;
    size_t n = strcspn(url, "?#");
    /* ".fpkg"/".ffpkg" end in "fpkg", so they never match: those stay in the fast queue. */
    return n >= 4 && strncasecmp(url + n - 4, ".pkg", 4) == 0;
}

static bool has_control_chars(const char *s)
{
    for (const unsigned char *p = (const unsigned char *)s; p && *p; p++)
    {
        if (*p < 0x20 || *p == 0x7f)
            return true;
    }
    return false;
}

#if defined(__PROSPERO__) && !defined(WINGS_BACKEND_TEST)

#include <ps5/kernel.h>

#define WB_SYSTEM_AUTHID 0x4801000000000013ULL

typedef struct
{
    const char *uri;
    const char *ex_uri;
    const char *playgo_scenario_id;
    const char *content_id;
    const char *content_name;
    const char *icon_url;
} wb_meta_info_t;

typedef struct
{
    char content_id[48];
    int content_type;
    int content_platform;
} wb_pkg_info_t;

/* 0x2700 bytes, contents unused by us (languages, scenario ids, content ids, ...). */
typedef struct
{
    unsigned char raw[0x2700];
} wb_playgo_info_t;

/* libSceAppInstUtil is loaded at first use, never linked: with it as a link-time dependency the
 * payload loader stalled while starting the backend (the process sat at 1 thread and main() never
 * ran), so the backend could not even open its port. */
int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, uint32_t flags, void *opt,
                             int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);

typedef int (*wb_inst_init_fn)(void);
typedef int (*wb_inst_by_pkg_fn)(wb_meta_info_t *meta, wb_pkg_info_t *pkg, wb_playgo_info_t *playgo);
typedef int (*wb_inst_uninstall_fn)(const char *title_id);

static wb_inst_init_fn p_initialize;
static wb_inst_by_pkg_fn p_install_by_package;
static wb_inst_uninstall_fn p_uninstall;
static bool g_inst_initialized = false;

static int resolve_appinst(void)
{
    if (p_initialize && p_install_by_package && p_uninstall)
        return 0;
    int handle = sceKernelLoadStartModule("/system/common/lib/libSceAppInstUtil.sprx", 0, NULL, 0, NULL, NULL);
    if (handle < 0)
    {
        wb_log("error", "pkg", "load libSceAppInstUtil.sprx: 0x%08x", (unsigned)handle);
        return handle;
    }
    void *a = NULL, *b = NULL, *c = NULL;
    if (sceKernelDlsym(handle, "sceAppInstUtilInitialize", &a) != 0 ||
        sceKernelDlsym(handle, "sceAppInstUtilInstallByPackage", &b) != 0 ||
        sceKernelDlsym(handle, "sceAppInstUtilAppUnInstall", &c) != 0 || !a || !b || !c)
    {
        wb_log("error", "pkg", "libSceAppInstUtil.sprx is missing an installer function");
        return -1;
    }
    p_initialize = (wb_inst_init_fn)a;
    p_install_by_package = (wb_inst_by_pkg_fn)b;
    p_uninstall = (wb_inst_uninstall_fn)c;
    return 0;
}

static int ensure_initialized(void)
{
    if (g_inst_initialized)
        return 0;
    int rc = resolve_appinst();
    if (rc != 0)
        return rc;
    rc = p_initialize();
    wb_log(rc == 0 ? "info" : "error", "pkg", "sceAppInstUtilInitialize: result=0x%08x", (unsigned)rc);
    if (rc == 0)
        g_inst_initialized = true;
    return rc;
}

static int install_by_package(const char *uri, const char *name, const char *icon,
                              char *content_id, size_t content_id_sz)
{
    wb_meta_info_t meta = { uri, "", "", "", name ? name : "", icon ? icon : "" };
    wb_pkg_info_t info;
    memset(&info, 0, sizeof info);
    wb_playgo_info_t *playgo = (wb_playgo_info_t *)calloc(1, sizeof *playgo);
    if (!playgo)
        return -1;
    int rc = p_install_by_package(&meta, &info, playgo);
    free(playgo);
    if (rc == 0 && content_id && content_id_sz > 0)
        snprintf(content_id, content_id_sz, "%.*s", (int)strnlen(info.content_id, sizeof info.content_id),
                 info.content_id);
    return rc;
}

/* Runs fn under the SYSTEM AuthID (needed by the installer), restoring the old one after. */
static int with_system_authid(int (*fn)(void *), void *ctx, char *err, size_t err_sz)
{
    pid_t pid = getpid();
    uint64_t saved = kernel_get_ucred_authid(pid);
    if (saved == 0)
    {
        set_err(err, err_sz, "Cannot read the process AuthID; is kstuff loaded?");
        return -1;
    }
    bool switched = false;
    if (saved != WB_SYSTEM_AUTHID)
    {
        if (kernel_set_ucred_authid(pid, WB_SYSTEM_AUTHID) != 0 ||
            kernel_get_ucred_authid(pid) != WB_SYSTEM_AUTHID)
        {
            set_err(err, err_sz, "Could not switch to the SYSTEM AuthID for the installer");
            return -1;
        }
        switched = true;
    }
    int rc = ensure_initialized();
    if (rc == 0)
        rc = fn(ctx);
    if (switched)
    {
        bool restored = false;
        for (int i = 0; i < 3 && !restored; i++)
            restored = kernel_set_ucred_authid(pid, saved) == 0 && kernel_get_ucred_authid(pid) == saved;
        if (!restored)
            wb_log("error", "pkg", "Could not restore AuthID 0x%016llx", (unsigned long long)saved);
    }
    return rc;
}

typedef struct
{
    const char *path;
    const char *name;
    char *content_id;
    size_t content_id_sz;
} wb_local_ctx_t;

static int local_install_fn(void *p)
{
    wb_local_ctx_t *c = (wb_local_ctx_t *)p;
    int rc = install_by_package(c->path, c->name, "", c->content_id, c->content_id_sz);
    if (rc != 0)
    {
        wb_log("warn", "pkg", "InstallByPackage(path) failed: 0x%08x; retrying as file:// URI", (unsigned)rc);
        char uri[1100];
        snprintf(uri, sizeof uri, "file://%s", c->path);
        rc = install_by_package(uri, c->name, "", c->content_id, c->content_id_sz);
    }
    return rc;
}

static int uninstall_fn(void *p)
{
    return p_uninstall((const char *)p);
}

static int console_uninstall(const char *title_id, char *err, size_t err_sz)
{
    char local[256] = {0};
    int rc = with_system_authid(uninstall_fn, (void *)title_id, local, sizeof local);
    if (rc != 0)
    {
        if (local[0])
            set_err(err, err_sz, local);
        else if (err && err_sz > 0)
            snprintf(err, err_sz, "The PS5 refused to uninstall %s: 0x%08x", title_id, (unsigned)rc);
        return -1;
    }
    return 0;
}

static int console_install_local(const char *installer_path, const char *name,
                                 char *content_id, size_t content_id_sz, char *err, size_t err_sz)
{
    wb_local_ctx_t ctx = { installer_path, name, content_id, content_id_sz };
    char local[256] = {0};
    int rc = with_system_authid(local_install_fn, &ctx, local, sizeof local);
    if (rc != 0 && local[0])
    {
        set_err(err, err_sz, local);
        return -1;
    }
    if (rc != 0)
    {
        if (err && err_sz > 0)
            snprintf(err, err_sz, "The PS5 refused the package: 0x%08x", (unsigned)rc);
        return -1;
    }
    return 0;
}

static int console_handoff_url(const char *url, const char *name, const char *icon,
                               char *content_id, size_t content_id_sz, char *err, size_t err_sz)
{
    int rc = ensure_initialized();
    if (rc == 0)
        rc = install_by_package(url, name, icon, content_id, content_id_sz);
    if (rc != 0)
    {
        if (err && err_sz > 0)
            snprintf(err, err_sz, "PS5 rejected package handoff: 0x%08x", (unsigned)rc);
        return -1;
    }
    return 0;
}

#else /* host build */

#ifdef WINGS_BACKEND_TEST
static wb_pkg_test_hook_t g_test_hook = NULL;
void wb_pkg_set_test_hook(wb_pkg_test_hook_t hook)
{
    g_test_hook = hook;
}
#endif

static int host_call(int kind, const char *target, const char *name,
                     char *content_id, size_t content_id_sz, char *err, size_t err_sz)
{
#ifdef WINGS_BACKEND_TEST
    if (g_test_hook)
    {
        int rc = g_test_hook(kind, target, name, content_id, content_id_sz);
        if (rc != 0)
        {
            if (err && err_sz > 0)
                snprintf(err, err_sz, "The PS5 refused the package: 0x%08x", (unsigned)rc);
            return -1;
        }
        return 0;
    }
#else
    (void)kind; (void)target; (void)name; (void)content_id; (void)content_id_sz;
#endif
    set_err(err, err_sz, "Native PKG install is only available on the PS5");
    return -1;
}

#endif

int wb_pkg_install_local(const char *path, const char *display_name,
                         char *content_id, size_t content_id_sz, char *err, size_t err_sz)
{
    if (content_id && content_id_sz > 0)
        content_id[0] = '\0';
    if (!wb_pkg_path_installable_in_place(path))
    {
        set_err(err, err_sz, "Package must be under /data to install");
        return -1;
    }
    if (access(path, R_OK) != 0)
    {
        set_err(err, err_sz, "Package file not found");
        return -1;
    }
    char installer_path[1100];
    wb_pkg_installer_path(path, installer_path, sizeof installer_path);
    const char *name = (display_name && *display_name && !has_control_chars(display_name)) ? display_name : "";

    pthread_mutex_lock(&g_pkg_lock);
    wb_log("info", "pkg", "Installing %s", installer_path);
#if defined(__PROSPERO__) && !defined(WINGS_BACKEND_TEST)
    int rc = console_install_local(installer_path, name, content_id, content_id_sz, err, err_sz);
#else
    int rc = host_call(0, installer_path, name, content_id, content_id_sz, err, err_sz);
#endif
    pthread_mutex_unlock(&g_pkg_lock);
    if (rc == 0)
        wb_log("info", "pkg", "Install accepted%s%s", (content_id && *content_id) ? ": " : "",
               (content_id && *content_id) ? content_id : "");
    else
        wb_log("warn", "pkg", "Install failed: %s", (err && *err) ? err : "unknown");
    return rc;
}

int wb_pkg_handoff_url(const char *url, const char *display_name, const char *icon_url,
                       char *content_id, size_t content_id_sz, char *err, size_t err_sz)
{
    if (content_id && content_id_sz > 0)
        content_id[0] = '\0';
    char norm_url[2048];
    if (!wb_normalize_download_url(url, norm_url, sizeof norm_url) || has_control_chars(norm_url))
    {
        set_err(err, err_sz, "Package URL must be an absolute http:// or https:// URL");
        return -1;
    }
    char proxy_url[256] = {0};
    const char *effective_url = norm_url;
    if (wb_pkg_proxy_should_wrap(norm_url))
    {
        if (wb_pkg_proxy_register(norm_url, NULL, NULL, NULL, NULL, NULL, NULL,
                                  proxy_url, sizeof proxy_url, err, err_sz) != 0)
        {
            return -1;
        }
        effective_url = proxy_url;
    }
    if (strlen(effective_url) > 1023)
    {
        set_err(err, err_sz, "Package URL is too long for native installer handoff");
        return -1;
    }
    const char *name = (display_name && *display_name) ? display_name : "Package download";
    if (strlen(name) > 255 || has_control_chars(name))
        name = "Package download";
    const char *icon = (icon_url && (strncasecmp(icon_url, "http://", 7) == 0 ||
                                     strncasecmp(icon_url, "https://", 8) == 0) &&
                        strlen(icon_url) < 1024 && !has_control_chars(icon_url))
                           ? icon_url
                           : "";

    pthread_mutex_lock(&g_pkg_lock);
#if defined(__PROSPERO__) && !defined(WINGS_BACKEND_TEST)
    int rc = console_handoff_url(effective_url, name, icon, content_id, content_id_sz, err, err_sz);
#else
    (void)icon;
    int rc = host_call(1, effective_url, name, content_id, content_id_sz, err, err_sz);
#endif
    pthread_mutex_unlock(&g_pkg_lock);
    wb_log(rc == 0 ? "info" : "warn", "pkg", "Native URL handoff %s%s", rc == 0 ? "accepted" : "failed: ",
           rc == 0 ? "" : ((err && *err) ? err : "unknown"));
    return rc;
}

int wb_pkg_uninstall(const char *title_id, char *err, size_t err_sz)
{
    if (!title_id || strlen(title_id) != 9)
    {
        set_err(err, err_sz, "Invalid title ID");
        return -1;
    }
    for (int i = 0; i < 9; i++)
    {
        char c = title_id[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
        {
            set_err(err, err_sz, "Invalid title ID");
            return -1;
        }
    }
    pthread_mutex_lock(&g_pkg_lock);
    wb_log("info", "pkg", "Uninstalling %s", title_id);
#if defined(__PROSPERO__) && !defined(WINGS_BACKEND_TEST)
    int rc = console_uninstall(title_id, err, err_sz);
#else
    int rc = host_call(2, title_id, "", NULL, 0, err, err_sz);
#endif
    pthread_mutex_unlock(&g_pkg_lock);
    wb_log(rc == 0 ? "info" : "warn", "pkg", "Uninstall %s %s%s", title_id, rc == 0 ? "done" : "failed: ",
           rc == 0 ? "" : ((err && *err) ? err : "unknown"));
    return rc;
}
