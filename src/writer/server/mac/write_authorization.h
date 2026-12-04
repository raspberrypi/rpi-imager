// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// The user's consent to each write. A signed client proves who wrote the
// program, not who asked: any local process can run Imager's command line.
// The client asks, with LocalAuthentication, and the helper holds it to the
// answer: Authorization Services, which the helper could have checked
// itself, offers no Touch ID.

#pragma once

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <utility>

namespace rpi_imager::writer {

// One write is several steps and must need only one prompt.
inline constexpr std::chrono::seconds kGrantIdle{120};

class WriteGrants {
public:
    using Clock = std::chrono::steady_clock;

    void grant(const void* owner, const std::string& disk, Clock::time_point now) {
        std::lock_guard<std::mutex> lk(mutex_);
        last_use_[{owner, disk}] = now;
    }

    // `in_use`: the connection has a session open on the disk.
    bool live(const void* owner, const std::string& disk, Clock::time_point now, bool in_use) {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = last_use_.find({owner, disk});
        if (it == last_use_.end()) {
            return false;
        }
        if (!in_use && now - it->second > kGrantIdle) {
            last_use_.erase(it);
            return false;
        }
        it->second = now;
        return true;
    }

    // Never creates a grant.
    void touch(const void* owner, const std::string& disk, Clock::time_point now) {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto it = last_use_.find({owner, disk});
        if (it != last_use_.end()) {
            it->second = now;
        }
    }

    void revoke(const void* owner, const std::string& disk) {
        std::lock_guard<std::mutex> lk(mutex_);
        last_use_.erase({owner, disk});
    }

    void forget(const void* owner) {
        std::lock_guard<std::mutex> lk(mutex_);
        for (auto it = last_use_.begin(); it != last_use_.end();) {
            it = it->first.first == owner ? last_use_.erase(it) : std::next(it);
        }
    }

private:
    std::mutex mutex_;
    std::map<std::pair<const void*, std::string>, Clock::time_point> last_use_;
};

} // namespace rpi_imager::writer
