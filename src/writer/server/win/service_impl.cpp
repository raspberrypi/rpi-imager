// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd
//
// See service_impl.h. The pipe server + framed dispatch loop route the write-
// session lifecycle (§6) to a per-session Qt-free WindowsFileOperations
// (§14.5). Bulk writes use AsyncWriteSequential (IOCP) via SessionBulkWriter.

#include "service_impl.h"
#include "peer_auth_win.h"
#include "../session_telemetry.h"
#include "../drive_list_rpc.h"
#include "../wire_outbound.h"
#include "../drive_watch_service.h"
#include "../bulk_write_async.h"
#include "../../../windows/helper_maintenance.h"
#include "../../../aligned_buffer.h"

// Resolved via privileged_io's PUBLIC include dirs (source dir for wire/,
// binary dir for the generated proto/).
#include "wire/frame.h"
#include "wire/handshake.h"
#include "wire/protocol.h"
#include "wire/win_shared_memory.h"
#include "wire/win_pipe_stream.h"
#include "proto/imager.pb.h"

// The helper opens \\.\PhysicalDriveN with its own handle and writes from its
// own process - the whole point of the privilege boundary (§2). It reuses the
// Qt-free WindowsFileOperations the client uses in-process today (§14.5).
#include "windows/file_operations_windows.h"
#include "drivelist/drivelist.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace proto = rpi_imager::privileged::proto;
namespace wire = rpi_imager::privileged::wire;

namespace rpi_imager::writer {

namespace {

constexpr std::uint32_t kProtocolVersion = wire::kProtocolVersion;

// Cap a single synchronous read/write chunk crossing the wire. Bulk transfers
// use the shared-memory plane (§14.3); this path is for metadata + verify.
constexpr std::size_t kMaxSyncChunk = 8u * 1024 * 1024;

// Per-session bytes-written ceiling (defense in depth; mirrors macOS helper).
// Under the client's kHardTimeoutSeconds, so the helper answers first.
constexpr auto kPrepareTimeout = std::chrono::seconds(110);

constexpr std::uint64_t kMaxSessionBytesWritten = 64ull * 1024 * 1024 * 1024;

std::uint64_t physicalMemoryBytes() {
    MEMORYSTATUSEX st{};
    st.dwLength = sizeof(st);
    if (!GlobalMemoryStatusEx(&st)) {
        return 0;
    }
    return static_cast<std::uint64_t>(st.ullTotalPhys);
}

// RAM-proportional bulk-buffer cap (1/3 physical RAM, floored at 256 MB).
std::uint64_t maxBulkBufferBytes() {
    constexpr std::uint64_t kFloor = 256ull * 1024 * 1024;
    const std::uint64_t phys = physicalMemoryBytes();
    if (phys == 0) return kFloor;
    const std::uint64_t third = phys / 3;
    return third > kFloor ? third : kFloor;
}

proto::ErrorInfo ok() { return proto::ErrorInfo(); }  // code == ERROR_NONE

proto::ErrorInfo fail(proto::ErrorCode code, const std::string& detail) {
    proto::ErrorInfo e;
    e.set_code(code);
    e.set_detail(detail);
    return e;
}

proto::ErrorCode mapFileError(FileError e) {
    switch (e) {
        case FileError::kSuccess:   return proto::ERROR_NONE;
        case FileError::kOpenError: return proto::ERROR_DEVICE_NOT_FOUND;
        case FileError::kWriteError: return proto::ERROR_WRITE_FAILED;
        case FileError::kReadError: return proto::ERROR_DEVICE_IO;
        case FileError::kSeekError: return proto::ERROR_DEVICE_IO;
        case FileError::kSizeError: return proto::ERROR_DEVICE_IO;
        case FileError::kCloseError: return proto::ERROR_DEVICE_IO;
        case FileError::kLockError: return proto::ERROR_DEVICE_BUSY;
        case FileError::kSyncError: return proto::ERROR_SYNC_FAILED;
        case FileError::kFlushError: return proto::ERROR_SYNC_FAILED;
        case FileError::kCancelled: return proto::ERROR_OPERATION_CANCELLED;
        case FileError::kTimeout:   return proto::ERROR_DEVICE_IO;
        default:                    return proto::ERROR_UNKNOWN;
    }
}

// §2 threat model: the helper acts on \\.\PhysicalDriveN and nothing else,
// and never on the disk Windows is on. Returns true and sets `refused` when
// the path is not one it may touch.
bool refusesDrive(const std::string& path, const char* op, proto::ErrorInfo& refused) {
    const int number = win_maint::physicalDriveNumber(path);
    if (number < 0) {
        refused = fail(proto::ERROR_DEVICE_PERMISSION,
                       std::string(op) + ": not a \\\\.\\PhysicalDriveN path");
        return true;
    }
    if (win_maint::isSystemDisk(number)) {
        refused = fail(proto::ERROR_DEVICE_PERMISSION,
                       std::string(op) + ": refusing the system disk");
        return true;
    }
    return false;
}

// Minimal Qt-free SHA-256 over CNG (BCrypt). The shipping client hash uses
// QCryptographicHash-backed CNG, which we can't link here (§8a); this is the
// helper-side equivalent for the fast verify path (§6 hashDeviceSha256).
class Sha256 {
public:
    bool init() {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
            return false;
        }
        DWORD obj_len = 0, cb = 0;
        if (BCryptGetProperty(alg_, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &cb, 0) < 0) {
            return false;
        }
        obj_.resize(obj_len);
        if (BCryptCreateHash(alg_, &hash_, obj_.data(), obj_len, nullptr, 0, 0) < 0) {
            return false;
        }
        return true;
    }
    bool update(const void* data, std::size_t len) {
        return BCryptHashData(hash_,
                              const_cast<PUCHAR>(static_cast<const UCHAR*>(data)),
                              static_cast<ULONG>(len), 0) >= 0;
    }
    bool finish(std::string& out32) {
        UCHAR digest[32] = {0};
        if (BCryptFinishHash(hash_, digest, sizeof(digest), 0) < 0) {
            return false;
        }
        out32.assign(reinterpret_cast<char*>(digest), sizeof(digest));
        return true;
    }
    ~Sha256() {
        if (hash_) BCryptDestroyHash(hash_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }
private:
    BCRYPT_ALG_HANDLE  alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
    std::vector<UCHAR> obj_;
};

proto::ErrorInfo mapMaintenanceError(win_maint::Result r, const char* op) {
    switch (r) {
        case win_maint::Result::Success:
            return ok();
        case win_maint::Result::InvalidDrive:
            return fail(proto::ERROR_DEVICE_NOT_FOUND,
                        std::string(op) + ": invalid device path");
        case win_maint::Result::AccessDenied:
            return fail(proto::ERROR_DEVICE_PERMISSION,
                        std::string(op) + ": access denied");
        case win_maint::Result::Busy:
            return fail(proto::ERROR_DEVICE_BUSY, std::string(op) + ": device busy");
        default:
            return fail(proto::ERROR_UNMOUNT_FAILED,
                        win_maint::lastDetail().empty()
                            ? std::string(op) + " failed"
                            : win_maint::lastDetail());
    }
}

struct Session {
    // Shared with a prepareDevice worker that may outlive the session.
    std::shared_ptr<rpi_imager::WindowsFileOperations> fops;
    // A prepareDevice write that never returned still owns the device.
    bool wedged = false;
    wire::WinSharedMemory bulk;
    std::atomic<std::uint64_t> bytes_written{0};
    std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
    SessionTelemetry telemetry;
    SessionBulkWriter bulk_writer;
    // An incremental hash between its begin and finish chunks.
    std::unique_ptr<Sha256> hash;
    std::chrono::steady_clock::duration hash_time{};
    // Held for the whole write: Windows remounts an unlocked volume on its
    // next access, however recently it was dismounted.
    std::vector<void*> volumes;

    Session() = default;
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;
    ~Session() { win_maint::releaseVolumes(volumes); }
};

// Owns the privileged session state for one connected client. The dispatch
// loop is single-threaded (one client, one pipe), so no locking is needed.
class Helper {
public:
    explicit Helper(DWORD client_pid) : client_pid_(client_pid) {}
    ~Helper() {
        for (auto& [disk, volumes] : held_volumes_) {
            win_maint::releaseVolumes(volumes);
        }
    }
    Helper(const Helper&) = delete;
    Helper& operator=(const Helper&) = delete;

    void setPushContext(WireOutbound* outbound, DriveWatchService* drive_watch) {
        outbound_ = outbound;
        drive_watch_ = drive_watch;
    }

    proto::ErrorInfo dispatch(const proto::WireRequest& req, std::string& out_payload,
                              bool& response_deferred);

private:
    Session* find(const proto::SessionId& sid) {
        auto it = sessions_.find(sid.v());
        return it == sessions_.end() ? nullptr : &it->second;
    }

    void sendDriveChangedEvent();
    proto::ErrorInfo handleSubscribeDrives();
    proto::ErrorInfo handleUnsubscribeDrives();

    proto::ErrorInfo handleOpenSession(const std::string& payload, std::string& out);
    proto::ErrorInfo handleQueryDeviceLimits(const std::string& payload, std::string& out);
    proto::ErrorInfo handlePrepareDevice(const std::string& payload, std::string& out);
    proto::ErrorInfo handleMapBulkBuffer(const std::string& payload, std::string& out);
    proto::ErrorInfo handleBulkWrite(std::uint64_t request_id, const std::string& payload,
                                     std::string& out, bool& response_deferred);
    proto::ErrorInfo handleWriteChunk(const std::string& payload, std::string& out);
    proto::ErrorInfo handleReadChunk(const std::string& payload, std::string& out);
    proto::ErrorInfo handleSyncDevice(const std::string& payload, std::string& out);
    proto::ErrorInfo handleHashDevice(const std::string& payload, std::string& out);
    proto::ErrorInfo handleCloseSession(const std::string& payload, std::string& out);
    proto::ErrorInfo handleListDrives(std::string& out);
    proto::ErrorInfo handleUnmount(const std::string& payload);
    proto::ErrorInfo handleEject(const std::string& payload);
    proto::ErrorInfo handleCleanDisk(const std::string& payload);
    proto::ErrorInfo handleRescanDisk(const std::string& payload);
    void releaseHeldVolumes(const std::string& device_path);

    DWORD client_pid_ = 0;
    // Volumes cleanDisk left locked, by disk number, until that disk opens.
    std::unordered_map<int, std::vector<void*>> held_volumes_;
    std::unordered_map<std::uint64_t, Session> sessions_;
    std::uint64_t next_id_ = 1;

    WireOutbound* outbound_ = nullptr;
    DriveWatchService* drive_watch_ = nullptr;
    bool drive_subscribed_ = false;
};

void Helper::sendDriveChangedEvent() {
    if (!outbound_) {
        return;
    }
    proto::WireEvent ev;
    ev.set_kind(proto::WIRE_EVENT_DRIVE_CHANGED);
    ev.mutable_change()->set_kind(proto::DriveChange::KIND_UPDATED);
    (void)outbound_->sendEvent(ev);
}

proto::ErrorInfo Helper::handleSubscribeDrives() {
    if (drive_subscribed_) {
        return ok();
    }
    if (!drive_watch_ || !outbound_) {
        return fail(proto::ERROR_UNKNOWN, "push context not configured");
    }
    drive_subscribed_ = true;
    drive_watch_->subscribe([this] { sendDriveChangedEvent(); });
    return ok();
}

proto::ErrorInfo Helper::handleUnsubscribeDrives() {
    if (!drive_subscribed_) {
        return ok();
    }
    drive_subscribed_ = false;
    if (drive_watch_) {
        drive_watch_->unsubscribe();
    }
    return ok();
}

proto::ErrorInfo Helper::handleOpenSession(const std::string& payload, std::string& out) {
    proto::OpenSessionRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad OpenSessionRequest");
    if (proto::ErrorInfo no; refusesDrive(req.device_path(), "openSession", no)) return no;

    // Built in place: the atomics make Session immovable.
    const std::uint64_t id = next_id_++;
    auto it = sessions_.try_emplace(id).first;
    it->second.fops = std::make_shared<rpi_imager::WindowsFileOperations>();
    const auto opening = std::chrono::steady_clock::now();
    const FileError e = it->second.fops->OpenDevice(req.device_path());
    const auto opened = std::chrono::steady_clock::now();
    // Released once the drive is open, as the in-process path does (#1665).
    releaseHeldVolumes(req.device_path());
    if (e != FileError::kSuccess) {
        sessions_.erase(it);
        return fail(mapFileError(e), "OpenDevice failed for " + req.device_path());
    }
    const auto hold = win_maint::holdVolumesOf(
        win_maint::physicalDriveNumber(req.device_path()), it->second.volumes);
    const auto held = std::chrono::steady_clock::now();
    const auto ms = [](std::chrono::steady_clock::duration d) {
        return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(d).count());
    };
    it->second.telemetry.recordOpenDevice(
        held - opening,
        "open_ms=" + ms(opened - opening) + ",hold_ms=" + ms(held - opened)
            + ",volumes=" + std::to_string(hold.found) + ",held=" + std::to_string(hold.held)
            + ",lock_error=" + std::to_string(hold.lock_error));
    it->second.bulk_writer.start(it->second.fops.get(), outbound_);

    proto::SessionId sid;
    sid.set_v(id);
    (void)sid.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::handleQueryDeviceLimits(const std::string& payload, std::string& out) {
    proto::SessionRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad SessionRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "queryDeviceLimits: no session");
    const auto device = s->bulk_writer.lockDevice();

    std::uint64_t size = 0;
    if (s->fops->GetSize(size) != FileError::kSuccess) {
        return fail(proto::ERROR_DEVICE_IO, "GetSize failed");
    }
    const auto& lim = s->fops->GetDeviceIOLimits();

    proto::DeviceLimits out_limits;
    out_limits.set_total_bytes(size);
    out_limits.set_max_transfer_bytes(static_cast<std::uint32_t>(lim.max_transfer_bytes));
    out_limits.set_logical_block_size(lim.blockSizeOr512());
    if (lim.suggested_queue_depth > 0) {
        out_limits.set_suggested_queue_depth(
            static_cast<std::uint32_t>(lim.suggested_queue_depth));
    }
    (void)out_limits.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::handlePrepareDevice(const std::string& payload, std::string&) {
    proto::PrepareDeviceRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad PrepareDeviceRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "prepareDevice: no session");
    const auto device = s->bulk_writer.lockDevice();

    std::uint64_t size = 0;
    if (s->fops->GetSize(size) != FileError::kSuccess) {
        return fail(proto::ERROR_DEVICE_IO, "prepareDevice: GetSize failed");
    }
    // A card advertising capacity it lacks never answers the write to its
    // end. The dispatch loop is single-threaded, so give up before the
    // client's 120 s limit rather than leave every later call queued behind it.
    struct PrepareJob {
        std::mutex m;
        std::condition_variable cv;
        bool done = false;
        FileError result = FileError::kSuccess;
    };
    auto job = std::make_shared<PrepareJob>();
    const bool zero_last_mb = req.options().zero_last_mb();
    const auto t0 = std::chrono::steady_clock::now();
    std::thread([fops = s->fops, job, size, zero_last_mb] {
        const FileError r = fops->PrepareDevice(size, zero_last_mb);
        std::lock_guard<std::mutex> lk(job->m);
        job->done = true;
        job->result = r;
        job->cv.notify_all();
    }).detach();
    std::unique_lock<std::mutex> lk(job->m);
    if (!job->cv.wait_for(lk, kPrepareTimeout, [&] { return job->done; })) {
        s->wedged = true;
        return fail(proto::ERROR_DEVICE_IO,
                    "prepareDevice: timed out writing to the end of the device");
    }
    const FileError e = job->result;
    const auto t1 = std::chrono::steady_clock::now();
    if (e != FileError::kSuccess) {
        proto::ErrorInfo err = fail(mapFileError(e), "PrepareDevice failed");
        err.set_kernel_errno(s->fops->GetLastErrorCode());
        return err;
    }
    s->telemetry.recordPrepareDevice(t1 - t0);
    return ok();
}

proto::ErrorInfo Helper::handleMapBulkBuffer(const std::string& payload, std::string& out) {
    proto::MapBulkBufferRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad MapBulkBufferRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "mapBulkBuffer: no session");

    if (req.size_bytes() == 0) {
        s->bulk.release();
        return ok();
    }

    const std::uint64_t want = req.size_bytes();
    if (want > maxBulkBufferBytes()) {
        return fail(proto::ERROR_UNKNOWN,
                    "mapBulkBuffer: size exceeds RAM-proportional cap");
    }
    if (s->bytes_written.load() >= kMaxSessionBytesWritten) {
        return fail(proto::ERROR_WRITE_FAILED,
                    "mapBulkBuffer: session bytes-written cap exhausted");
    }

    const auto device = s->bulk_writer.lockDevice();
    const auto& io_lim = s->fops->GetDeviceIOLimits();
    int async_depth = static_cast<int>(req.async_queue_depth());
    if (async_depth <= 0) {
        async_depth = kDefaultBulkInFlightCap;
    }
    async_depth = io_lim.capAsyncQueueDepth(async_depth);
    if (async_depth > 1) {
        s->bulk_writer.configureAsyncQueueDepth(async_depth);
    }

    s->bulk.release();
    if (!s->bulk.createOwned(static_cast<std::size_t>(want))) {
        return fail(proto::ERROR_UNKNOWN, "mapBulkBuffer: CreateFileMapping failed");
    }

    std::uint64_t handle_value = 0;
    if (!s->bulk.duplicateInto(client_pid_, handle_value)) {
        s->bulk.release();
        return fail(proto::ERROR_UNKNOWN, "mapBulkBuffer: DuplicateHandle failed");
    }

    proto::MapBulkBufferReply reply;
    reply.set_section_handle(handle_value);
    reply.set_size_bytes(want);
    (void)reply.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::handleBulkWrite(const std::uint64_t request_id,
                                         const std::string& payload,
                                         std::string& out,
                                         bool& response_deferred) {
    response_deferred = false;
    proto::WriteRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad WriteRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "bulkWrite: no session");
    if (!s->bulk.valid()) {
        return fail(proto::ERROR_INVALID_SLOT, "bulkWrite: no bulk buffer mapped");
    }

    const std::uint64_t buf_off = req.buffer_offset();
    const std::uint64_t len = req.length();
    const std::uint64_t shm_size = static_cast<std::uint64_t>(s->bulk.size());
    if (len == 0 || buf_off > shm_size || len > shm_size - buf_off) {
        return fail(proto::ERROR_WRITE_FAILED, "bulkWrite: buffer bounds check failed");
    }

    const auto* src = static_cast<const std::uint8_t*>(s->bulk.base()) + buf_off;
    proto::ErrorInfo sync_err;
    if (s->bulk_writer.submit(request_id, req, src, kMaxSessionBytesWritten,
                              &s->bytes_written, &s->telemetry, sync_err)) {
        response_deferred = true;
        (void)out;
        return ok();
    }
    return sync_err;
}

proto::ErrorInfo Helper::handleWriteChunk(const std::string& payload, std::string& out) {
    proto::WriteChunkRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad WriteChunkRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "writeChunk: no session");
    const auto device = s->bulk_writer.lockDevice();
    if (req.data().size() > kMaxSyncChunk) {
        return fail(proto::ERROR_WRITE_FAILED, "writeChunk: chunk exceeds sync cap");
    }

    // The device is opened for direct I/O, which refuses the protobuf
    // string's unaligned buffer.
    AlignedBuffer buf(req.data().size());
    if (!buf) return fail(proto::ERROR_WRITE_FAILED, "writeChunk: out of memory");
    std::memcpy(buf.data(), req.data().data(), req.data().size());
    const auto t0 = std::chrono::steady_clock::now();
    const FileError e = s->fops->WriteAtOffset(req.offset(), buf.data(), req.data().size());
    const auto t1 = std::chrono::steady_clock::now();
    if (e != FileError::kSuccess) {
        proto::ErrorInfo err = fail(mapFileError(e), "WriteAtOffset failed");
        err.set_kernel_errno(s->fops->GetLastErrorCode());
        return err;
    }
    s->bytes_written.fetch_add(req.data().size());
    const auto lat_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    s->telemetry.recordWriteLatency(static_cast<std::uint64_t>(lat_us));

    proto::WriteChunkReply reply;
    reply.set_bytes_written(req.data().size());
    (void)reply.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::handleReadChunk(const std::string& payload, std::string& out) {
    proto::ReadRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad ReadRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "readChunk: no session");
    const auto device = s->bulk_writer.lockDevice();
    if (req.length() > kMaxSyncChunk) {
        return fail(proto::ERROR_DEVICE_IO, "readChunk: length exceeds sync cap");
    }

    if (s->fops->Seek(req.offset()) != FileError::kSuccess) {
        return fail(proto::ERROR_DEVICE_IO, "readChunk: seek failed");
    }
    AlignedBuffer buf(static_cast<std::size_t>(req.length()));
    if (!buf) return fail(proto::ERROR_DEVICE_IO, "readChunk: out of memory");
    std::size_t got = 0;
    const FileError e = s->fops->ReadSequential(buf.data(), buf.size(), got);
    if (e != FileError::kSuccess) {
        proto::ErrorInfo err = fail(mapFileError(e), "ReadSequential failed");
        err.set_kernel_errno(s->fops->GetLastErrorCode());
        return err;
    }

    proto::ReadReply reply;
    reply.set_data(reinterpret_cast<const char*>(buf.data()), got);
    (void)reply.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::handleSyncDevice(const std::string& payload, std::string&) {
    proto::SessionRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad SessionRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "syncDevice: no session");
    const auto device = s->bulk_writer.drainBeforeSync(s->fops.get());
    const auto t0 = std::chrono::steady_clock::now();
    const FileError e = s->fops->ForceSync();
    const auto t1 = std::chrono::steady_clock::now();
    if (e != FileError::kSuccess) {
        return fail(mapFileError(e), "ForceSync failed");
    }
    s->telemetry.recordFsync(t1 - t0);
    return ok();
}

proto::ErrorInfo Helper::handleHashDevice(const std::string& payload, std::string& out) {
    proto::HashDeviceRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad HashDeviceRequest");
    Session* s = find(req.session_id());
    if (!s) return fail(proto::ERROR_SESSION_NOT_FOUND, "hashDeviceSha256: no session");

    const bool begin = !req.incremental() || req.begin();
    const bool finish = !req.incremental() || req.finish();
    const auto t0 = std::chrono::steady_clock::now();

    // Checked before any reading: past the end, the loop below fails only
    // after reading to it, with every other call queued behind.
    std::uint64_t device_size = 0;
    {
        const auto device = s->bulk_writer.lockDevice();
        if (s->fops->GetSize(device_size) != FileError::kSuccess) {
            s->hash.reset();
            return fail(proto::ERROR_DEVICE_IO, "hashDeviceSha256: GetSize failed");
        }
    }
    if (req.device_offset() > device_size || req.length() > device_size - req.device_offset()) {
        s->hash.reset();
        return fail(proto::ERROR_DEVICE_IO, "hashDeviceSha256: range beyond the device");
    }

    std::unique_lock<std::mutex> device;
    if (begin) {
        device = s->bulk_writer.drainBeforeSync(s->fops.get());
        s->hash = std::make_unique<Sha256>();
        s->hash_time = {};
        if (!s->hash->init()) {
            s->hash.reset();
            return fail(proto::ERROR_UNKNOWN, "BCrypt SHA-256 init failed");
        }
        // The first block, written to disk last, is hashed first.
        if (!req.prefix().empty() && !s->hash->update(req.prefix().data(), req.prefix().size())) {
            s->hash.reset();
            return fail(proto::ERROR_UNKNOWN, "hash update (prefix) failed");
        }
    } else if (!s->hash) {
        return fail(proto::ERROR_UNKNOWN, "hashDeviceSha256: no hash in progress");
    }

    if (!device.owns_lock()) {
        device = s->bulk_writer.lockDevice();
    }
    if (s->fops->Seek(req.device_offset()) != FileError::kSuccess) {
        s->hash.reset();
        return fail(proto::ERROR_DEVICE_IO, "hashDeviceSha256: seek failed");
    }

    constexpr std::size_t kChunk = 1u * 1024 * 1024;
    AlignedBuffer buf(kChunk);  // direct I/O, as in readChunk
    if (!buf) {
        s->hash.reset();
        return fail(proto::ERROR_DEVICE_IO, "hashDeviceSha256: out of memory");
    }
    std::uint64_t remaining = req.length();
    // The length stops where the source did, not necessarily on a block
    // boundary, and direct I/O reads only whole blocks: the last read takes
    // the rest of the block (the writer's padding) and only the length asked
    // for is hashed.
    const std::size_t block = s->fops->GetDeviceIOLimits().blockSizeOr512();
    while (remaining > 0) {
        const std::size_t want = static_cast<std::size_t>(
            remaining < kChunk ? remaining : kChunk);
        const std::size_t readLen = (want + block - 1) / block * block;
        std::size_t got = 0;
        if (readLen > kChunk
            || s->fops->ReadSequential(buf.data(), readLen, got) != FileError::kSuccess || got == 0) {
            s->hash.reset();
            return fail(proto::ERROR_DEVICE_IO, "hashDeviceSha256: read failed");
        }
        const std::size_t use = got < want ? got : want;
        if (!s->hash->update(buf.data(), use)) {
            s->hash.reset();
            return fail(proto::ERROR_UNKNOWN, "hash update (device) failed");
        }
        remaining -= use;
    }
    s->hash_time += std::chrono::steady_clock::now() - t0;

    proto::HashDeviceReply reply;
    if (finish) {
        std::string digest;
        const bool ok_digest = s->hash->finish(digest);
        s->hash.reset();
        if (!ok_digest) return fail(proto::ERROR_UNKNOWN, "hash finalize failed");
        s->telemetry.recordHashDevice(s->hash_time);
        reply.set_digest(digest);
    }
    (void)reply.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::handleListDrives(std::string& out) {
    std::vector<Drivelist::DeviceDescriptor> devices;
    try {
        devices = Drivelist::ListStorageDevices();
    } catch (const std::exception& e) {
        return fail(proto::ERROR_UNKNOWN, std::string("listDrives: ") + e.what());
    }
    const proto::DriveList list = buildDriveList(devices);
    (void)list.SerializeToString(&out);
    return ok();
}

void Helper::releaseHeldVolumes(const std::string& device_path) {
    auto it = held_volumes_.find(win_maint::physicalDriveNumber(device_path));
    if (it != held_volumes_.end()) {
        win_maint::releaseVolumes(it->second);
        held_volumes_.erase(it);
    }
}

proto::ErrorInfo Helper::handleCleanDisk(const std::string& payload) {
    proto::PathRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad PathRequest");
    }
    if (proto::ErrorInfo no; refusesDrive(req.device_path(), "cleanDisk", no)) return no;
    releaseHeldVolumes(req.device_path());

    std::vector<void*> held;
    const auto r = win_maint::cleanDisk(req.device_path(), held);
    if (!held.empty()) {
        held_volumes_[win_maint::physicalDriveNumber(req.device_path())] = std::move(held);
    }
    if (r == win_maint::Result::Success) {
        return ok();
    }
    releaseHeldVolumes(req.device_path());
    proto::ErrorInfo err = mapMaintenanceError(r, "cleanDisk");
    err.set_kernel_errno(win_maint::lastWin32Error());
    return err;
}

proto::ErrorInfo Helper::handleRescanDisk(const std::string& payload) {
    proto::PathRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad PathRequest");
    }
    if (proto::ErrorInfo no; refusesDrive(req.device_path(), "rescanDisk", no)) return no;
    const auto r = win_maint::rescanDisk(req.device_path());
    if (r == win_maint::Result::Success) {
        return ok();
    }
    proto::ErrorInfo err = mapMaintenanceError(r, "rescanDisk");
    err.set_kernel_errno(win_maint::lastWin32Error());
    return err;
}

proto::ErrorInfo Helper::handleUnmount(const std::string& payload) {
    proto::PathRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad PathRequest");
    }
    if (proto::ErrorInfo no; refusesDrive(req.device_path(), "unmount", no)) return no;
    releaseHeldVolumes(req.device_path());
    const auto r = win_maint::unmountDisk(req.device_path());
    if (r == win_maint::Result::Success) {
        return ok();
    }
    proto::ErrorInfo err = mapMaintenanceError(r, "unmount");
    if (r != win_maint::Result::Success) {
        err.set_kernel_errno(win_maint::lastWin32Error());
    }
    return err;
}

proto::ErrorInfo Helper::handleEject(const std::string& payload) {
    proto::PathRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad PathRequest");
    }
    if (proto::ErrorInfo no; refusesDrive(req.device_path(), "eject", no)) return no;
    releaseHeldVolumes(req.device_path());
    const auto r = win_maint::ejectDisk(req.device_path());
    if (r == win_maint::Result::Success) {
        return ok();
    }
    proto::ErrorInfo err;
    switch (r) {
        case win_maint::Result::InvalidDrive:
            err = fail(proto::ERROR_DEVICE_NOT_FOUND, "eject: invalid device path");
            break;
        case win_maint::Result::Busy:
            err = fail(proto::ERROR_DEVICE_BUSY, "eject: device busy");
            break;
        default:
            err = fail(proto::ERROR_EJECT_FAILED,
                       win_maint::lastDetail().empty() ? "eject failed"
                                                       : win_maint::lastDetail());
            break;
    }
    err.set_kernel_errno(win_maint::lastWin32Error());
    return err;
}

proto::ErrorInfo Helper::handleCloseSession(const std::string& payload, std::string& out) {
    proto::SessionRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad SessionRequest");
    auto it = sessions_.find(req.session_id().v());
    if (it == sessions_.end()) return fail(proto::ERROR_SESSION_NOT_FOUND, "closeSession: no session");

    Session& s = it->second;
    s.bulk_writer.shutdown();
    s.bulk.release();
    // Waiting on a wedged device would block this loop as long as the write.
    FileError e = FileError::kTimeout;
    if (!s.wedged) {
        (void)s.fops->WaitForPendingWrites();
        e = s.fops->Close();
    }
    const bool success = (e == FileError::kSuccess);
    proto::ErrorInfo terminal;
    if (!success) {
        terminal = fail(mapFileError(e), "Close failed");
    }

    proto::SessionStats stats;
    s.telemetry.fillSessionStats(stats, s.bytes_written.load(), s.started, success,
                                 success ? nullptr : &terminal);
    (void)stats.SerializeToString(&out);

    sessions_.erase(it);
    return ok();
}

proto::ErrorInfo Helper::dispatch(const proto::WireRequest& req, std::string& out_payload,
                                  bool& response_deferred) {
    response_deferred = false;
    switch (req.method()) {
        case proto::WIRE_HELLO: {
            const auto ver_err = wire::checkProtocolVersion(req.payload(), kProtocolVersion);
            if (ver_err.code() != proto::ERROR_NONE) {
                return ver_err;
            }
            [[fallthrough]];
        }
        case proto::WIRE_QUERY_HELPER_STATUS: {
            proto::HelperStatus status;
            wire::fillReadyHelperStatus(status, kProtocolVersion);
            if (req.method() == proto::WIRE_HELLO) {
                proto::ProtocolVersion pv;
                if (pv.ParseFromString(req.payload())) {
                    wire::applyClientProtocolVersion(status, pv.version());
                }
            }
            (void)status.SerializeToString(&out_payload);
            return ok();
        }
        case proto::WIRE_OPEN_SESSION:        return handleOpenSession(req.payload(), out_payload);
        case proto::WIRE_QUERY_DEVICE_LIMITS: return handleQueryDeviceLimits(req.payload(), out_payload);
        case proto::WIRE_PREPARE_DEVICE:      return handlePrepareDevice(req.payload(), out_payload);
        case proto::WIRE_WRITE_CHUNK:         return handleWriteChunk(req.payload(), out_payload);
        case proto::WIRE_READ_CHUNK:          return handleReadChunk(req.payload(), out_payload);
        case proto::WIRE_SYNC_DEVICE:         return handleSyncDevice(req.payload(), out_payload);
        case proto::WIRE_HASH_DEVICE_SHA256:  return handleHashDevice(req.payload(), out_payload);
        case proto::WIRE_CLOSE_SESSION:       return handleCloseSession(req.payload(), out_payload);
        case proto::WIRE_MAP_BULK_BUFFER:     return handleMapBulkBuffer(req.payload(), out_payload);
        case proto::WIRE_BULK_WRITE:
            return handleBulkWrite(req.request_id(), req.payload(), out_payload,
                                   response_deferred);

        case proto::WIRE_LIST_DRIVES:         return handleListDrives(out_payload);
        case proto::WIRE_SUBSCRIBE_DRIVES:    return handleSubscribeDrives();
        case proto::WIRE_UNSUBSCRIBE_DRIVES:  return handleUnsubscribeDrives();
        case proto::WIRE_UNMOUNT:             return handleUnmount(req.payload());
        case proto::WIRE_EJECT:               return handleEject(req.payload());
        case proto::WIRE_CLEAN_DISK:          return handleCleanDisk(req.payload());
        case proto::WIRE_RESCAN_DISK:         return handleRescanDisk(req.payload());
        default:
            return fail(proto::ERROR_NOT_IMPLEMENTED, "unknown method");
    }
}

// Pulls the value following "--pipe" out of argv. Returns empty if absent.
std::wstring pipeNameFromArgs(int argc, char** argv) {
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--pipe") {
            const char* name = argv[i + 1];
            const int n = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
            std::wstring w(static_cast<std::size_t>(n > 0 ? n - 1 : 0), L'\0');
            if (n > 1) {
                MultiByteToWideChar(CP_UTF8, 0, name, -1, w.data(), n);
            }
            return w;
        }
    }
    return std::wstring();
}

// The value following `flag` in argv, or empty.
std::string argValue(int argc, char** argv, const char* flag) {
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == flag) {
            return argv[i + 1];
        }
    }
    return {};
}

// A descriptor admitting only the user who launched the helper, named by
// --client-sid. Granting every interactive user let anyone logged on to the
// machine reach the pipe. Caller must LocalFree it; null if the SID is bad.
PSECURITY_DESCRIPTOR createPipeSecurityDescriptor(const std::string& client_sid) {
    const std::wstring sid(client_sid.begin(), client_sid.end());
    PSID parsed = nullptr;
    if (sid.empty() || !ConvertStringSidToSidW(sid.c_str(), &parsed)) {
        return nullptr;
    }
    LocalFree(parsed);
    const std::wstring sddl = L"D:(A;;GA;;;" + sid + L")";
    PSECURITY_DESCRIPTOR psd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &psd, nullptr)) {
        return nullptr;
    }
    return psd;
}

// Reads framed requests and writes framed responses until the client
// disconnects. Returns when the pipe closes (§14.8 disconnect watchdog).
void serviceLoop(HANDLE pipe, DWORD client_pid) {
    if (!verifyConnectingClient(client_pid)) {
        return;
    }

    wire::WinPipeStream stream(pipe);
    WireOutbound outbound(stream);
    DriveWatchService drive_watch;
    Helper helper(client_pid);
    helper.setPushContext(&outbound, &drive_watch);

    wire::FrameAccumulator acc;
    char buf[8192];
    std::string payload;

    for (;;) {
        bool oversize = false;
        if (!acc.next(payload, oversize)) {
            if (oversize) {
                break;
            }
            const wire::StreamChunk chunk = stream.read(buf, sizeof(buf));
            if (!chunk.ok) {
                break;
            }
            acc.append(buf, chunk.len);
            continue;
        }

        proto::WireRequest req;
        if (!req.ParseFromString(payload)) {
            break;
        }

        proto::WireResponse resp;
        resp.set_request_id(req.request_id());
        std::string reply_payload;
        bool response_deferred = false;
        const proto::ErrorInfo err = helper.dispatch(req, reply_payload, response_deferred);
        if (response_deferred) {
            continue;
        }
        *resp.mutable_error() = err;
        if (err.code() == proto::ERROR_NONE) {
            resp.set_payload(reply_payload);
        }

        if (!outbound.sendResponse(resp)) {
            break;
        }
    }

    drive_watch.unsubscribe();
}

} // namespace

int RpiImagerWriterServiceMainWin(int argc, char** argv) {
    const std::wstring pipe_name = pipeNameFromArgs(argc, argv);
    // Only the client's own pipe name: this runs elevated and would
    // otherwise serve under any name it was handed.
    if (pipe_name.rfind(L"\\\\.\\pipe\\rpi-imager-writer-", 0) != 0) {
        return 2;
    }

    PSECURITY_DESCRIPTOR psd =
        createPipeSecurityDescriptor(argValue(argc, argv, "--client-sid"));
    if (psd == nullptr) {
        return 4;
    }
    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = psd;
    sa.bInheritHandle = FALSE;

    HANDLE pipe = wire::createPipeServer(pipe_name, &sa);
    LocalFree(psd);
    if (pipe == INVALID_HANDLE_VALUE) {
        return 3;
    }

    if (wire::connectPipeServer(pipe)) {
        DWORD client_pid = 0;
        if (GetNamedPipeClientProcessId(pipe, &client_pid) && client_pid != 0) {
            serviceLoop(pipe, client_pid);
        }
    }

    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    return 0;
}

} // namespace rpi_imager::writer
