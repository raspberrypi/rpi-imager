// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// Stands in for getProcessPrivilegedWriter() so a test can see which
// preparation went through the helper and make a step fail as a helper would.
// Anything not scripted goes to the LocalShimBackend, as with no helper.

#pragma once

#include "local_shim_backend.h"
#include "privileged_io/privileged_writer.h"

#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace rpi_test {

namespace priv = rpi_imager::privileged;

class RecordingPrivilegedWriter final : public priv::IPrivilegedWriter
{
public:
    template <typename T> using Result = priv::Result<T>;

    struct Script {
        priv::BackendKind kind = priv::BackendKind::InProcessTest;
        std::optional<priv::proto_ns::ErrorCode> unmountFails;
        std::optional<priv::proto_ns::ErrorCode> cleanFails;
        bool cleanSupported = false;
    };

    void reset() { reset(Script()); }
    void reset(const Script &s)
    {
        std::lock_guard<std::mutex> lock(_m);
        _script = s;
        _unmounted.clear();
        _cleaned.clear();
    }
    std::vector<std::string> unmounted() const { std::lock_guard<std::mutex> l(_m); return _unmounted; }
    std::vector<std::string> cleaned() const { std::lock_guard<std::mutex> l(_m); return _cleaned; }

    static Result<void> failure(priv::proto_ns::ErrorCode code, const std::string &detail)
    {
        priv::proto_ns::ErrorInfo e;
        e.set_code(code);
        e.set_detail(detail);
        return Result<void>::failure(e);
    }

    Result<void> unmount(const std::string &path) override
    {
        Script s;
        {
            std::lock_guard<std::mutex> lock(_m);
            _unmounted.push_back(path);
            s = _script;
        }
        if (s.unmountFails)
            return failure(*s.unmountFails, "scripted unmount failure");
        return _inner.unmount(path);
    }
    Result<void> cleanDisk(const std::string &path) override
    {
        Script s;
        {
            std::lock_guard<std::mutex> lock(_m);
            _cleaned.push_back(path);
            s = _script;
        }
        if (s.cleanFails)
            return failure(*s.cleanFails, "scripted clean failure");
        if (!s.cleanSupported)
            return _inner.cleanDisk(path);
        return Result<void>::success();
    }
    priv::BackendKind backend() const override { std::lock_guard<std::mutex> l(_m); return _script.kind; }
    std::string backendDescription() const override { return "RecordingPrivilegedWriter"; }

    Result<priv::proto_ns::HelperStatus> queryHelperStatus() override { return _inner.queryHelperStatus(); }
    Result<void> installHelper() override { return _inner.installHelper(); }
    Result<void> uninstallHelper() override { return _inner.uninstallHelper(); }
    Result<std::vector<priv::proto_ns::DriveInfo>> listDrivesNow() override { return _inner.listDrivesNow(); }
    Result<void> subscribeDrives(DriveChangeCallback cb) override { return _inner.subscribeDrives(std::move(cb)); }
    Result<void> unsubscribeDrives() override { return _inner.unsubscribeDrives(); }
    Result<priv::proto_ns::SessionId> openSession(const std::string &p, const priv::proto_ns::OpenOptions &o) override { return _inner.openSession(p, o); }
    Result<priv::proto_ns::DeviceLimits> queryDeviceLimits(const priv::proto_ns::SessionId &s) override { return _inner.queryDeviceLimits(s); }
    Result<void> prepareDevice(const priv::proto_ns::SessionId &s, const priv::proto_ns::PrepareOptions &o) override { return _inner.prepareDevice(s, o); }
    Result<priv::Slot> acquireSlot(const priv::proto_ns::SessionId &s) override { return _inner.acquireSlot(s); }
    void submitWrite(const priv::proto_ns::SessionId &s, std::uint32_t slot, std::uint64_t off,
                     std::uint64_t len, WriteCompleteCallback cb) override { _inner.submitWrite(s, slot, off, len, std::move(cb)); }
    Result<std::size_t> readChunk(const priv::proto_ns::SessionId &s, std::uint64_t off, std::byte *b, std::size_t n) override { return _inner.readChunk(s, off, b, n); }
    Result<std::size_t> writeChunk(const priv::proto_ns::SessionId &s, std::uint64_t off, const std::byte *b, std::size_t n) override { return _inner.writeChunk(s, off, b, n); }
    Result<void> syncDevice(const priv::proto_ns::SessionId &s) override { return _inner.syncDevice(s); }
    Result<priv::proto_ns::SessionStats> closeSession(const priv::proto_ns::SessionId &s) override { return _inner.closeSession(s); }
    Result<void> eject(const std::string &p) override { return _inner.eject(p); }

private:
    mutable std::mutex _m;
    Script _script;
    std::vector<std::string> _unmounted, _cleaned;
    LocalShimBackend _inner;
};

inline RecordingPrivilegedWriter &recordingWriter()
{
    static RecordingPrivilegedWriter w;
    return w;
}

} // namespace rpi_test
