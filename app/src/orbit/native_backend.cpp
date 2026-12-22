// Wings TV app - start-up decision for the bundled backend (see native_backend.hpp).
// SPDX-License-Identifier: GPL-3.0-or-later

#include "orbit/native_backend.hpp"

#include <atomic>
#include <mutex>

#include "orbit/json.hpp"

namespace orbit
{

namespace
{
bool g_bundled = false; // written once on the main thread before the UI starts
} // namespace

void set_native_backend_bundled(bool bundled)
{
    g_bundled = bundled;
}

bool native_backend_bundled()
{
    return g_bundled;
}

namespace
{
std::mutex g_sup_lock;
BackendSupervision g_sup;
std::atomic<bool> g_start_request{false};
} // namespace

void publish_backend_supervision(BackendPhase phase, const std::string &detail)
{
    std::lock_guard<std::mutex> hold(g_sup_lock);
    g_sup.phase = phase;
    g_sup.detail = detail;
}

BackendSupervision backend_supervision()
{
    std::lock_guard<std::mutex> hold(g_sup_lock);
    return g_sup;
}

void request_backend_start()
{
    g_start_request.store(true);
}

bool take_backend_start_request()
{
    return g_start_request.exchange(false);
}

BackendHealth decode_backend_health(int status, const std::string &body)
{
    BackendHealth h;
    h.answered = status == 200;
    if (!h.answered)
        return h;
    json::Value root;
    if (json::parse(body, &root) && root.is_object())
    {
        h.backend = root.text("backend");
        h.build = root.text("build");
    }
    return h;
}

BackendAction decide_backend_action(const BackendHealth &health, const std::string &bundled_build)
{
    if (!health.answered)
        return BackendAction::launch;
    // Only ever replace our own backend; Pegasus DL (or anything else) the player started stays.
    if (health.backend != "wings" || bundled_build.empty())
        return BackendAction::keep;
    return health.build == bundled_build ? BackendAction::keep : BackendAction::replace;
}

const char *backend_action_name(BackendAction action)
{
    switch (action)
    {
    case BackendAction::keep:
        return "keep";
    case BackendAction::replace:
        return "replace";
    case BackendAction::launch:
        return "launch";
    }
    return "keep";
}

} // namespace orbit
