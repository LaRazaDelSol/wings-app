/* Wings native backend - native PS5 package install (sceAppInstUtil).
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Two entry points, both serialized on one lock (AppInstUtil is not re-entrant):
 *   wb_pkg_install_local  - install a .pkg already on disk (Files "Install", Wings' fast
 *                           .fpkg -> .pkg route). Runs under the SYSTEM AuthID window.
 *   wb_pkg_handoff_url    - hand an http(s) .pkg URL to the PS5's own Downloads.
 * On the host test build both go through a test hook (or fail with "PS5 only").
 */
#ifndef WINGS_BACKEND_PKG_INSTALL_H
#define WINGS_BACKEND_PKG_INSTALL_H

#include <stdbool.h>
#include <stddef.h>

/* Staging folder for packages outside /data (USB, ext): <data dir>/pkg-stage. */
void wb_pkg_stage_dir(char *out, size_t out_sz);

/* True when the installer can read this path in place (/data/... or /user/data/...). */
bool wb_pkg_path_installable_in_place(const char *path);

/* Map /data/x -> /user/data/x (the path form AppInstUtil wants); others unchanged. */
void wb_pkg_installer_path(const char *path, char *out, size_t out_sz);

/* 0 = accepted by the PS5 (content_id filled when known); otherwise -1 and err set. */
int wb_pkg_install_local(const char *path, const char *display_name,
                         char *content_id, size_t content_id_sz, char *err, size_t err_sz);

int wb_pkg_handoff_url(const char *url, const char *display_name, const char *icon_url,
                       char *content_id, size_t content_id_sz, char *err, size_t err_sz);

/* Uninstall an installed title (sceAppInstUtilAppUnInstall under the SYSTEM AuthID). */
int wb_pkg_uninstall(const char *title_id, char *err, size_t err_sz);

/* True for an http(s) URL whose path (before ?/#) ends in ".pkg" (not .fpkg/.ffpkg). */
bool wb_pkg_url_is_native_pkg(const char *url);

#ifdef WINGS_BACKEND_TEST
/* Host tests: replace the console call. kind 0 = local install, 1 = URL handoff, 2 = uninstall. */
typedef int (*wb_pkg_test_hook_t)(int kind, const char *target, const char *display_name,
                                  char *content_id, size_t content_id_sz);
void wb_pkg_set_test_hook(wb_pkg_test_hook_t hook);
/* Host tests: one extra path prefix treated like /data (installable in place). */
void wb_pkg_set_test_prefix(const char *prefix);
#endif

#endif
