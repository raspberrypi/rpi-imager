// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// Qt-free helper audit log (§7). Linux analogue of macOS helper.log.

#pragma once

#include <string>

namespace rpi_imager::writer {

// Root-owned, so nobody else can put a link where the helper writes.
inline constexpr const char* kHelperLogDir = "/run/rpi-imager";
inline constexpr const char* kHelperLogName = "helper.log";

void helperLog(const char* msg);
inline void helperLog(const std::string& msg) { helperLog(msg.c_str()); }

// Opens dir/helper.log for appending, or returns -1 unless dir and file are
// this user's, not links, and dir is writable by nobody else.
int openHelperLog(const char* dir);

// Control characters and backslashes as \xNN, so a value cannot start a line.
std::string escapeForLog(const std::string& s);

} // namespace rpi_imager::writer
