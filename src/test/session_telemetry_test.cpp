// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// What the helper records about a session, as the client reads it back.

#include <catch2/catch_test_macros.hpp>

#include "session_telemetry.h"
#include "privileged_io/helper_session_stats.h"

#include <chrono>

namespace proto = rpi_imager::privileged::proto;
using rpi_imager::privileged::helperSessionStatsFromProto;
using rpi_imager::writer::SessionTelemetry;

namespace {

proto::SessionStats statsOf(const SessionTelemetry& telemetry) {
    proto::SessionStats stats;
    telemetry.fillSessionStats(stats, 0, std::chrono::steady_clock::now(), true, nullptr);
    return stats;
}

}  // namespace

TEST_CASE("The device open reaches the client with its breakdown", "[session-telemetry]") {
    SessionTelemetry telemetry;
    telemetry.recordOpenDevice(std::chrono::milliseconds(42), "open_ms=1,hold_ms=41");

    const auto hss = helperSessionStatsFromProto(statsOf(telemetry));

    CHECK(hss.open_device_us == 42000);
    CHECK(hss.open_device_detail == "open_ms=1,hold_ms=41");
}

TEST_CASE("A quick device open is still reported", "[session-telemetry]") {
    SessionTelemetry telemetry;
    telemetry.recordOpenDevice(std::chrono::microseconds(100), "volumes=0");

    const auto hss = helperSessionStatsFromProto(statsOf(telemetry));

    CHECK(hss.open_device_us == 0);
    CHECK(hss.open_device_detail == "volumes=0");
}

TEST_CASE("A session that never opened a device reports no open", "[session-telemetry]") {
    const auto hss = helperSessionStatsFromProto(statsOf(SessionTelemetry{}));

    CHECK(hss.open_device_us == 0);
    CHECK(hss.open_device_detail.empty());
}
