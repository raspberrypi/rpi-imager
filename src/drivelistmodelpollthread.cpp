#include "drivelistmodelpollthread.h"
#include <QElapsedTimer>
#include <QDebug>

#ifdef Q_OS_DARWIN
// §5: route block-device enumeration through the privileged helper when
// the macOS XPC backend is in use. Falls back to the in-process
// Drivelist::ListStorageDevices() path if the helper isn't reachable
// or returns an error.
#include "privileged_io_glue.h"
#include "privileged_io/privileged_writer.h"
#include "privileged_io/backends/macos_xpc.h"
#endif
#if defined(Q_OS_WIN) && defined(RPI_IMAGER_ENABLE_WINDOWS_HELPER)
#include "privileged_io_glue.h"
#include "privileged_io/privileged_writer.h"
#include "privileged_io/backends/windows_uac.h"
#endif
#if defined(Q_OS_LINUX) && defined(RPI_IMAGER_ENABLE_LINUX_HELPER)
#include "privileged_io_glue.h"
#include "privileged_io/privileged_writer.h"
#include "privileged_io/backends/linux_polkit.h"
#endif
#ifdef Q_OS_WIN
#include <windows.h>
#endif
#include "rpiboot/rpiboot_scanner.h"
#include "rpiboot/libusb_transport.h"
#include "platformquirks.h"
#include "fastboot/fastboot_protocol.h"
#include <set>
#include <sstream>

#if defined(Q_OS_DARWIN) || \
    (defined(Q_OS_WIN) && defined(RPI_IMAGER_ENABLE_WINDOWS_HELPER)) || \
    (defined(Q_OS_LINUX) && defined(RPI_IMAGER_ENABLE_LINUX_HELPER))
namespace {

bool tryListDevicesFromHelper(std::vector<Drivelist::DeviceDescriptor>& out) {
    auto& w = ::rpi_imager::getProcessPrivilegedWriter();
    using BK = ::rpi_imager::privileged::BackendKind;

    // Listing needs no privilege, so it is no reason to start the helper and
    // raise an elevation prompt; in-process enumeration covers it until a
    // write has started the helper.
    if (!w.helperActive()) {
        return false;
    }

#ifdef Q_OS_DARWIN
    if (w.backend() == BK::MacOSXpc) {
        auto* xpc = dynamic_cast<
            ::rpi_imager::privileged::backends::MacOSXpcBackend*>(&w);
        if (!xpc) {
            return false;
        }
        auto r = xpc->listDevicesNow();
        if (!r.ok) {
            qDebug() << "[drivelist] helper listDevicesNow failed:"
                     << QString::fromStdString(r.error.detail())
                     << "- falling back to in-process enumeration";
            return false;
        }
        out = std::move(r.value);
        return true;
    }
#endif
#if defined(Q_OS_WIN) && defined(RPI_IMAGER_ENABLE_WINDOWS_HELPER)
    if (w.backend() == BK::WindowsUac) {
        auto* uac = dynamic_cast<
            ::rpi_imager::privileged::backends::WindowsUacBackend*>(&w);
        if (!uac) {
            return false;
        }
        auto r = uac->listDevicesNow();
        if (!r.ok) {
            qDebug() << "[drivelist] helper listDevicesNow failed:"
                     << QString::fromStdString(r.error.detail())
                     << "- falling back to in-process enumeration";
            return false;
        }
        out = std::move(r.value);
        return true;
    }
#endif
#if defined(Q_OS_LINUX) && defined(RPI_IMAGER_ENABLE_LINUX_HELPER)
    if (w.backend() == BK::LinuxPolkit) {
        auto* polkit = dynamic_cast<
            ::rpi_imager::privileged::backends::LinuxPolkitBackend*>(&w);
        if (!polkit) {
            return false;
        }
        auto r = polkit->listDevicesNow();
        if (!r.ok) {
            qDebug() << "[drivelist] helper listDevicesNow failed:"
                     << QString::fromStdString(r.error.detail())
                     << "- falling back to in-process enumeration";
            return false;
        }
        out = std::move(r.value);
        return true;
    }
#endif
    return false;
}

bool usesHelperDriveNotifications() {
    auto& w = ::rpi_imager::getProcessPrivilegedWriter();
    using BK = ::rpi_imager::privileged::BackendKind;
    const auto kind = w.backend();
    return kind == BK::MacOSXpc || kind == BK::WindowsUac || kind == BK::LinuxPolkit;
}

// Returns false, without trying, while the helper is not running: subscribing
// would start it, and the elevation prompt with it, before the user has asked
// to write anything. The poll thread retries once a write has started it.
bool trySubscribeToHelperDriveChanges(DriveListModelPollThread* self) {
    auto& w = ::rpi_imager::getProcessPrivilegedWriter();
    if (!w.helperActive()) {
        return false;
    }
    auto r = w.subscribeDrives(
        [self](const ::rpi_imager::privileged::proto::DriveChange&) {
            self->requestImmediateRescan();
        });
    if (!r.ok) {
        qDebug() << "[drivelist] subscribeDrives failed:"
                 << QString::fromStdString(r.error.detail())
                 << "- falling back to pure polling";
    } else {
        qDebug() << "[drivelist] subscribed to helper drive notifications";
    }
    return true;
}

} // namespace
#endif

/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2020 Raspberry Pi Ltd
 */

DriveListModelPollThread::DriveListModelPollThread(QObject *parent)
    : QThread(parent), _terminate(false), _scanMode(ScanMode::Normal)
{
    qRegisterMetaType< std::vector<Drivelist::DeviceDescriptor> >( "std::vector<Drivelist::DeviceDescriptor>" );
}

DriveListModelPollThread::~DriveListModelPollThread()
{
    _terminate = true;
    _modeChanged.wakeAll();  // Wake thread if it's waiting
    if (!wait(2000)) {
        // Thread is stuck (e.g. blocked in libusb_init due to a libusb macOS
        // deadlock).  Force-kill it and wait for it to die — QThread::~QThread()
        // calls qFatal() if the thread is still running when it runs, so we
        // must not return until the OS has confirmed the thread is gone.
        terminate();
        wait();
    }
}

void DriveListModelPollThread::stop()
{
    _terminate = true;
    _modeChanged.wakeAll();  // Wake thread to check terminate flag
#if defined(Q_OS_DARWIN) || \
    (defined(Q_OS_WIN) && defined(RPI_IMAGER_ENABLE_WINDOWS_HELPER)) || \
    (defined(Q_OS_LINUX) && defined(RPI_IMAGER_ENABLE_LINUX_HELPER))
    if (usesHelperDriveNotifications() && _helperSubscriptionTried.exchange(false)) {
        auto& w = ::rpi_imager::getProcessPrivilegedWriter();
        (void)w.unsubscribeDrives();
    }
#endif
}

void DriveListModelPollThread::start()
{
    _terminate = false;
#if defined(Q_OS_DARWIN) || \
    (defined(Q_OS_WIN) && defined(RPI_IMAGER_ENABLE_WINDOWS_HELPER)) || \
    (defined(Q_OS_LINUX) && defined(RPI_IMAGER_ENABLE_LINUX_HELPER))
    if (usesHelperDriveNotifications()) {
        _helperSubscriptionTried = trySubscribeToHelperDriveChanges(this);
    }
#endif
    QThread::start();
}

void DriveListModelPollThread::requestImmediateRescan()
{
    QMutexLocker lock(&_mutex);
    _rescanRequested = true;
    _modeChanged.wakeAll();
}

void DriveListModelPollThread::setScanMode(ScanMode mode)
{
    QMutexLocker lock(&_mutex);
    if (_scanMode != mode) {
        ScanMode oldMode = _scanMode;
        _scanMode = mode;
        
        const char* modeStr = (mode == ScanMode::Normal) ? "Normal" :
                              (mode == ScanMode::Slow) ? "Slow" : "Paused";
        qDebug() << "Drive scan mode changed to:" << modeStr;
        
        // Wake thread if transitioning from paused to active
        if (oldMode == ScanMode::Paused && mode != ScanMode::Paused) {
            _modeChanged.wakeAll();
        }
        
        emit scanModeChanged(mode);
    }
}

DriveListModelPollThread::ScanMode DriveListModelPollThread::scanMode() const
{
    QMutexLocker lock(&_mutex);
    return _scanMode;
}

void DriveListModelPollThread::pause()
{
    setScanMode(ScanMode::Paused);
}

void DriveListModelPollThread::resume()
{
    setScanMode(ScanMode::Normal);
}

void DriveListModelPollThread::setRpibootEnabled(bool enabled)
{
    _rpibootEnabled.store(enabled, std::memory_order_relaxed);
    qDebug() << "Rpiboot scanning" << (enabled ? "enabled" : "disabled");
}

void DriveListModelPollThread::setFastbootScanEnabled(bool enabled)
{
    _fastbootScanEnabled.store(enabled, std::memory_order_relaxed);
    qDebug() << "Fastboot scanning" << (enabled ? "enabled" : "disabled");
}

void DriveListModelPollThread::run()
{
#ifdef Q_OS_WIN
    // Suppress Windows "Insert a disk" / "not accessible" system error dialogs
    // for this thread. Error mode is per-thread, so we set it once at thread start.
    DWORD oldMode;
    if (!SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &oldMode)) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    }
#endif

    QElapsedTimer t1;

    while (!_terminate)
    {
        // Check current scan mode
        ScanMode currentMode;
        {
            QMutexLocker lock(&_mutex);
            currentMode = _scanMode;
        }
        
        if (currentMode == ScanMode::Paused) {
            // Wait until mode changes or we're told to terminate
            QMutexLocker lock(&_mutex);
            while (_scanMode == ScanMode::Paused && !_terminate) {
                _modeChanged.wait(&_mutex, 500);  // Check every 500ms for terminate
            }
            continue;  // Re-check mode after waking
        }
        
        // Perform the scan
        t1.start();

        std::vector<Drivelist::DeviceDescriptor> driveList;
        bool drivelistFromHelper = false;
#if defined(Q_OS_DARWIN) || \
    (defined(Q_OS_WIN) && defined(RPI_IMAGER_ENABLE_WINDOWS_HELPER)) || \
    (defined(Q_OS_LINUX) && defined(RPI_IMAGER_ENABLE_LINUX_HELPER))
        if (usesHelperDriveNotifications() && !_helperSubscriptionTried.load()) {
            _helperSubscriptionTried = trySubscribeToHelperDriveChanges(this);
        }
        if (tryListDevicesFromHelper(driveList)) {
            drivelistFromHelper = true;
        }
#endif
        if (!drivelistFromHelper) {
            driveList = Drivelist::ListStorageDevices();
        }
        if (_rpibootEnabled.load(std::memory_order_relaxed)) {
            auto rpibootDevices = rpiboot::scanRpibootDevices();
            driveList.insert(driveList.end(), rpibootDevices.begin(), rpibootDevices.end());

            const bool lacksDriver = bootDeviceLacksDriver();
            if (lacksDriver && !_bootDeviceLackedDriver)
                emit usbBootDeviceWithoutDriver();
            _bootDeviceLackedDriver = lacksDriver;
        }

        // Fastboot-mode compute modules, if the scan is switched on.
        if (_fastbootScanEnabled.load(std::memory_order_relaxed))
            appendFastbootDevices(driveList);

        emit newDriveList(driveList);
        quint32 elapsed = static_cast<quint32>(t1.elapsed());
        
        // Emit timing event for performance tracking (always, but listeners can filter)
        emit eventDriveListPoll(elapsed);
        
        if (elapsed > 1000)
            qDebug() << "Enumerating drives took a long time:" << elapsed/1000.0 << "seconds";
        
        // Sleep based on current mode. Sleep on the wait condition so
        // a push notification (requestImmediateRescan) or a mode change
        // can short-circuit the wait and re-poll immediately.
        const int sleepMs = (currentMode == ScanMode::Slow) ? 5000 : 1000;
        {
            QMutexLocker lock(&_mutex);
            // If a rescan was requested while we were polling, honour
            // it without waiting at all.
            if (_rescanRequested) {
                _rescanRequested = false;
            } else if (!_terminate && _scanMode != ScanMode::Paused) {
                _modeChanged.wait(&_mutex, sleepMs);
                // The flag is consumed here so the next iteration
                // performs exactly one extra poll, not a flood.
                _rescanRequested = false;
            }
        }
    }
}

// The fastboot half of a scan, lifted out of run()'s loop where it was 150 lines deep.
//
// Enumerates fastboot-mode devices, works out which of them are genuine Pi
// gadgets, and appends the storage they report to the drive list.
std::unique_ptr<rpiboot::IUsbContext> DriveListModelPollThread::makeUsbContext()
{
    try {
        return std::make_unique<rpiboot::LibusbContext>(
            rpiboot::LibusbContext::Elevation::IfHelperRunning);
    } catch (...) {
        // No USB, no permissions. The rest of the drive list is unaffected.
        return nullptr;
    }
}

bool DriveListModelPollThread::bootDeviceLacksDriver()
{
    using rpiboot::ChipGeneration;
    for (const ChipGeneration chip : {ChipGeneration::BCM2836_7, ChipGeneration::BCM2711,
                                      ChipGeneration::BCM2712}) {
        if (PlatformQuirks::isUsbDeviceWithoutDriver(rpiboot::BROADCOM_VID,
                                                     static_cast<quint16>(chip)))
            return true;
    }
    return false;
}

void DriveListModelPollThread::appendFastbootDevices(std::vector<Drivelist::DeviceDescriptor> &driveList)
{
        auto ctxOwned = makeUsbContext();
        if (!ctxOwned)
            return;
        rpiboot::IUsbContext &ctx = *ctxOwned;

        try {
            auto fbDevices = ctx.scanFastbootDevices();

            // Build set of currently-present port path keys
            std::set<std::string> presentKeys;
            for (const auto& dev : fbDevices) {
                std::string ppKey = rpiboot::portPathToString(dev.portPath);
                presentKeys.insert(ppKey);

                // Query new devices not yet in cache
                if (_fastbootCache.find(ppKey) == _fastbootCache.end()) {
                    auto transport = ctx.openDevice(dev);
                    if (!transport || !transport->isOpen())
                        continue;

                    fastboot::FastbootProtocol fb;
                    FastbootDeviceCache cache;
                    cache.fastbootId = std::to_string(dev.busNumber) + ":" + std::to_string(dev.deviceAddress);
                    cache.portPath = dev.portPath;

                    // Positively identify a genuine rpi-fastbootd gadget
                    // before exposing it as a flashable target. The gadget
                    // borrows Google's 18d1:4e40 VID/PID, so a non-Pi
                    // device (e.g. an Android phone in a colliding fastboot
                    // mode) could enumerate identically. identifyRpiFastboot()
                    // checks the authoritative USB interface descriptor
                    // ("fastbootd-provisioner") and falls back to the
                    // RPi-specific block-devices getvar. Only a device that
                    // actually answered and denied it is cached as a
                    // storage-less entry, so it is neither listed as a
                    // target nor re-probed on every tick; a probe that got
                    // no answer is retried instead of being banked.
                    const auto identity = fb.identifyRpiFastboot(*transport);
                    if (identity == fastboot::RpiIdentity::ConfirmedNotPi) {
                        qDebug() << "Fastboot: ignoring non-RPi device at"
                                 << QString::fromStdString(ppKey)
                                 << "(did not identify as rpi-fastbootd)";
                        _fastbootCache[ppKey] = std::move(cache);
                        continue;
                    }
                    if (identity == fastboot::RpiIdentity::Inconclusive) {
                        // The probe got no answer — which is also what a Pi
                        // still starting its gadget looks like. Caching this
                        // would strand a genuine device until it is
                        // unplugged, so skip the tick and re-probe next one.
                        qDebug() << "Fastboot: identity probe inconclusive at"
                                 << QString::fromStdString(ppKey)
                                 << "- will retry on the next scan";
                        continue;
                    }

                    // Query product name
                    auto product = fb.getVar(*transport, "product");
                    cache.productName = product.value_or("Compute Module");

                    // Name the silicon while we have the device open. The
                    // USB PID that identifies a chip generation belongs to
                    // rpiboot mode and is gone by now — the gadget
                    // enumerates on Google's borrowed 18d1:4e40 — so the
                    // board revision code's processor field is what a
                    // fastboot-mode device can be identified from. Without
                    // it the "Connected via USB" annotation on the device
                    // list would drop the moment the gadget took over from
                    // rpiboot, which is exactly when the device is most
                    // definitely connected.
                    auto revProcessor = fb.getVar(*transport, "revision-processor");
                    if (revProcessor) {
                        if (auto gen = rpiboot::chipGenerationFromRevisionProcessor(*revProcessor))
                            cache.chipName = std::string(rpiboot::chipGenerationName(*gen));
                        else
                            qDebug() << "Fastboot: unrecognised revision-processor"
                                     << QString::fromStdString(*revProcessor);
                    }

                    // Query block devices (comma-separated list)
                    auto blockDevStr = fb.getVar(*transport, "block-devices");
                    if (blockDevStr) {
                        // Parse comma-separated list: "mmcblk0,nvme0n1"
                        std::string devList = *blockDevStr;
                        std::istringstream iss(devList);
                        std::string blockDev;
                        while (std::getline(iss, blockDev, ',')) {
                            if (blockDev.empty()) continue;

                            FastbootStorageInfo storInfo;
                            storInfo.blockDevice = blockDev;
                            storInfo.sizeBytes = 0;
                            storInfo.storageType = "unknown";

                            // Query size
                            auto sizeStr = fb.getVar(*transport, "block-device-size:" + blockDev);
                            if (sizeStr) {
                                try {
                                    std::string val = *sizeStr;
                                    if (val.starts_with("0x") || val.starts_with("0X"))
                                        storInfo.sizeBytes = std::stoull(val, nullptr, 16);
                                    else
                                        storInfo.sizeBytes = std::stoull(val);
                                } catch (...) {}
                            }

                            // Query type
                            auto typeStr = fb.getVar(*transport, "block-device-type:" + blockDev);
                            if (typeStr)
                                storInfo.storageType = *typeStr;

                            cache.storage.push_back(std::move(storInfo));
                        }
                    }

                    qDebug() << "Fastboot cache: new device" << QString::fromStdString(ppKey)
                             << "product=" << QString::fromStdString(cache.productName)
                             << "chip=" << QString::fromStdString(cache.chipName)
                             << "storage count=" << cache.storage.size();
                    _fastbootCache[ppKey] = std::move(cache);
                }
            }

            // Remove stale cache entries
            for (auto it = _fastbootCache.begin(); it != _fastbootCache.end(); ) {
                if (presentKeys.find(it->first) == presentKeys.end()) {
                    qDebug() << "Fastboot cache: removing stale" << QString::fromStdString(it->first);
                    it = _fastbootCache.erase(it);
                } else {
                    ++it;
                }
            }

            // Create DeviceDescriptor entries from cached fastboot devices
            for (const auto& [ppKey, cache] : _fastbootCache) {
                for (const auto& stor : cache.storage) {
                    Drivelist::DeviceDescriptor dd;
                    dd.device = "fastboot://" + cache.fastbootId + "/" + stor.blockDevice;
                    dd.size = stor.sizeBytes;
                    dd.isRemovable = true;
                    dd.isUSB = true;
                    dd.isReadOnly = false;
                    dd.isSystem = false;
                    dd.isVirtual = false;

                    // Build description: "CM5 eMMC" / "CM5 NVMe"
                    std::string typeLabel = stor.storageType;
                    if (typeLabel == "emmc") typeLabel = "eMMC";
                    else if (typeLabel == "sd") typeLabel = "SD";
                    else if (typeLabel == "nvme") typeLabel = "NVMe";
                    else if (typeLabel == "usb") typeLabel = "USB";
                    else if (typeLabel == "scsi") typeLabel = "SCSI";
                    dd.description = cache.productName + " " + typeLabel;

                    dd.rpibootChipName = cache.chipName;
                    dd.isFastbootStorage = true;
                    dd.fastbootId = cache.fastbootId;
                    dd.fastbootBlockDevice = stor.blockDevice;
                    dd.fastbootStorageType = stor.storageType;
                    dd.fastbootPortPath = cache.portPath;

                    // Set busType for icon selection
                    if (stor.storageType == "nvme")
                        dd.busType = "NVME";

                    driveList.push_back(std::move(dd));
                }
            }
        } catch (const std::exception& e) {
            qDebug() << "Fastboot scan error:" << e.what();
        } catch (...) {
            // Ignore errors during fastboot scan
        }
}

