/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 */

#ifndef FILE_OPERATIONS_H_
#define FILE_OPERATIONS_H_

#include <cstdint>
#include <cstddef>
#include <string>
#include <memory>
#include <functional>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <mutex>
#include <vector>

// Supplies RingBuffer slot memory; see write_buffer_provider.h. Declared at
// global scope to match RingBuffer (which is not namespaced).
class WriteBufferProvider;

namespace rpi_imager {

// Logging callback type - allows Qt layer to capture debug output without Qt dependency
using LogCallback = std::function<void(const std::string&)>;
void SetFileOperationsLogCallback(LogCallback callback);

// Internal helper for platform implementations to log messages
void FileOperationsLog(const std::string& msg);

// Error types for file operations
enum class FileError {
  kSuccess,
  kOpenError,
  kWriteError,
  kReadError,
  kSeekError,
  kSizeError,
  kCloseError,
  kLockError,
  kSyncError,
  kFlushError,
  kCancelled,
  kTimeout  // Device/OS failed to complete I/O within timeout period
};

// Coarse classification of the most recent write error, platform-agnostic.
// Implementations inspect OS-specific state (errno / GetLastError / registry)
// and fold it into one of these categories so callers can render localized
// user-facing messages without leaking platform error codes.
enum class WriteErrorClass {
  kUnknown,
  kAccessDenied,                           // generic permission denial
  kAccessDeniedControlledFolderAccess,     // Windows Defender CFA is blocking writes
  kDiskFull,
  kWriteProtected,
  kMediaError,                             // CRC / sector-not-found / bad media
  kInvalidParameter,
  kIoDeviceError,                          // device disconnected or I/O hardware fault
};

// Thread-safe write latency statistics for async I/O
// Tracks per-write latencies and wall-clock time from first submit to last complete.
// All members are thread-safe and can be updated from async completion callbacks.
class WriteLatencyStats {
 public:
  void recordSubmit() {
    auto now = std::chrono::steady_clock::now();
    auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    
    // Set first_submit_time only on first submission
    int64_t expected = 0;
    first_submit_ns_.compare_exchange_strong(expected, now_ns);
  }
  
  void recordCompletion(std::chrono::steady_clock::time_point submit_time) {
    auto now = std::chrono::steady_clock::now();
    auto latency_us = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now - submit_time).count());
    
    // Update min (lock-free)
    uint64_t current_min = min_us_.load();
    while (latency_us < current_min && 
           !min_us_.compare_exchange_weak(current_min, latency_us)) {}
    
    // Update max (lock-free)
    uint64_t current_max = max_us_.load();
    while (latency_us > current_max && 
           !max_us_.compare_exchange_weak(current_max, latency_us)) {}
    
    sum_us_.fetch_add(latency_us);
    count_.fetch_add(1);
    
    // Update last completion time
    auto now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        now.time_since_epoch()).count();
    last_complete_ns_.store(now_ns);
  }
  
  void reset() {
    min_us_ = UINT64_MAX;
    max_us_ = 0;
    sum_us_ = 0;
    count_ = 0;
    first_submit_ns_ = 0;
    last_complete_ns_ = 0;
  }
  
  void getStats(uint32_t& wallClockMs, uint32_t& writeCount,
                uint32_t& minLatencyUs, uint32_t& maxLatencyUs, 
                uint32_t& avgLatencyUs) const {
    writeCount = count_.load();
    if (writeCount == 0) {
      wallClockMs = minLatencyUs = maxLatencyUs = avgLatencyUs = 0;
      return;
    }
    
    int64_t first_ns = first_submit_ns_.load();
    int64_t last_ns = last_complete_ns_.load();
    if (first_ns > 0 && last_ns > first_ns) {
      wallClockMs = static_cast<uint32_t>((last_ns - first_ns) / 1'000'000);
    } else {
      wallClockMs = 0;
    }
    
    uint64_t min_val = min_us_.load();
    minLatencyUs = (min_val == UINT64_MAX) ? 0 : static_cast<uint32_t>(min_val);
    maxLatencyUs = static_cast<uint32_t>(max_us_.load());
    avgLatencyUs = static_cast<uint32_t>(sum_us_.load() / writeCount);
  }
  
 private:
  std::atomic<uint64_t> min_us_{UINT64_MAX};
  std::atomic<uint64_t> max_us_{0};
  std::atomic<uint64_t> sum_us_{0};
  std::atomic<uint32_t> count_{0};
  std::atomic<int64_t> first_submit_ns_{0};  // nanoseconds since epoch
  std::atomic<int64_t> last_complete_ns_{0}; // nanoseconds since epoch
};

// Abstract interface for platform-specific file operations
class FileOperations {
 public:
  virtual ~FileOperations() = default;

  // Open a file or device for read/write access
  virtual FileError OpenDevice(const std::string& path) = 0;
  
  // Open/create a file for testing purposes
  virtual FileError CreateTestFile(const std::string& path, std::uint64_t size) = 0;
  
  // Write data at a specific offset
  virtual FileError WriteAtOffset(
      std::uint64_t offset,
      const std::uint8_t* data,
      std::size_t size) = 0;
  
  // Get the size of the opened device/file
  virtual FileError GetSize(std::uint64_t& size) = 0;
  
  // Close the current file/device
  virtual FileError Close() = 0;
  
  // Check if a file/device is currently open
  virtual bool IsOpen() const = 0;

  // Streaming I/O operations (for sequential writing like image downloads)
  virtual FileError WriteSequential(const std::uint8_t* data, std::size_t size) = 0;
  virtual FileError ReadSequential(std::uint8_t* data, std::size_t size, std::size_t& bytes_read) = 0;
  
  // ============= Async I/O API =============
  // Async writes allow overlapping I/O latency with data preparation/hashing.
  // This can significantly improve performance on slow media (SD cards over USB).
  //
  // Usage pattern:
  //   1. Call SetAsyncQueueDepth() to enable async mode (default is 1 = sync)
  //   2. Call AsyncWriteSequential() to queue writes without blocking
  //   3. The implementation will block when queue is full
  //   4. Call WaitForPendingWrites() before verification or close
  //
  // Note: Caller must ensure buffers remain valid until write completes!
  
  // Completion callback for async writes
  using AsyncWriteCallback = std::function<void(FileError result, std::size_t bytes_written)>;
  
  // Optional hint: the maximum size of a single sequential write the caller
  // will submit (e.g. the producer's ring-buffer slot size). Backends that
  // pre-map I/O buffers (the macOS helper's shared-memory ring) use this to
  // size their slots to the actual write size instead of assuming a
  // worst-case maximum. No-op by default; safe to ignore. Call before
  // SetAsyncQueueDepth().
  virtual void SetMaxWriteSizeHint(std::size_t bytes) { (void)bytes; }

  // Optionally supply the memory provider for the producer's write ring
  // buffer. A backend that pre-maps device-write memory (the macOS helper's
  // shared-memory bulk ring) can return a provider whose slots live in that
  // memory, letting the producer fill it directly so the write path needs no
  // copy. Returns nullptr by default, in which case the caller uses an
  // aligned-heap provider (unchanged behaviour).
  //
  // Note: a zero-copy provider generally requires the device to be open (a
  // write session established) before the region can be mapped, so callers
  // should create/rebuild the write ring after OpenDevice().
  virtual std::shared_ptr<WriteBufferProvider> CreateWriteBufferProvider() {
    return nullptr;
  }

  // Configure async I/O queue depth (1 = synchronous, >1 = async with that many in-flight)
  // Must be called before writes. Returns false if async I/O is not supported.
  virtual bool SetAsyncQueueDepth(int depth) = 0;
  
  // Get current queue depth setting
  virtual int GetAsyncQueueDepth() const = 0;
  
  // Check if async I/O is supported on this platform
  virtual bool IsAsyncIOSupported() const = 0;
  
  // Queue an async write. May block if queue is full.
  // The buffer must remain valid until the write completes (callback is called or WaitForPendingWrites returns).
  // If callback is null, completion is silent (just check for errors in WaitForPendingWrites).
  // Returns immediately with kSuccess if queued, or error if queueing failed.
  virtual FileError AsyncWriteSequential(const std::uint8_t* data, std::size_t size, 
                                          AsyncWriteCallback callback = nullptr) = 0;
  
  // Get number of writes currently in flight
  virtual int GetPendingWriteCount() const = 0;
  
  // Poll for async write completions without blocking. 
  // This should be called periodically to ensure callbacks fire promptly.
  virtual void PollAsyncCompletions() = 0;
  
  // Wait for all pending async writes to complete. Returns first error encountered, or kSuccess.
  virtual FileError WaitForPendingWrites() = 0;
  
  // Cancel pending async I/O and wake up any blocking waits.
  // After calling this, WaitForPendingWrites and AsyncWriteSequential will return quickly.
  virtual void CancelAsyncIO() = 0;
  
  // Attempt to recover from async I/O stall by switching to sync mode.
  // Cancels pending async writes and replays them synchronously.
  // Returns kSuccess if recovery succeeded, error code otherwise.
  virtual FileError AttemptSyncFallback() = 0;
  
  // Information about a pending async write (for sync fallback)
  struct PendingWriteInfo {
    std::uint64_t offset;
    const std::uint8_t* data;
    std::size_t size;
    AsyncWriteCallback callback;
  };
  
  // Get list of pending async writes, sorted by offset.
  // Used for sync fallback when async I/O stalls.
  virtual std::vector<PendingWriteInfo> GetPendingWritesSorted() const = 0;
  
  // Check if we're in sync fallback mode (async timed out, now using sync)
  //
  // Implemented here rather than left to the platforms, and the only one of
  // these that is: it reads the flag they all set, and no implementation
  // overrides it. Everything around it is pure because a default would be
  // inherited silently by a platform that forgot to write one -- and a
  // WaitForPendingWrites() that answered kSuccess for writes still in flight
  // would report a finished, verified card that had not been written.
  virtual bool IsInSyncFallbackMode() const { return sync_fallback_mode_; }
  
  // Reduce queue depth for recovery (can be called mid-operation)
  // This allows the system to adapt when initial settings prove too aggressive.
  // Pending writes continue, but new writes will wait until pending count drops below new depth.
  virtual void ReduceQueueDepthForRecovery(int newDepth) = 0;
  
  // Drain pending async writes and switch to sync mode.
  // Uses a per-completion stall timeout: if ANY write completes, the timer resets.
  // This allows slow-but-progressing devices to complete without timeout.
  // Returns true if drain succeeded (pending==0), false if stalled (no progress for stallTimeoutSeconds).
  // After this call, IsInSyncFallbackMode() returns true.
  //
  // Implementation pattern (shared by Linux, macOS, Windows implementations):
  //   1. Set sync_fallback_mode_ = true (prevents new async writes)
  //   2. If no pending writes, return true immediately
  //   3. Loop until pending == 0 or stall timeout:
  //      a. Poll for completions (PollAsyncCompletions or platform equivalent)
  //      b. Check if pending count decreased (= progress)
  //      c. If progress, reset stall timer
  //      d. If no progress for stallTimeoutSeconds, return false
  //      e. Brief sleep (100ms) to avoid busy-spin
  //   4. Log success with duration, return true
  //
  // Note: Each platform implements this pattern with platform-specific polling
  // and sleep primitives. The logic is intentionally duplicated rather than
  // abstracted because the abstraction would require exposing pending_writes_
  // and platform-specific sleep/log functions, adding more complexity than saved.
  virtual bool DrainAndSwitchToSync(int stallTimeoutSeconds) = 0;
  
  // Get async I/O timing statistics
  // - wallClockMs: total time from first submit to last completion
  // - writeCount: number of async writes completed
  // - minLatencyUs/maxLatencyUs/avgLatencyUs: per-write latency distribution in microseconds
  virtual void GetAsyncIOStats(uint32_t& wallClockMs, uint32_t& writeCount,
                               uint32_t& minLatencyUs, uint32_t& maxLatencyUs, 
                               uint32_t& avgLatencyUs) const {
    write_latency_stats_.getStats(wallClockMs, writeCount, minLatencyUs, maxLatencyUs, avgLatencyUs);
  }
  
  // Reset async I/O statistics (call before starting a new operation)
  virtual void ResetAsyncIOStats() {
    write_latency_stats_.reset();
  }

  // Zero-copy write observability. For backends that can write directly from
  // caller/producer memory (e.g. the macOS helper's shared-memory ring),
  // reports whether the zero-copy path was used this session and how many
  // async submits took the zero-copy vs the buffer-copy path. Default: the
  // backend has no distinct zero-copy path (engaged=false, counts 0).
  virtual void GetZeroCopyWriteStats(bool& engaged,
                                     std::uint64_t& zeroCopySubmits,
                                     std::uint64_t& copySubmits) const {
    engaged = false;
    zeroCopySubmits = 0;
    copySubmits = 0;
  }

  // Device I/O limits discovered from the storage hardware.
  // Used to size write buffers and async queue depth to match device capabilities.
  // Zero values mean "unknown" — callers should fall back to their own heuristics.
  struct DeviceIOLimits {
    size_t max_transfer_bytes = 0;   // Max single I/O request size in bytes (0 = unknown)
    int suggested_queue_depth = 0;   // Device/bus-informed queue depth limit (0 = unknown)
    // O_DIRECT offsets and lengths must be multiples of this: 4096 on a
    // drive with 4K native sectors (0 = unknown).
    std::uint32_t logical_block_size = 0;

    std::uint32_t blockSizeOr512() const {
      return logical_block_size ? logical_block_size : 512;
    }

    // Cap a requested async pipeline depth using the same 3× device rule as
    // DownloadThread (see #1592). No-op when suggested_queue_depth is unknown.
    int capAsyncQueueDepth(int requested_depth) const {
      if (requested_depth <= 1) {
        return requested_depth;
      }
      int depth = requested_depth;
      if (suggested_queue_depth > 0) {
        const int device_cap = std::max(4, suggested_queue_depth * 3);
        if (device_cap < depth) {
          depth = device_cap;
        }
      }
      return depth;
    }
  };

 protected:
  mutable WriteLatencyStats write_latency_stats_;
  bool sync_fallback_mode_ = false;  // True if async I/O timed out and we fell back to sync
  DeviceIOLimits device_io_limits_;   // Populated during OpenDevice()
  
 public:
  // File positioning for streaming operations
  virtual FileError Seek(std::uint64_t position) = 0;
  virtual std::uint64_t Tell() const = 0;
  
  // Force filesystem sync (for page cache management)
  virtual FileError ForceSync() = 0;
  virtual FileError Flush() = 0;
  
  // Prepare for sequential read (e.g., verification)
  // Invalidates cache and enables read-ahead hints for optimal sequential read performance
  virtual void PrepareForSequentialRead(std::uint64_t offset, std::uint64_t length) = 0;

  // Result of FastVerifySha256.
  //   supported=false  - this implementation has no fast path; caller should
  //                      read the device and hash client-side as before
  //   supported=true,
  //   error=kSuccess   - digest is the 32-byte SHA-256 of (prefix || device range)
  //   supported=true,
  //   error=other      - implementation tried and failed (real I/O error)
  struct FastVerifyResult {
    bool        supported = false;
    FileError   error = FileError::kSuccess;
    std::string digest;  // raw 32-byte SHA-256 on success
  };

  // Helper-side per-session telemetry. macOS XpcFileOperations populates
  // this from the rpi-imager-writer's closeSession reply (§7a); other
  // implementations leave `valid = false`. Read after Close() succeeds.
  struct HelperSessionStats {
    bool          valid = false;
    std::uint64_t bytes_written = 0;
    std::uint64_t duration_ms = 0;
    std::uint32_t write_count = 0;
    std::uint32_t min_write_latency_us = 0;
    std::uint32_t avg_write_latency_us = 0;
    std::uint32_t max_write_latency_us = 0;
    std::uint64_t total_fsync_us = 0;
    std::uint32_t fsync_count = 0;
    std::uint64_t prepare_device_us = 0;
    std::uint64_t hash_device_us = 0;
    // Opening the device and holding its volumes, and the helper's
    // comma-separated breakdown of that time. Empty where not reported.
    std::uint64_t open_device_us = 0;
    std::string open_device_detail;
    // §7a per-write latency histogram. write_latency_bucket_upper_us[i] is the
    // inclusive upper edge (microseconds, final = UINT64_MAX) and
    // write_latency_bucket_counts[i] the sample count for bucket i. Equal
    // length, or both empty when the backend reported no buckets.
    std::vector<std::uint64_t> write_latency_bucket_upper_us;
    std::vector<std::uint64_t> write_latency_bucket_counts;
  };

  // Returns whatever was captured during the most recent Close() (or
  // an unpopulated struct if the platform has no helper-side telemetry).
  // Default returns empty so non-helper backends require no change.
  virtual HelperSessionStats GetLastSessionStats() const { return {}; }

  // Optional fast-path verify: compute SHA-256(prefix || device[offset..offset+length])
  // *inside* the underlying I/O layer so the data never crosses the IPC
  // boundary. Returned digest matches what client-side hashing would
  // produce. Implementations that can't do this (legacy in-process,
  // tests) return `supported = false`; callers must then fall back to
  // the read-and-hash loop in DownloadThread::_verify().
  // `progress` gets the device bytes hashed so far; returning false cancels,
  // with error kCancelled.
  using VerifyProgress = std::function<bool(std::uint64_t)>;
  virtual FastVerifyResult FastVerifySha256(const std::uint8_t* /*prefix*/,
                                              std::size_t /*prefix_len*/,
                                              std::uint64_t /*device_offset*/,
                                              std::uint64_t /*length*/,
                                              const VerifyProgress& /*progress*/ = {}) {
    return {};  // supported=false, default
  }

  // Pre-image scrub: zero the first MB and (optionally) the last MB of the
  // device, then fsync. Returns kSuccess if both succeeded.
  //
  // The default implementation runs the legacy in-process sequence
  // (Seek + WriteSequential + Flush + ForceSync) so platforms with a
  // direct fd path keep their existing behaviour. Implementations whose
  // writes route through a privileged helper (e.g. XpcFileOperations on
  // macOS) override this to delegate the scrub *inside* the helper as a
  // single transaction, which avoids races between the unmount/open/zero
  // sequence and other kernel actors during the prepare window.
  //
  // `device_size` is the total device length in bytes, as returned by
  // GetSize(); used to locate the last MB.
  // `zero_last_mb=false` skips the end-of-device scrub (used when callers
  // suspect counterfeit media).
  //
  // After this call the file position is reset to 0.
  virtual FileError PrepareDevice(std::uint64_t device_size,
                                    bool zero_last_mb = true);
  
  // Get platform-specific file handle (for compatibility with existing code)
  virtual int GetHandle() const = 0;

  // Get the last platform-specific error code (Windows error code, errno on Unix)
  virtual int GetLastErrorCode() const = 0;

  // Whether a failed OpenDevice() on this path is worth trying again shortly.
  //
  // Windows can hold a physical drive for a few seconds after a dismount or a
  // partition-table rewrite -- Explorer, the indexer or an AV re-scanning it --
  // so an open that is refused there may well succeed on the next attempt. An
  // ordinary file that refuses an open will refuse it again, and every other
  // platform opens the device without this dance.
  //
  // The question lives here rather than in the caller because answering it
  // needs to know what the path is, which is platform knowledge: the caller
  // used to decide by testing Windows error codes directly, and retried a
  // permanently unwritable file for sixty-four seconds before giving up.
  virtual bool OpenFailureMayBeTransient(const std::string& path) const
  {
    (void)path;
    return false;
  }

  // Classify the last write error into a platform-agnostic category so callers
  // can render localized user messages. The default maps everything to
  // kUnknown; platform implementations override to inspect OS state.
  virtual WriteErrorClass ClassifyLastWriteError() const = 0;

  // Check if direct I/O (bypassing page cache) is enabled
  virtual bool IsDirectIOEnabled() const = 0;
  
  // Enable or disable direct I/O (bypassing page cache)
  // Must be called after OpenDevice(). Some platforms may not support disabling after open.
  // Returns kSuccess if the change was applied, or an error if not supported/failed.
  virtual FileError SetDirectIOEnabled(bool enabled) = 0;
  
  // Get direct I/O attempt details (for performance logging)
  // Returns: attempted (bool), succeeded (bool), error_code (int), error_message (string)
  struct DirectIOInfo {
      bool attempted = false;      // Did we try to enable direct I/O?
      bool succeeded = false;      // Did it succeed?
      bool currently_enabled = false; // Is direct I/O currently active? (should match succeeded)
      int error_code = 0;          // Platform error code if failed
      std::string error_message;   // Human-readable error description
  };
  virtual DirectIOInfo GetDirectIOInfo() const = 0;

  // Get device I/O limits discovered during OpenDevice().
  const DeviceIOLimits& GetDeviceIOLimits() const { return device_io_limits_; }

  // Query device I/O limits from a device path without requiring an open handle.
  // On Linux, reads sysfs. On Windows, opens briefly read-only. On macOS, returns defaults
  // (macOS limits are populated post-open via ioctl in OpenDevice instead).
  static DeviceIOLimits QueryDeviceIOLimits(const std::string& path);

  // Factory method to create platform-specific implementation
  static std::unique_ptr<FileOperations> Create();

  // The platform implementation without the privileged helper, for regular
  // files: the helpers only open devices.
  static std::unique_ptr<FileOperations> CreateInProcess();
};

// The write buffer a device will actually take in one request.
//
// A buffer larger than the device's maximum transfer is split by the OS into
// sub-requests, which piles on the queue pressure the split was meant to
// avoid (#1592). The cap is aligned down to a page because the write is made
// with FILE_FLAG_NO_BUFFERING on Windows and O_DIRECT on Linux, and both
// refuse a length that is not a multiple of the page size -- so an unaligned
// cap trades a slow write for one that does not happen.
//
// Answers the hint unchanged when there is nothing to cap to, when the device
// can take more than was asked for, or when its maximum is under a page and
// aligning down would leave nothing.
inline std::size_t CapWriteBufferToDevice(std::size_t hint,
                                          std::size_t maxTransferBytes,
                                          std::size_t pageSize)
{
    if (maxTransferBytes == 0 || maxTransferBytes >= hint)
        return hint;
    if (pageSize == 0)
        return hint;

    const std::size_t aligned = (maxTransferBytes / pageSize) * pageSize;
    if (aligned < pageSize)
        return hint;
    return aligned;
}

} // namespace rpi_imager

#endif // FILE_OPERATIONS_H_ 