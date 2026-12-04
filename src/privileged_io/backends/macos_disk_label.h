// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#pragma once

#include <string>

namespace rpi_imager::privileged::backends {

// A device describes itself, and what it says goes into a system prompt:
// printable ASCII only, single-spaced, and no longer than a name needs.
inline std::string tidyDeviceText(const std::string& text) {
    std::string out;
    for (const unsigned char c : text) {
        const bool printable = c > 0x20 && c < 0x7f && c != '"';
        if (printable) {
            out += static_cast<char>(c);
        } else if (!out.empty() && out.back() != ' ') {
            out += ' ';
        }
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out.substr(0, 48);
}

// How the authentication prompt names a disk: `"Kingston DataTraveler 3.0"
// (62 GB, disk4)`. The BSD name is always there, whatever the device claims.
inline std::string diskLabel(const std::string& vendor, const std::string& model,
                             const std::string& size, const std::string& bsd_name) {
    std::string name = tidyDeviceText(vendor);
    const std::string m = tidyDeviceText(model);
    if (!m.empty()) {
        name += name.empty() ? m : " " + m;
    }
    const std::string where = size.empty() ? bsd_name : size + ", " + bsd_name;
    return name.empty() ? bsd_name + (size.empty() ? "" : " (" + size + ")")
                        : "\"" + name + "\" (" + where + ")";
}

} // namespace rpi_imager::privileged::backends
