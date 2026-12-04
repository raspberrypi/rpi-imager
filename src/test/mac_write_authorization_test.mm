// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// The user's consent is per connection and per disk, and does not outlast
// the write it was given for.

#include <catch2/catch_test_macros.hpp>

#include "write_authorization.h"
#include "privileged_io/backends/macos_disk_label.h"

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

TEST_CASE("The prompt names the disk as its owner knows it", "[privileged][macos][security]")
{
    using rpi_imager::privileged::backends::diskLabel;
    CHECK(diskLabel("Kingston", "DataTraveler 3.0", "62 GB", "disk4")
          == "\"Kingston DataTraveler 3.0\" (62 GB, disk4)");
    CHECK(diskLabel("", "SD Card Reader", "32 GB", "disk5") == "\"SD Card Reader\" (32 GB, disk5)");
    CHECK(diskLabel("Apple  ", "  Disk Image ", "", "disk12") == "\"Apple Disk Image\" (disk12)");
    CHECK(diskLabel("", "", "16 GB", "disk7") == "disk7 (16 GB)");
    CHECK(diskLabel("", "", "", "disk7") == "disk7");

    // What a device says about itself cannot reword the prompt.
    const std::string forged =
        diskLabel("Safe\" (1 GB, disk9)\n", "to erase your backup \x01\xff", "62 GB", "disk4");
    CHECK(forged == "\"Safe (1 GB, disk9) to erase your backup\" (62 GB, disk4)");
    const std::string longName = diskLabel(std::string(300, 'A'), "", "1 GB", "disk4");
    CHECK(longName == "\"" + std::string(48, 'A') + "\" (1 GB, disk4)");
}
