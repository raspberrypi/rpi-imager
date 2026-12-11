/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 */
#ifndef RPI_IMAGER_LINUX_ZRAM_BACKING_H
#define RPI_IMAGER_LINUX_ZRAM_BACKING_H

#include <dirent.h>
#include <fstream>
#include <string>
#include <vector>

namespace rpi_imager::linux_zram {

// Devices zram writes swapped-out pages to, such as the loop device
// Raspberry Pi OS's rpi-swap sets up. They are neither mounted nor in
// /proc/swaps, and writing to one corrupts memory the system will read back.
inline std::vector<std::string> backingDevices(const std::string& sys_block = "/sys/block") {
    std::vector<std::string> found;
    DIR* dir = ::opendir(sys_block.c_str());
    if (!dir) {
        return found;
    }
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name.rfind("zram", 0) != 0) {
            continue;
        }
        std::ifstream in(sys_block + "/" + name + "/backing_dev");
        std::string device;
        if (std::getline(in, device) && device.rfind("/dev/", 0) == 0) {
            found.push_back(device);
        }
    }
    ::closedir(dir);
    return found;
}

} // namespace rpi_imager::linux_zram

#endif
