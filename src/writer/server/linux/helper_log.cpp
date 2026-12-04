// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#include "helper_log.h"

#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace rpi_imager::writer {

namespace {

std::mutex g_log_mutex;

} // namespace

int openHelperLog(const char* dir) {
    ::mkdir(dir, 0755);
    const int dfd = ::open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dfd < 0) {
        return -1;
    }
    struct stat ds {};
    if (::fstat(dfd, &ds) != 0 || ds.st_uid != ::geteuid() || (ds.st_mode & 022) != 0) {
        ::close(dfd);
        return -1;
    }
    const int fd = ::openat(dfd, kHelperLogName,
                            O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
    ::close(dfd);
    if (fd < 0) {
        return -1;
    }
    struct stat fs {};
    if (::fstat(fd, &fs) != 0 || !S_ISREG(fs.st_mode) || fs.st_uid != ::geteuid()
        || fs.st_nlink != 1) {
        ::close(fd);
        return -1;
    }
    return fd;
}

std::string escapeForLog(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (const unsigned char c : s) {
        if (c < 0x20 || c == 0x7f || c == '\\') {
            char hex[5];
            std::snprintf(hex, sizeof(hex), "\\x%02x", c);
            out += hex;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

void helperLog(const char* msg) {
    if (!msg) return;
    std::lock_guard<std::mutex> lk(g_log_mutex);
    const int fd = openHelperLog(kHelperLogDir);
    if (fd < 0) return;
    std::time_t now = std::time(nullptr);
    char tbuf[32] = {0};
    std::strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    const std::string line = std::string("[") + tbuf + "] " + escapeForLog(msg) + "\n";
    (void)!::write(fd, line.data(), line.size());
    ::close(fd);
}

} // namespace rpi_imager::writer
