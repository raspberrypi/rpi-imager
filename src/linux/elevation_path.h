// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// pkexec runs a file by path, as root. Whoever can replace that file, or
// rename a directory above it, between the prompt and the exec chooses what
// root runs.

#pragma once

#include <climits>
#include <cstdlib>
#include <grp.h>
#include <pwd.h>
#include <string>
#include <sys/stat.h>
#include <sys/types.h>

namespace rpi_imager::linux_elevation {

// Whether `gid` is `uid`'s own group and nobody else's. Distributions that
// give each user a private group also make their files group-writable.
inline bool isPrivateGroup(gid_t gid, uid_t uid) {
    const struct passwd* owner = ::getpwuid(uid);
    if (!owner || owner->pw_gid != gid) {
        return false;
    }
    const std::string name = owner->pw_name;
    if (const struct group* g = ::getgrgid(gid)) {
        for (char** m = g->gr_mem; m && *m; ++m) {
            if (name != *m) {
                return false;
            }
        }
    }
    bool shared = false;
    ::setpwent();
    while (const struct passwd* p = ::getpwent()) {
        shared = shared || (p->pw_gid == gid && p->pw_uid != uid);
    }
    ::endpwent();
    return !shared;
}

// Empty if only `uid` and root can replace the file at `path` or any
// directory above it; else the reason, naming the path at fault.
inline std::string elevationPathFault(const std::string& path, uid_t uid) {
    char resolved[PATH_MAX];
    if (!::realpath(path.c_str(), resolved)) {
        return "cannot resolve " + path;
    }
    std::string at = resolved;
    for (;;) {
        struct stat st {};
        if (::lstat(at.c_str(), &st) != 0) {
            return "cannot examine " + at;
        }
        if (st.st_uid != 0 && st.st_uid != uid) {
            return at + " belongs to another user";
        }
        // In a sticky directory only an entry's owner can replace it.
        const bool sticky = S_ISDIR(st.st_mode) && (st.st_mode & S_ISVTX);
        if (!sticky) {
            if (st.st_mode & S_IWOTH) {
                return at + " is writable by everyone";
            }
            if ((st.st_mode & S_IWGRP) && st.st_gid != 0 && !isPrivateGroup(st.st_gid, uid)) {
                return at + " is writable by a group";
            }
        }
        if (at == "/") {
            return {};
        }
        const auto slash = at.find_last_of('/');
        at = slash == 0 ? "/" : at.substr(0, slash);
    }
}

} // namespace rpi_imager::linux_elevation
