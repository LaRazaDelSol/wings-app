/* Wings native backend - entry point.
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "backend.h"
#include "catalog.h"
#include "config.h"
#include "debrid.h"
#include "files.h"
#include "browser.h"
#include "pkg_proxy.h"
#include "queue.h"
#include "resolver.h"
#include "router.h"
#include "server.h"

#include <curl/curl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <ps5/klog.h>
#include <sys/thr.h>
/* Start-up steps go to the console log: the in-memory log is unreadable until the port answers. */
#define WB_TRACE(...) klog_printf("[wings-backend] " __VA_ARGS__)
#else
#define WB_TRACE(...) ((void)0)
#endif

static void on_stop_signal(int sig)
{
    (void)sig;
    wb_server_request_stop();
}

/* On the console a payload that returns from main() can hang in exit and never die (seen: a
 * replaced backend stayed as a 1-thread process for hours, still holding :6970 with a full backlog,
 * so no later copy could bind). So: the listening socket is closed first, cleanup is bounded by a
 * watchdog, and the process leaves with _exit(), skipping atexit and library destructors. */
static void *exit_watchdog(void *arg)
{
    (void)arg;
    sleep(5);
    _exit(0);
    return NULL;
}

static void leave(int code)
{
    fflush(stdout);
    fflush(stderr);
    _exit(code);
}

int main(void)
{
#ifdef __PROSPERO__
    thr_set_name(-1, WINGS_BACKEND_NAME);
#endif
    WB_TRACE("start build %s\n", WINGS_BACKEND_BUILD);
    const char *env_dir = getenv("WINGS_BACKEND_DATA_DIR");
    if (env_dir && *env_dir)
        wb_set_data_dir(env_dir);

    signal(SIGTERM, on_stop_signal);
    signal(SIGINT, on_stop_signal);
    signal(SIGPIPE, SIG_IGN);

    uint16_t port = (uint16_t)WINGS_BACKEND_PORT;
    const char *env_port = getenv("WINGS_BACKEND_PORT");
    if (env_port && *env_port)
    {
        int p = atoi(env_port);
        if (p > 0 && p <= 65535)
            port = (uint16_t)p;
    }

    /* Settings first (cheap, disk only): they decide loopback-only vs all interfaces. */
    bool bind_any = false;
    WB_TRACE("reading settings\n");
    if (wb_config_init() == 0)
    {
        wb_settings_snapshot_t snap;
        wb_config_snapshot(&snap);
        bind_any = snap.lan_access;
        wb_config_shutdown();
    }
    WB_TRACE("opening port %u (all interfaces: %d)\n", (unsigned)port, bind_any ? 1 : 0);
    int fd = wb_server_open(port, bind_any);
    WB_TRACE("open result %d\n", fd);
    if (fd == WB_SERVER_IN_USE)
    {
        printf("%s: port %u is in use; exiting\n", WINGS_BACKEND_NAME, (unsigned)port);
        leave(0); /* already running */
    }
    if (fd < 0)
    {
        fprintf(stderr, "%s: cannot listen on port %u.\n", WINGS_BACKEND_NAME, (unsigned)port);
        leave(1);
    }

    wb_log_init();
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != 0)
    {
        fprintf(stderr, "%s: curl_global_init failed.\n", WINGS_BACKEND_NAME);
        close(fd);
        wb_log_shutdown();
        leave(1);
    }

    WB_TRACE("listening; starting modules\n");
    if (wb_config_init() != 0 || wb_catalog_init() != 0 || wb_debrid_init() != 0 ||
        wb_resolver_init() != 0 || wb_pkg_proxy_init() != 0 || wb_queue_init() != 0 || wb_files_init() != 0)
    {
        fprintf(stderr, "%s: module initialization failed.\n", WINGS_BACKEND_NAME);
        wb_files_shutdown();
        wb_queue_shutdown();
        wb_resolver_shutdown();
        wb_debrid_shutdown();
        wb_catalog_shutdown();
        wb_config_shutdown();
        curl_global_cleanup();
        close(fd);
        wb_log_shutdown();
        leave(1);
    }

    wb_pkg_proxy_set_port(wb_server_port(fd));
    wb_browser_set_port(wb_server_port(fd));
    wb_log("info", "main", "started %s v%s on 127.0.0.1:%u",
           WINGS_BACKEND_NAME, WINGS_BACKEND_VERSION, (unsigned)wb_server_port(fd));
    printf("%s %s | port %u\n", WINGS_BACKEND_NAME, WINGS_BACKEND_VERSION,
           (unsigned)wb_server_port(fd));

    WB_TRACE("ready on port %u\n", (unsigned)wb_server_port(fd));
    wb_server_run(fd, wb_router_handle);
    WB_TRACE("stopping\n");

    /* The port first: a replacement can bind at once, whatever happens below. */
    close(fd);
    pthread_t wd;
    if (pthread_create(&wd, NULL, exit_watchdog, NULL) == 0)
        pthread_detach(wd);
    wb_files_shutdown();
    wb_queue_shutdown();
    wb_pkg_proxy_shutdown();
    wb_resolver_shutdown();
    wb_debrid_shutdown();
    wb_catalog_shutdown();
    wb_config_shutdown();
    wb_log_shutdown();
    leave(0);
    return 0;
}
