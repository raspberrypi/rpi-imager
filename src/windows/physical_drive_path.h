// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#pragma once

#include <cctype>
#include <string>

namespace rpi_imager::win_maint {

// N for exactly \\.\PhysicalDriveN, else -1. Win32 resolves ".." in a \\.\
// path, so a prefix match would pass \\.\PhysicalDrive0\..\C:\file and the
// helper would open that file as an administrator.
inline int strictPhysicalDriveNumber(const std::string& path) {
    static constexpr char kPrefix[] = "\\\\.\\physicaldrive";
    constexpr std::size_t n = sizeof(kPrefix) - 1;
    if (path.size() <= n || path.size() > n + 4) {
        return -1;
    }
    for (std::size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(path[i])) != kPrefix[i]) {
            return -1;
        }
    }
    int number = 0;
    for (std::size_t i = n; i < path.size(); ++i) {
        if (path[i] < '0' || path[i] > '9') {
            return -1;
        }
        number = number * 10 + (path[i] - '0');
    }
    return number;
}

} // namespace rpi_imager::win_maint
