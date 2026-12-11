// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// Linux privileged-helper service entry point. Qt-free (§8a). Mirrors the
// Windows helper: Unix-domain socket control plane + memfd bulk plane.

#pragma once

#include <string>

namespace rpi_imager::writer {

int RpiImagerWriterServiceMainLinux(int argc, char** argv);

// Serves requests on a connection whose client is already authenticated,
// until it closes. The tests drive the helper through one end of a socketpair.
void ServeClientLinux(int client_fd);

// Empty unless someone besides root and the invoking user could have
// replaced the file pkexec ran.
std::string elevatedFileFault();

// Whether path is one the client makes: kLinuxSocketPrefix and lowercase hex.
bool isClientSocketPath(const std::string& path);

// The session token read from fd, or empty if none arrives within timeout_ms.
std::string readSessionToken(int fd, int timeout_ms);

// Whether the peer on fd sends token as its first bytes within timeout_ms.
bool clientPresentsToken(int fd, const std::string& token, int timeout_ms);

} // namespace rpi_imager::writer
