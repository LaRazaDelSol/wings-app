// Wings TV app - start-up decision for the bundled backend: launch, keep, or replace an older one.
// SPDX-License-Identifier: GPL-3.0-or-later

#include "orbit/native_backend.hpp"

#include <gtest/gtest.h>

namespace orbit
{
namespace
{

TEST(NativeBackend, NothingAnsweringLaunches)
{
    EXPECT_EQ(decide_backend_action(decode_backend_health(0, ""), "abc"), BackendAction::launch);
    EXPECT_EQ(decide_backend_action(decode_backend_health(404, "{}"), "abc"), BackendAction::launch);
}

TEST(NativeBackend, SameBuildIsKept)
{
    const BackendHealth h = decode_backend_health(200, R"({"status":"running","backend":"wings","build":"abc"})");
    EXPECT_TRUE(h.answered);
    EXPECT_EQ(h.backend, "wings");
    EXPECT_EQ(h.build, "abc");
    EXPECT_EQ(decide_backend_action(h, "abc"), BackendAction::keep);
}

TEST(NativeBackend, OlderWingsBackendIsReplaced)
{
    // A build that predates the stamp reports no "build" at all: still ours, still replaced.
    EXPECT_EQ(decide_backend_action(decode_backend_health(200, R"({"backend":"wings","version":"1.0.0"})"), "abc"),
              BackendAction::replace);
    EXPECT_EQ(decide_backend_action(decode_backend_health(200, R"({"backend":"wings","build":"old"})"), "abc"),
              BackendAction::replace);
}

TEST(NativeBackend, PegasusOrUnknownIsNeverReplaced)
{
    EXPECT_EQ(decide_backend_action(decode_backend_health(200, R"({"status":"running","version":"1.11.0"})"), "abc"),
              BackendAction::keep);
    EXPECT_EQ(decide_backend_action(decode_backend_health(200, "not json"), "abc"), BackendAction::keep);
}

TEST(NativeBackend, UnknownBundledBuildNeverReplaces)
{
    EXPECT_EQ(decide_backend_action(decode_backend_health(200, R"({"backend":"wings","build":"old"})"), ""),
              BackendAction::keep);
}

TEST(NativeBackend, ActionNames)
{
    EXPECT_STREQ(backend_action_name(BackendAction::keep), "keep");
    EXPECT_STREQ(backend_action_name(BackendAction::replace), "replace");
    EXPECT_STREQ(backend_action_name(BackendAction::launch), "launch");
}

} // namespace
} // namespace orbit

TEST(NativeBackend, SupervisionIsPublishedAndTheStartRequestIsTakenOnce)
{
    orbit::publish_backend_supervision(orbit::BackendPhase::failed, "loader refused");
    const orbit::BackendSupervision sup = orbit::backend_supervision();
    EXPECT_EQ(sup.phase, orbit::BackendPhase::failed);
    EXPECT_EQ(sup.detail, "loader refused");
    EXPECT_FALSE(orbit::take_backend_start_request());
    orbit::request_backend_start();
    EXPECT_TRUE(orbit::take_backend_start_request());
    EXPECT_FALSE(orbit::take_backend_start_request());
    orbit::publish_backend_supervision(orbit::BackendPhase::checking, std::string());
}
