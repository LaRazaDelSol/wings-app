// Wings TV app - what to do about the backend on 127.0.0.1:6970 at start-up (the bundled wings-backend.elf).
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Pure decision logic (no I/O): main.cpp's NativeBackendLauncher probes /api/health, reads the bundled
// assets/backend/build.txt and asks decide_backend_action() whether to leave the answering backend alone,
// replace it (an older wings-backend left running by a previous Wings), or launch the bundled one.
#pragma once

#include <cstdint>
#include <string>

namespace orbit
{

struct BackendHealth
{
    bool answered = false; // GET /api/health returned 200
    std::string backend;   // "wings" for our backend; empty for Pegasus DL or anything else
    std::string build;     // our backend's source stamp; empty when not reported
};

enum class BackendAction
{
    keep,    // something answers and it is not ours to replace (same build, or not a Wings backend)
    replace, // an older wings-backend answers: shut it down, then launch the bundled one
    launch   // nothing answers: launch the bundled one
};

BackendHealth decode_backend_health(int status, const std::string &body);

// bundled_build: the stamp next to the bundled ELF (empty when unknown: then never replace).
BackendAction decide_backend_action(const BackendHealth &health, const std::string &bundled_build);

const char *backend_action_name(BackendAction action);

// Set once at start-up when the package carries wings-backend.elf. While true, the old
// "load Pegasus DL" offer never runs (it would race our backend for port 6970).
void set_native_backend_bundled(bool bundled);
bool native_backend_bundled();

// What the backend supervisor (main.cpp) is doing, for the waiting card.
enum class BackendPhase : std::uint8_t
{
    checking, // looking at the port
    starting, // sent to the loader, waiting for it to answer
    online,
    failed, // gave up after its attempts; the button tries again
};
struct BackendSupervision
{
    BackendPhase phase = BackendPhase::checking;
    std::string detail; // why it failed (empty otherwise)
};
// Thread-safe: written by the supervisor thread, read by the UI.
void publish_backend_supervision(BackendPhase phase, const std::string &detail);
BackendSupervision backend_supervision();
// The button on the waiting card: ask the supervisor to start it now (resets its attempt count).
void request_backend_start();
bool take_backend_start_request();

} // namespace orbit
