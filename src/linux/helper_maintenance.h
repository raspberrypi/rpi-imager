// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// Qt-free unmount/eject for the Linux privileged helper and embedded backend.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace rpi_imager::linux_maint {

// Why the disk holding this block device must be neither written nor
// unmounted -- it holds a system mount, swap, or an LVM, LUKS or RAID
// member -- or empty if it may be.
std::string systemDiskReason(const std::string& block_device);

// The first system mount point in /proc/self/mountinfo text that is on one of
// devs, or empty. rdev_of maps a mount source to its device number, for
// filesystems such as btrfs whose maj:min field is not the disk's.
std::string systemMountOn(const std::string& mountinfo, const std::vector<dev_t>& devs,
                          const std::function<dev_t(const std::string&)>& rdev_of);

enum class Result {
    Success,
    InvalidDrive,
    AccessDenied,
    Busy,
    Error,
};

std::int32_t lastKernelErrno();
const std::string& lastDetail();

Result unmountDisk(const std::string& device_path);
Result ejectDisk(const std::string& device_path);

} // namespace rpi_imager::linux_maint
