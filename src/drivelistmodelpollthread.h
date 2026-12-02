#ifndef DRIVELISTMODELPOLLTHREAD_H
#define DRIVELISTMODELPOLLTHREAD_H

/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2020 Raspberry Pi Ltd
 */

#include <atomic>
#include <map>
#include <QThread>

#include <memory>

namespace rpiboot { class IUsbContext; }
#include <QMutex>
#include <QWaitCondition>
#include "drivelist/drivelist.h"

/**
 * @brief Background thread for polling available storage devices
 * 
 * Supports adaptive scanning behavior:
 * - Normal mode: Scans every 1 second (for device selection UI)
 * - Paused mode: No scanning (during write operations to avoid contention)
 * - Slow mode: Scans every 5 seconds (during final stages, minimal UI updates)
 * 
 * Pausing scanning during write operations prevents:
 * - I/O contention on the target device
 * - Device lock conflicts on Windows
 * - Unnecessary CPU/disk activity during critical operations
 */
class DriveListModelPollThread : public QThread
{
    Q_OBJECT
public:
    /**
     * @brief Scanning mode for adaptive behavior
     */
    enum class ScanMode {
        Normal,     ///< Scan every 1 second (default, for UI)
        Slow,       ///< Scan every 5 seconds (low priority)
        Paused      ///< No scanning (during write/verify operations)
    };

    DriveListModelPollThread(QObject *parent = nullptr);
    ~DriveListModelPollThread();
    void start();
    void stop();
    
    /**
     * @brief Set the scanning mode
     * 
     * Thread-safe. Takes effect on next poll cycle.
     * 
     * @param mode New scanning mode
     */
    void setScanMode(ScanMode mode);
    
    /**
     * @brief Get current scanning mode
     * @return Current mode
     */
    ScanMode scanMode() const;

    /**
     * @brief Whether fastboot storage devices are being scanned for
     *
     * Turned on once a board has been bootstrapped into fastboot mode, so
     * the poll finds the storage it now exposes.
     */
    bool fastbootScanEnabled() const { return _fastbootScanEnabled.load(); }
    
    /**
     * @brief Convenience method to pause scanning
     * 
     * Equivalent to setScanMode(ScanMode::Paused)
     */
    void pause();

    /**
     * @brief Convenience method to resume normal scanning
     *
     * Equivalent to setScanMode(ScanMode::Normal)
     */
    void resume();

    /**
     * @brief Enable or disable rpiboot device scanning
     *
     * Thread-safe. When disabled, rpiboot devices will not appear in the drive list.
     */
    void setRpibootEnabled(bool enabled);

    /**
     * @brief Enable or disable fastboot device scanning
     *
     * Thread-safe. When enabled, the poll thread queries fastboot-mode devices
     * for their block devices and includes them in the drive list.
     */
    void setFastbootScanEnabled(bool enabled);

    /**
     * @brief Wake the poll loop immediately to refresh the drive list.
     *
     * Thread-safe. Used by the privileged-helper drive-change subscription
     * on macOS to deliver "push" updates - the helper notifies us that
     * DiskArbitration saw an appearance/disappearance, and we respond
     * by short-circuiting the next sleep so the device picker updates
     * within milliseconds instead of within the polling cadence.
     */
    void requestImmediateRescan();

protected:
    std::atomic<bool> _terminate;
    std::atomic<bool> _rpibootEnabled{false};
    std::atomic<bool> _fastbootScanEnabled{false};
    // Set once a subscription to helper drive notifications has been tried,
    // which waits for the helper to be running (see helperActive()).
    std::atomic<bool> _helperSubscriptionTried{false};
    ScanMode _scanMode;
    mutable QMutex _mutex;
    QWaitCondition _modeChanged;
    bool _rescanRequested = false;  // set by requestImmediateRescan, read inside _mutex
    // Poll thread only. A board stays driverless for every poll it is
    // plugged in, so only the change is reported.
    bool _bootDeviceLackedDriver = false;

    // Fastboot device cache — lives on poll thread, no mutex needed
    struct FastbootStorageInfo {
        std::string blockDevice;
        uint64_t sizeBytes;
        std::string storageType;
    };
    struct FastbootDeviceCache {
        std::string fastbootId;    // "bus:addr"
        std::string productName;
        std::string chipName;      // e.g. "BCM2712"; empty if the gadget didn't say
        std::vector<uint8_t> portPath;
        std::vector<FastbootStorageInfo> storage;
    };
    std::map<std::string, FastbootDeviceCache> _fastbootCache; // key = port path string

    virtual void run() override;

    // Where the USB bus comes from. Behind a factory so the fastboot scan
    // can be driven against a bus a test describes -- the identification
    // below decides whether a device is offered as somewhere to write.
    virtual std::unique_ptr<rpiboot::IUsbContext> makeUsbContext();
    virtual bool bootDeviceLacksDriver();

    // The fastboot half of a scan: enumerate, identify, cache, and append
    // whatever storage the genuine Pi gadgets report.
    void appendFastbootDevices(std::vector<Drivelist::DeviceDescriptor> &driveList);

signals:
    void newDriveList(std::vector<Drivelist::DeviceDescriptor> list);
    
    /**
     * @brief Emitted when scan mode changes
     * @param mode New scan mode
     */
    void scanModeChanged(ScanMode mode);
    
    /**
     * @brief Emitted after each drive enumeration with timing
     * @param durationMs Time taken for drive enumeration
     */
    void eventDriveListPoll(quint32 durationMs);

    // A board in USB boot mode is connected with no driver bound. libusb on
    // Windows does not list such a board, so it never joins the drive list.
    void usbBootDeviceWithoutDriver();
};

#endif // DRIVELISTMODELPOLLTHREAD_H
