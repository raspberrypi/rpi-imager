// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#include "helper_maintenance.h"
#include "zram_backing.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <mntent.h>
#include <sstream>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <vector>

namespace rpi_imager::linux_maint {

namespace {

thread_local std::int32_t g_last_errno = 0;
thread_local std::string g_last_detail;

void setError(int err, const std::string& detail) {
    g_last_errno = err;
    g_last_detail = detail;
}

Result unmountImpl(const std::string& device) {
    struct stat stats {};
    if (::stat(device.c_str(), &stats) != 0) {
        setError(errno, "stat failed: " + device);
        return Result::InvalidDrive;
    }
    if (S_ISDIR(stats.st_mode)) {
        setError(0, "path is a directory, not a device: " + device);
        return Result::InvalidDrive;
    }

    std::vector<std::string> mountDirs;
    FILE* procMounts = ::setmntent("/proc/mounts", "r");
    if (!procMounts) {
        setError(errno, "could not read /proc/mounts");
        return Result::Error;
    }

    struct mntent data {};
    char mntBuf[4096 + 1024];
    while (struct mntent* mnt = ::getmntent_r(procMounts, &data, mntBuf, sizeof(mntBuf))) {
        const char* devicePath = device.c_str();
        const std::size_t devicePathLen = device.size();
        if (std::strncmp(mnt->mnt_fsname, devicePath, devicePathLen) != 0) {
            continue;
        }
        const char nextChar = mnt->mnt_fsname[devicePathLen];
        if (nextChar == '\0' ||
            (nextChar >= '0' && nextChar <= '9') ||
            (nextChar == 'p' && mnt->mnt_fsname[devicePathLen + 1] >= '0' &&
             mnt->mnt_fsname[devicePathLen + 1] <= '9')) {
            mountDirs.emplace_back(mnt->mnt_dir);
        }
    }
    ::endmntent(procMounts);

    if (mountDirs.empty()) {
        return Result::Success;
    }

    std::size_t unmountCount = 0;
    for (const std::string& mountDir : mountDirs) {
        const char* mountPath = mountDir.c_str();
        bool unmounted = false;
        if (::umount(mountPath) == 0 ||
            ::umount2(mountPath, MNT_EXPIRE) == 0 ||
            ::umount2(mountPath, MNT_DETACH) == 0 ||
            ::umount2(mountPath, MNT_FORCE) == 0) {
            unmounted = true;
        }
        if (unmounted) {
            ++unmountCount;
        } else {
            setError(errno, std::string("failed to unmount ") + mountPath);
        }
    }

    if (unmountCount == mountDirs.size()) {
        return Result::Success;
    }
    if (unmountCount == 0) {
        return Result::Busy;
    }
    return Result::Busy;
}

bool isSystemMountPoint(const std::string& m) {
    if (m == "/") {
        return true;
    }
    static const char* const kRoots[] = {"/boot", "/efi", "/usr", "/var", "/home",
                                         "/etc", "/opt", "/srv", "/root", "/nix"};
    for (const char* r : kRoots) {
        const std::size_t n = std::strlen(r);
        if (m.compare(0, n, r) == 0 && (m.size() == n || m[n] == '/')) {
            return true;
        }
    }
    return false;
}

std::string firstLine(const std::string& path) {
    std::ifstream f(path);
    std::string line;
    std::getline(f, line);
    return line;
}

dev_t parseMajMin(const std::string& s) {
    unsigned ma = 0, mi = 0;
    char colon = 0;
    std::istringstream is(s);
    if (is >> ma >> colon >> mi && colon == ':') {
        return makedev(ma, mi);
    }
    return 0;
}

dev_t blockRdev(const std::string& path) {
    struct stat st {};
    if (path.compare(0, 5, "/dev/") != 0 || ::stat(path.c_str(), &st) != 0
        || !S_ISBLK(st.st_mode)) {
        return 0;
    }
    return st.st_rdev;
}

// The kernel writes space, tab, newline and backslash as \ooo.
std::string unescapeOctal(const std::string& s) {
    auto octal = [](char c) { return c >= '0' && c <= '7'; };
    std::string out;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 3 < s.size() && octal(s[i + 1]) && octal(s[i + 2])
            && octal(s[i + 3])) {
            out += static_cast<char>((s[i + 1] - '0') * 64 + (s[i + 2] - '0') * 8 + (s[i + 3] - '0'));
            i += 3;
        } else {
            out += s[i];
        }
    }
    return out;
}

bool contains(const std::vector<dev_t>& devs, dev_t d) {
    return d != 0 && std::find(devs.begin(), devs.end(), d) != devs.end();
}

std::string firstEntry(const std::string& dir) {
    std::string name;
    if (DIR* d = ::opendir(dir.c_str())) {
        while (const dirent* e = ::readdir(d)) {
            if (e->d_name[0] != '.') {
                name = e->d_name;
                break;
            }
        }
        ::closedir(d);
    }
    return name;
}

} // namespace

std::string systemMountOn(const std::string& mountinfo, const std::vector<dev_t>& devs,
                          const std::function<dev_t(const std::string&)>& rdev_of) {
    std::istringstream lines(mountinfo);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream is(line);
        std::vector<std::string> f;
        for (std::string w; is >> w;) {
            f.push_back(w);
        }
        const auto sep = std::find(f.begin() + std::min<std::size_t>(f.size(), 6), f.end(), "-");
        if (f.size() < 5 || sep == f.end() || sep + 2 >= f.end()) {
            continue;
        }
        const bool on = contains(devs, parseMajMin(f[2]))
                        || contains(devs, rdev_of(unescapeOctal(*(sep + 2))));
        const std::string mount_point = unescapeOctal(f[4]);
        if (on && isSystemMountPoint(mount_point)) {
            return mount_point;
        }
    }
    return {};
}

std::string systemDiskReason(const std::string& block_device) {
    struct stat st {};
    if (::stat(block_device.c_str(), &st) != 0 || !S_ISBLK(st.st_mode)) {
        return "not a block device";
    }
    char sys[64];
    std::snprintf(sys, sizeof(sys), "/sys/dev/block/%u:%u", major(st.st_rdev), minor(st.st_rdev));
    char real[PATH_MAX];
    if (!::realpath(sys, real)) {
        return "no sysfs entry";
    }
    std::string disk(real);
    if (::access((disk + "/partition").c_str(), F_OK) == 0) {
        disk.erase(disk.rfind('/'));
    }

    // The whole disk and every partition on it.
    std::vector<std::string> nodes{disk};
    if (DIR* d = ::opendir(disk.c_str())) {
        while (const dirent* e = ::readdir(d)) {
            const std::string sub = disk + "/" + e->d_name;
            if (e->d_name[0] != '.' && ::access((sub + "/partition").c_str(), F_OK) == 0) {
                nodes.push_back(sub);
            }
        }
        ::closedir(d);
    }
    std::vector<dev_t> devs;
    for (const std::string& n : nodes) {
        if (const dev_t d = parseMajMin(firstLine(n + "/dev"))) {
            devs.push_back(d);
        }
        const std::string holder = firstEntry(n + "/holders");
        if (!holder.empty()) {
            return "in use by " + holder;
        }
    }

    std::ifstream swaps("/proc/swaps");
    std::string line;
    std::getline(swaps, line);
    while (std::getline(swaps, line)) {
        std::istringstream is(line);
        std::string name;
        if (is >> name && contains(devs, blockRdev(unescapeOctal(name)))) {
            return "used as swap";
        }
    }

    for (const std::string& backing : linux_zram::backingDevices()) {
        if (contains(devs, blockRdev(backing))) {
            return "backs zram swap";
        }
    }

    std::ifstream mountinfo("/proc/self/mountinfo");
    std::stringstream text;
    text << mountinfo.rdbuf();
    const std::string mount_point = systemMountOn(text.str(), devs, blockRdev);
    return mount_point.empty() ? std::string() : "holds " + mount_point;
}

std::int32_t lastKernelErrno() {
    return g_last_errno;
}

const std::string& lastDetail() {
    return g_last_detail;
}

Result unmountDisk(const std::string& device_path) {
    g_last_errno = 0;
    g_last_detail.clear();
    return unmountImpl(device_path);
}

Result ejectDisk(const std::string& device_path) {
    return unmountDisk(device_path);
}

} // namespace rpi_imager::linux_maint
