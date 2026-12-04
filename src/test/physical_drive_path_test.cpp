// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// The Windows helper's path check, which has no Windows in it and so is
// tested everywhere.

#include <catch2/catch_test_macros.hpp>

#include "windows/physical_drive_path.h"

using rpi_imager::win_maint::strictPhysicalDriveNumber;

TEST_CASE("Only \\\\.\\PhysicalDriveN names a drive", "[privileged][windows][security]")
{
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive0") == 0);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive12") == 12);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PHYSICALDRIVE3") == 3);
    CHECK(strictPhysicalDriveNumber("\\\\.\\physicaldrive7") == 7);

    // Win32 would resolve these to a file or volume.
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive1\\..\\C:\\Windows\\win.ini") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive1\\..\\C:") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive1\\") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive1:stream") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive1 ") == -1);

    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive-1") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\PhysicalDrive99999") == -1);
    CHECK(strictPhysicalDriveNumber("//./PhysicalDrive1") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\?\\PhysicalDrive1") == -1);
    CHECK(strictPhysicalDriveNumber("\\\\.\\C:") == -1);
    CHECK(strictPhysicalDriveNumber("") == -1);
}
