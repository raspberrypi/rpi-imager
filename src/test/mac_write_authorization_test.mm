// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// The user's consent is per connection and per disk, and does not outlast
// the write it was given for.

#include <catch2/catch_test_macros.hpp>

#include "write_authorization.h"

using namespace rpi_imager::writer;
using Clock = WriteGrants::Clock;

TEST_CASE("A grant covers one connection and one disk", "[privileged][macos][security]")
{
    WriteGrants grants;
    int a = 0, b = 0;
    const auto t0 = Clock::now();

    CHECK_FALSE(grants.live(&a, "disk4", t0, false));
    grants.grant(&a, "disk4", t0);
    CHECK(grants.live(&a, "disk4", t0, false));
    CHECK_FALSE(grants.live(&a, "disk5", t0, false));
    CHECK_FALSE(grants.live(&b, "disk4", t0, false));

    grants.forget(&a);
    CHECK_FALSE(grants.live(&a, "disk4", t0, false));
}

TEST_CASE("A grant lapses when the disk has been idle", "[privileged][macos][security]")
{
    WriteGrants grants;
    int a = 0;
    const auto t0 = Clock::now();
    const auto late = kGrantIdle + std::chrono::seconds(1);

    SECTION("left alone") {
        grants.grant(&a, "disk4", t0);
        CHECK_FALSE(grants.live(&a, "disk4", t0 + late, false));
        // Gone for good, not until the clock is asked again.
        CHECK_FALSE(grants.live(&a, "disk4", t0, false));
    }
    SECTION("an open session keeps it, however long the write") {
        grants.grant(&a, "disk4", t0);
        const auto hour = t0 + std::chrono::hours(1);
        CHECK(grants.live(&a, "disk4", hour, true));
        CHECK(grants.live(&a, "disk4", hour + kGrantIdle, false));
        CHECK_FALSE(grants.live(&a, "disk4", hour + kGrantIdle + late, false));
    }
    SECTION("each step restarts the idle period") {
        grants.grant(&a, "disk4", t0);
        grants.touch(&a, "disk4", t0 + kGrantIdle);
        CHECK(grants.live(&a, "disk4", t0 + kGrantIdle + kGrantIdle, false));
    }
    SECTION("touching grants nothing") {
        grants.touch(&a, "disk4", t0);
        CHECK_FALSE(grants.live(&a, "disk4", t0, false));
    }
}

TEST_CASE("A finished write gives its grant back", "[privileged][macos][security]")
{
    WriteGrants grants;
    int a = 0;
    const auto t0 = Clock::now();
    grants.grant(&a, "disk4", t0);
    grants.grant(&a, "disk5", t0);

    grants.revoke(&a, "disk4");
    CHECK_FALSE(grants.live(&a, "disk4", t0, false));
    // Not even an open session revives it.
    CHECK_FALSE(grants.live(&a, "disk4", t0, true));
    CHECK(grants.live(&a, "disk5", t0, false));
}
