// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#include "service_impl.h"
#include "helper_log.h"
#include "drivelist_linux_helper.h"
#include "usb_device_access.h"
#include "../session_telemetry.h"
#include "../drive_list_rpc.h"
#include "../wire_outbound.h"
#include "../drive_watch_service.h"
#include "../bulk_write_async.h"
#include "../../../drivelist/drivelist.h"
#include "../../../linux/helper_maintenance.h"
#include "../../../linux/elevation_path.h"
#include "../../../aligned_buffer.h"

#include "wire/frame.h"
#include "wire/handshake.h"
#include "wire/protocol.h"
#include "wire/linux_shared_memory.h"
#include "wire/linux_socket_io.h"
#include "wire/linux_socket_stream.h"
#include "proto/imager.pb.h"

#include "linux/file_operations_linux.h"

#include <gnutls/crypto.h>

#include <atomic>
#include <chrono>
#include <sys/stat.h>
#include <cstdio>
#include <climits>
#include <cstdlib>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <cstring>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace proto = rpi_imager::privileged::proto;
namespace wire = rpi_imager::privileged::wire;

namespace rpi_imager::writer {

namespace {

constexpr std::uint32_t kProtocolVersion = wire::kProtocolVersion;
constexpr std::size_t kMaxSyncChunk = 8u * 1024 * 1024;
// Under the client's kHardTimeoutSeconds, so the helper answers first.
constexpr auto kPrepareTimeout = std::chrono::seconds(110);
constexpr int kAcceptTimeoutMs = 30000;

constexpr std::uint64_t kMaxSessionBytesWritten = 64ull * 1024 * 1024 * 1024;

std::uint64_t physicalMemoryBytes() {
    long pages = ::sysconf(_SC_PHYS_PAGES);
    long page_size = ::sysconf(_SC_PAGE_SIZE);
    if (pages <= 0 || page_size <= 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page_size);
}

std::uint64_t maxBulkBufferBytes() {
    constexpr std::uint64_t kFloor = 256ull * 1024 * 1024;
    const std::uint64_t phys = physicalMemoryBytes();
    if (phys == 0) return kFloor;
    // Must fit size_t: the request is narrowed to it after this check, and
    // a 32-bit helper on a 64-bit kernel is told about more RAM than that.
    const std::uint64_t cap = std::numeric_limits<std::size_t>::max() / 8;
    const std::uint64_t third = std::min(phys / 3, cap);
    return third > kFloor ? third : kFloor;
}

proto::ErrorInfo ok() { return proto::ErrorInfo(); }

proto::ErrorInfo fail(proto::ErrorCode code, const std::string& detail) {
    proto::ErrorInfo e;
    e.set_code(code);
    e.set_detail(detail);
    return e;
}

proto::ErrorInfo mapMaintenanceError(linux_maint::Result r, const char* op) {
    switch (r) {
        case linux_maint::Result::Success:
            return ok();
        case linux_maint::Result::InvalidDrive:
            return fail(proto::ERROR_DEVICE_NOT_FOUND,
                        std::string(op) + ": invalid device path");
        case linux_maint::Result::AccessDenied:
            return fail(proto::ERROR_DEVICE_PERMISSION,
                        std::string(op) + ": access denied");
        case linux_maint::Result::Busy:
            return fail(proto::ERROR_DEVICE_BUSY, std::string(op) + ": device busy");
        default:
            return fail(proto::ERROR_UNMOUNT_FAILED,
                        linux_maint::lastDetail().empty()
                            ? std::string(op) + " failed"
                            : linux_maint::lastDetail());
    }
}

proto::ErrorCode mapFileError(FileError e) {
    switch (e) {
        case FileError::kSuccess: return proto::ERROR_NONE;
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
        case FileError::kTimeout: return proto::ERROR_DEVICE_IO;
        default: return proto::ERROR_UNKNOWN;
    }
}

bool isBlockDevicePath(const std::string& p) {
    return p.size() > 5 && p.compare(0, 5, "/dev/") == 0;
}

// The canonical path of a block device under /dev, or empty.
std::string resolvedBlockDevice(const std::string& p) {
    char buf[PATH_MAX];
    if (!::realpath(p.c_str(), buf)) {
        return {};
    }
    const std::string real(buf);
    struct stat st {};
    if (!isBlockDevicePath(real) || ::stat(real.c_str(), &st) != 0 || !S_ISBLK(st.st_mode)) {
        return {};
    }
    return real;
}

class Sha256 {
public:
    bool init() {
        return gnutls_hash_init(&hd_, GNUTLS_DIG_SHA256) == 0;
    }
    bool update(const void* data, std::size_t len) {
        return gnutls_hash(hd_, data, len) == 0;
    }
    bool finish(std::string& out32) {
        unsigned char digest[32] = {0};
        gnutls_hash_output(hd_, digest);
        out32.assign(reinterpret_cast<char*>(digest), sizeof(digest));
        return true;
    }
    ~Sha256() {
        if (hd_) {
            gnutls_hash_deinit(hd_, nullptr);
        }
    }

private:
    gnutls_hash_hd_t hd_ = nullptr;
};

struct Session {
    // Shared with a prepareDevice worker that may outlive the session.
    std::shared_ptr<rpi_imager::LinuxFileOperations> fops;
    // A prepareDevice write that never returned still owns the device.
    bool wedged = false;
    wire::LinuxSharedMemory bulk;
    std::atomic<std::uint64_t> bytes_written{0};
    std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
    SessionTelemetry telemetry;
    SessionBulkWriter bulk_writer;
    // An incremental hash between its begin and finish chunks.
    std::unique_ptr<Sha256> hash;
    std::chrono::steady_clock::duration hash_time{};
};

class Helper {
public:
    void setPushContext(WireOutbound* outbound, DriveWatchService* drive_watch) {
        outbound_ = outbound;
        drive_watch_ = drive_watch;
    }

    proto::ErrorInfo dispatch(const proto::WireRequest& req, std::string& out_payload,
                              bool& response_deferred);
    int pending_fd() const { return pending_fd_; }
    void clearPendingFd() {
        if (pending_fd_owned_ && pending_fd_ >= 0) {
            ::close(pending_fd_);
        }
        pending_fd_ = -1;
        pending_fd_owned_ = false;
    }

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
    proto::ErrorInfo handleOpenUsbDevice(const std::string& payload, std::string& out);

    std::unordered_map<std::uint64_t, Session> sessions_;
    std::uint64_t next_id_ = 1;
    int pending_fd_ = -1;
    // The bulk buffer's fd stays with its session; a USB node is the
    // client's once sent, and is closed here.
    bool pending_fd_owned_ = false;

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
    helperLog("subscribeDrives ok");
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
    helperLog("unsubscribeDrives ok");
    return ok();
}

proto::ErrorInfo Helper::handleOpenSession(const std::string& payload, std::string& out) {
    proto::OpenSessionRequest req;
    if (!req.ParseFromString(payload)) return fail(proto::ERROR_UNKNOWN, "bad OpenSessionRequest");
    if (!isBlockDevicePath(req.device_path())) {
        return fail(proto::ERROR_DEVICE_PERMISSION, "helper only opens /dev/* paths");
    }
    // Resolved and opened by its real name: any user can put a symlink in
    // /dev/shm, and "/dev/../" leaves /dev altogether.
    const std::string path = resolvedBlockDevice(req.device_path());
    if (path.empty()) {
        return fail(proto::ERROR_DEVICE_PERMISSION,
                    "not a block device: " + req.device_path());
    }
    if (const std::string why = linux_maint::systemDiskReason(path); !why.empty()) {
        return fail(proto::ERROR_DEVICE_PERMISSION, "refusing system disk " + path + ": " + why);
    }

    // Built in place: the atomics make Session immovable.
    const std::uint64_t id = next_id_++;
    auto it = sessions_.try_emplace(id).first;
    it->second.fops = std::make_shared<rpi_imager::LinuxFileOperations>();
    const FileError e = it->second.fops->OpenDevice(path);
    if (e != FileError::kSuccess) {
        sessions_.erase(it);
        return fail(mapFileError(e), "OpenDevice failed for " + req.device_path());
    }
    struct stat st {};
    if (::fstat(it->second.fops->GetHandle(), &st) != 0 || !S_ISBLK(st.st_mode)) {
        (void)it->second.fops->Close();
        sessions_.erase(it);
        return fail(proto::ERROR_DEVICE_PERMISSION,
                    "not a block device: " + req.device_path());
    }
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
        return fail(proto::ERROR_UNKNOWN, "mapBulkBuffer: size exceeds RAM-proportional cap");
    }
    if (s->bytes_written.load() >= kMaxSessionBytesWritten) {
        return fail(proto::ERROR_WRITE_FAILED, "mapBulkBuffer: session cap exhausted");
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
        return fail(proto::ERROR_UNKNOWN, "mapBulkBuffer: memfd_create failed");
    }

    pending_fd_ = s->bulk.ownedFd();

    proto::MapBulkBufferReply reply;
    reply.set_section_handle(static_cast<std::uint64_t>(pending_fd_));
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
        return fail(proto::ERROR_WRITE_FAILED, "bulkWrite: bounds check failed");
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
            return fail(proto::ERROR_UNKNOWN, "SHA-256 init failed");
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
    const std::vector<Drivelist::DeviceDescriptor> devices =
        linux_drivelist::listStorageDevices();
    const proto::DriveList list = buildDriveList(devices);
    (void)list.SerializeToString(&out);
    helperLog("listDrives count=" + std::to_string(list.drives_size()));
    return ok();
}

// The block device a maintenance request may act on, or an error. Mounts are
// matched by name prefix, so anything else could reach any mount.
proto::ErrorInfo maintenanceTarget(const std::string& requested, const char* op,
                                   std::string& path) {
    path = resolvedBlockDevice(requested);
    if (path.empty()) {
        return fail(proto::ERROR_DEVICE_NOT_FOUND, std::string(op) + ": not a block device");
    }
    if (const std::string why = linux_maint::systemDiskReason(path); !why.empty()) {
        return fail(proto::ERROR_DEVICE_PERMISSION,
                    std::string(op) + ": refusing system disk " + path + ": " + why);
    }
    return ok();
}

proto::ErrorInfo Helper::handleUnmount(const std::string& payload) {
    proto::PathRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad PathRequest");
    }
    std::string path;
    if (proto::ErrorInfo e = maintenanceTarget(req.device_path(), "unmount", path); e.code()) {
        return e;
    }
    const auto r = linux_maint::unmountDisk(path);
    if (r == linux_maint::Result::Success) {
        helperLog("unmount ok path=" + path);
        return ok();
    }
    proto::ErrorInfo err = mapMaintenanceError(r, "unmount");
    err.set_kernel_errno(linux_maint::lastKernelErrno());
    return err;
}

proto::ErrorInfo Helper::handleEject(const std::string& payload) {
    proto::PathRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad PathRequest");
    }
    std::string path;
    if (proto::ErrorInfo e = maintenanceTarget(req.device_path(), "eject", path); e.code()) {
        return e;
    }
    const auto r = linux_maint::ejectDisk(path);
    if (r == linux_maint::Result::Success) {
        return ok();
    }
    proto::ErrorInfo err;
    switch (r) {
        case linux_maint::Result::InvalidDrive:
            err = fail(proto::ERROR_DEVICE_NOT_FOUND, "eject: invalid device path");
            break;
        case linux_maint::Result::Busy:
            err = fail(proto::ERROR_DEVICE_BUSY, "eject: device busy");
            break;
        default:
            err = fail(proto::ERROR_EJECT_FAILED,
                       linux_maint::lastDetail().empty() ? "eject failed"
                                                         : linux_maint::lastDetail());
            break;
    }
    err.set_kernel_errno(linux_maint::lastKernelErrno());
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

proto::ErrorInfo Helper::handleOpenUsbDevice(const std::string& payload, std::string& out) {
    proto::UsbOpenRequest req;
    if (!req.ParseFromString(payload)) {
        return fail(proto::ERROR_UNKNOWN, "bad UsbOpenRequest");
    }
    auto opened = usb_access::openRaspberryPiUsbDevice(req.bus(), req.address());
    char ids[48];
    std::snprintf(ids, sizeof(ids), "bus=%u addr=%u id=%04x:%04x", req.bus(), req.address(),
                  opened.vendor_id, opened.product_id);
    if (opened.fd < 0) {
        helperLog(std::string("usb open refused ") + ids + ": " + opened.error.detail());
        return opened.error;
    }
    helperLog(std::string("usb open ok ") + ids);
    pending_fd_ = opened.fd;
    pending_fd_owned_ = true;

    proto::UsbDeviceIdentity identity;
    identity.set_vendor_id(opened.vendor_id);
    identity.set_product_id(opened.product_id);
    identity.set_bus(req.bus());
    identity.set_address(req.address());
    (void)identity.SerializeToString(&out);
    return ok();
}

proto::ErrorInfo Helper::dispatch(const proto::WireRequest& req, std::string& out_payload,
                                  bool& response_deferred) {
    response_deferred = false;
    clearPendingFd();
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
        case proto::WIRE_OPEN_SESSION: return handleOpenSession(req.payload(), out_payload);
        case proto::WIRE_QUERY_DEVICE_LIMITS: return handleQueryDeviceLimits(req.payload(), out_payload);
        case proto::WIRE_PREPARE_DEVICE: return handlePrepareDevice(req.payload(), out_payload);
        case proto::WIRE_WRITE_CHUNK: return handleWriteChunk(req.payload(), out_payload);
        case proto::WIRE_READ_CHUNK: return handleReadChunk(req.payload(), out_payload);
        case proto::WIRE_SYNC_DEVICE: return handleSyncDevice(req.payload(), out_payload);
        case proto::WIRE_HASH_DEVICE_SHA256: return handleHashDevice(req.payload(), out_payload);
        case proto::WIRE_CLOSE_SESSION: return handleCloseSession(req.payload(), out_payload);
        case proto::WIRE_MAP_BULK_BUFFER: return handleMapBulkBuffer(req.payload(), out_payload);
        case proto::WIRE_BULK_WRITE:
            return handleBulkWrite(req.request_id(), req.payload(), out_payload,
                                   response_deferred);
        case proto::WIRE_LIST_DRIVES: return handleListDrives(out_payload);
        case proto::WIRE_SUBSCRIBE_DRIVES: return handleSubscribeDrives();
        case proto::WIRE_UNSUBSCRIBE_DRIVES: return handleUnsubscribeDrives();
        case proto::WIRE_UNMOUNT: return handleUnmount(req.payload());
        case proto::WIRE_EJECT: return handleEject(req.payload());
        case proto::WIRE_OPEN_USB_DEVICE: return handleOpenUsbDevice(req.payload(), out_payload);
        default:
            return fail(proto::ERROR_NOT_IMPLEMENTED, "unknown method");
    }
}

std::string socketPathFromArgs(int argc, char** argv) {
    for (int i = 0; i + 1 < argc; ++i) {
        if (std::string(argv[i]) == "--socket") {
            return argv[i + 1];
        }
    }
    return {};
}

bool readExactly(int fd, char* buf, std::size_t len,
                 std::chrono::steady_clock::time_point deadline) {
    std::size_t got = 0;
    while (got < len) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        struct pollfd pfd {fd, POLLIN, 0};
        if (left <= 0 || ::poll(&pfd, 1, static_cast<int>(left)) <= 0) {
            return false;
        }
        const ssize_t n = ::read(fd, buf + got, len - got);
        if (n <= 0) {
            return false;
        }
        got += static_cast<std::size_t>(n);
    }
    return true;
}

bool isLowerHex(const std::string& s) {
    return !s.empty() && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

void serviceLoop(int client_fd, const std::string& token) {
    // Only the process that started pkexec has the token.
    if (!clientPresentsToken(client_fd, token, 10000)) {
        helperLog("rejected client without the session token");
        return;
    }
    helperLog("client authenticated");

    ServeClientLinux(client_fd);
}

} // namespace

std::string elevatedFileFault() {
    const char* invoker = ::getenv("PKEXEC_UID");
    const uid_t uid = invoker ? static_cast<uid_t>(std::strtoul(invoker, nullptr, 10)) : 0;
    // The AppImage runtime sets APPIMAGE itself; pkexec passes none through.
    // Our own executable is then inside its read-only mount, where owners
    // are whatever the image was built with.
    const char* appimage = ::getenv("APPIMAGE");
    return linux_elevation::elevationPathFault(
        appimage && appimage[0] != '\0' ? appimage : "/proc/self/exe", uid);
}

bool isClientSocketPath(const std::string& path) {
    const std::string prefix = wire::kLinuxSocketPrefix;
    return path.size() == prefix.size() + wire::kLinuxSocketSuffixHex
           && path.compare(0, prefix.size(), prefix) == 0
           && isLowerHex(path.substr(prefix.size()));
}

std::string readSessionToken(int fd, int timeout_ms) {
    std::string token(wire::kSessionTokenHex, '\0');
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    if (!readExactly(fd, token.data(), token.size(), deadline) || !isLowerHex(token)) {
        return {};
    }
    return token;
}

bool clientPresentsToken(int fd, const std::string& token, int timeout_ms) {
    if (token.size() != wire::kSessionTokenHex) {
        return false;
    }
    std::string sent(token.size(), '\0');
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    if (!readExactly(fd, sent.data(), sent.size(), deadline)) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < token.size(); ++i) {
        diff |= static_cast<unsigned char>(sent[i] ^ token[i]);
    }
    return diff == 0;
}

void ServeClientLinux(int client_fd) {
    wire::LinuxSocketStream stream(client_fd);
    WireOutbound outbound(stream);
    DriveWatchService drive_watch;
    Helper helper;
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
            const ssize_t got = ::read(client_fd, buf, sizeof(buf));
            if (got <= 0) {
                break;
            }
            acc.append(buf, static_cast<std::size_t>(got));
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

        const bool sends_fd = req.method() == proto::WIRE_MAP_BULK_BUFFER
                              || req.method() == proto::WIRE_OPEN_USB_DEVICE;
        const int pass_fd = (sends_fd && err.code() == proto::ERROR_NONE)
                                ? helper.pending_fd()
                                : -1;
        if (!outbound.sendResponse(resp, pass_fd)) {
            break;
        }
        helper.clearPendingFd();
    }

    drive_watch.unsubscribe();
}

int RpiImagerWriterServiceMainLinux(int argc, char** argv) {
    // Root acts on this path, so only the client's own pattern is accepted:
    // a direct child of sticky /tmp, which nobody else can swap for a link.
    const std::string socket_path = socketPathFromArgs(argc, argv);
    if (!isClientSocketPath(socket_path)) {
        std::fprintf(stderr, "rpi-imager-writer: refusing socket path\n");
        return 2;
    }
    if (const std::string fault = elevatedFileFault(); !fault.empty()) {
        std::fprintf(stderr, "rpi-imager-writer: refusing to run as root: %s\n", fault.c_str());
        helperLog("refused to run: " + fault);
        return 2;
    }
    const std::string token = readSessionToken(STDIN_FILENO, 10000);
    if (token.empty()) {
        std::fprintf(stderr, "rpi-imager-writer: no session token on stdin\n");
        return 2;
    }

    const int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        return 1;
    }

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    if (socket_path.size() >= sizeof(addr.sun_path)) {
        ::close(listen_fd);
        return 1;
    }
    std::strncpy(addr.sun_path, socket_path.c_str(), sizeof(addr.sun_path) - 1);

    // Created 0600, and bind fails if anything is already there.
    const mode_t old_mask = ::umask(0177);
    const int bound = ::bind(listen_fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    ::umask(old_mask);
    if (bound != 0) {
        ::close(listen_fd);
        return 1;
    }
    // pkexec runs us as root, so the socket is root's and the client cannot
    // connect. Hand it to the user who ran pkexec, and to nobody else.
    if (const char* uid = ::getenv("PKEXEC_UID")) {
        if (::lchown(socket_path.c_str(), static_cast<uid_t>(std::strtoul(uid, nullptr, 10)),
                     static_cast<gid_t>(-1)) != 0) {
            ::close(listen_fd);
            ::unlink(socket_path.c_str());
            return 1;
        }
    }
    if (::listen(listen_fd, 1) != 0) {
        ::close(listen_fd);
        return 1;
    }

    // The client connects as soon as pkexec starts us; without a limit a
    // helper whose client died would stay running as root.
    struct pollfd waiting {listen_fd, POLLIN, 0};
    int ready;
    do {
        ready = ::poll(&waiting, 1, kAcceptTimeoutMs);
    } while (ready < 0 && errno == EINTR);
    const int client_fd = ready > 0 ? ::accept(listen_fd, nullptr, nullptr) : -1;
    ::close(listen_fd);
    if (client_fd < 0) {
        helperLog("no client connected");
        ::unlink(socket_path.c_str());
        return 1;
    }

    serviceLoop(client_fd, token);
    ::close(client_fd);
    ::unlink(socket_path.c_str());
    return 0;
}

} // namespace rpi_imager::writer
