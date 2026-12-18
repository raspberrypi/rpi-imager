// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#pragma once

#include <QString>

namespace rpi_imager {

// What the user is told when the first privileged call of a write or an
// erase fails. Empty for a failure with nothing more specific to say.
QString helperFailureText(int code, const QString &detail);

} // namespace rpi_imager
