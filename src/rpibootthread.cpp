/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 */

#include "rpibootthread.h"
#include "rpiboot/libusb_transport.h"
#include "rpiboot/rpiboot_protocol.h"
#include "rpiboot/firmware_manager.h"
#include "platformquirks.h"

#include <QDebug>
#include <QElapsedTimer>
#include <QThread>

#include <thread>
#include <vector>

RpibootThread::RpibootThread(const DeviceInfo& device,
                               rpiboot::SideloadMode mode,
                               QObject* parent)
    : QThread(parent), _device(device), _mode(mode)
{
}

RpibootThread::~RpibootThread()
{
    cancel();
    if (!wait(10000)) {
        // See FastbootFlashThread::~FastbootFlashThread() for the same pattern.
        // Force-kill if stuck (e.g. libusb macOS deadlock during cleanup).
        qWarning() << "RpibootThread: thread did not finish within 10s after cancel, terminating";
        terminate();
        wait();
    }
}

std::unique_ptr<rpiboot::FirmwareManager> RpibootThread::makeFirmwareManager()
{
    return std::make_unique<rpiboot::FirmwareManager>();
}

void RpibootThread::reportOpenFailure(const rpiboot::IUsbContext *ctx, const QString &fallback)
{
    using Failure = rpiboot::IUsbContext::OpenFailure;
    const Failure why = ctx ? ctx->lastOpenFailure() : Failure::None;
    if (why == Failure::DriverMissing) {
        reportDriverMissing();
    } else if (why == Failure::AccessDenied) {
        emit error(tr("Raspberry Pi Imager was not given permission to use the USB device."));
    } else {
        emit error(fallback);
    }
}

void RpibootThread::reportDriverMissing()
{
    emit usbDriverMissing();
    emit error(tr("The Raspberry Pi USB boot driver is not installed."));
}

bool RpibootThread::fastbootGadgetLacksDriver()
{
    return PlatformQuirks::isUsbDeviceWithoutDriver(rpiboot::FASTBOOT_VID, rpiboot::FASTBOOT_PID);
}

std::unique_ptr<rpiboot::IUsbContext> RpibootThread::makeUsbContext()
{
    // LibusbContext's constructor throws if libusb will not initialise --
    // no permissions, no usbfs. Callers get nullptr and report it rather
    // than the exception escaping into a QThread::run().
    try {
        return std::make_unique<rpiboot::LibusbContext>(
            rpiboot::LibusbContext::Elevation::Allowed);
    } catch (const std::exception &e) {
        qWarning() << "RpibootThread: cannot open the USB bus:" << e.what();
        return nullptr;
    }
}

void RpibootThread::cancel()
{
    _cancelled.store(true);
}

bool RpibootThread::runPhase(rpiboot::SideloadMode mode,
                              QString& fastbootId,
                              QString& bootcodeDiag,
                              QString& fileServeDiag)
{
    using namespace rpiboot;

    emit preparationStatusUpdate(tr("Downloading firmware..."));

    QElapsedTimer phaseTimer;
    phaseTimer.start();

    auto fwMgrOwned = makeFirmwareManager();
    if (!fwMgrOwned) {
        emit error(tr("Failed to obtain rpiboot firmware: %1")
                   .arg(tr("no firmware source available")));
        return false;
    }
    FirmwareManager &fwMgr = *fwMgrOwned;
    if (!_customFastbootGadget.isEmpty())
        fwMgr.setCustomFastbootGadget(_customFastbootGadget.toStdString());
    if (!_signFastbootGadgetKey.isEmpty())
        fwMgr.setSignFastbootGadgetKey(_signFastbootGadgetKey.toStdString());
    auto fwDir = fwMgr.ensureAvailable(mode, _device.chipGeneration,
        [this](uint64_t current, uint64_t total, const std::string& status) {
            emit preparationStatusUpdate(QString::fromStdString(status));
            emit progressChanged(current, total);
        }, _cancelled);

    if (fwDir.empty()) {
        emit eventFirmwareSetup(static_cast<quint32>(phaseTimer.elapsed()), false,
                                QString::fromStdString(fwMgr.lastError()));
        emit error(tr("Failed to obtain rpiboot firmware: %1")
                   .arg(QString::fromStdString(fwMgr.lastError())));
        return false;
    }

    emit eventFirmwareSetup(static_cast<quint32>(phaseTimer.elapsed()), true,
                            QString::fromStdString(fwDir.string()));

    if (_cancelled.load()) return false;

    emit preparationStatusUpdate(tr("Connecting to device..."));

    phaseTimer.restart();

    RpibootProtocol protocol;
    auto progressCb = [this](uint64_t current, uint64_t total, const std::string& status) {
        emit preparationStatusUpdate(QString::fromStdString(status));
        emit progressChanged(current, total);
    };

    bootcodeDiag.clear();
    fileServeDiag.clear();

    UsbDeviceInfo fileServerDevice;
    {
        fileServerDevice.busNumber      = _device.busNumber;
        fileServerDevice.deviceAddress  = _device.deviceAddress;
        fileServerDevice.vendorId       = BROADCOM_VID;
        fileServerDevice.productId      = _device.productId;
        fileServerDevice.portPath       = _device.portPath;
        fileServerDevice.chipGeneration = _device.chipGeneration;

        auto ctx = makeUsbContext();
        if (!ctx) {
            // Every other way out of runPhase() says why. Returning quietly
            // here leaves run() with nothing to emit and the wizard waiting
            // on a device that is never coming.
            emit error(tr("Could not open the USB bus to reach the device. "
                          "On Linux this usually means the application does "
                          "not have permission to access it."));
            return false;
        }
        for (const auto& dev : ctx->scanBootDevices()) {
            bool matches = (!_device.portPath.empty())
                ? (dev.portPath == _device.portPath)
                : (dev.busNumber == _device.busNumber &&
                   dev.deviceAddress == _device.deviceAddress);
            if (matches) {
                fileServerDevice = dev;
                fileServerDevice.chipGeneration = _device.chipGeneration;
                break;
            }
        }
    }

    const bool needsBootcode = (fileServerDevice.serialNumberIndex == 0 ||
                                 fileServerDevice.serialNumberIndex == 3);
    qDebug() << "rpiboot: device serial#" << fileServerDevice.serialNumberIndex
             << "mode" << static_cast<int>(mode)
             << (needsBootcode ? "→ upload bootcode" : "→ skip to file server");

    if (needsBootcode) {
        try {
            auto ctx = makeUsbContext();
            auto transport = ctx ? ctx->openDevice(fileServerDevice) : nullptr;
            if (!transport || !transport->isOpen()) {
                emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), false,
                                          QStringLiteral("Failed to open USB device"));
                reportOpenFailure(ctx.get(), tr("Failed to open USB device"));
                return false;
            }

            bootcodeDiag = transport->initDiagnostics();
            if (!protocol.uploadBootcode(*transport, _device.chipGeneration,
                                          fwDir, progressCb, _cancelled)) {
                emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), false,
                                          QStringLiteral("bc_usb=[%1] %2").arg(bootcodeDiag,
                                          QString::fromStdString(protocol.lastError())));
                if (!_cancelled.load())
                    emit error(tr("rpiboot protocol failed: %1")
                               .arg(QString::fromStdString(protocol.lastError())));
                return false;
            }
        } catch (const std::exception& e) {
            emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), false,
                                      QString::fromUtf8(e.what()));
            emit error(tr("USB error: %1").arg(e.what()));
            return false;
        }

        if (_cancelled.load()) return false;

        emit preparationStatusUpdate(tr("Waiting for device to restart..."));
        if (!waitForBootDeviceReEnum(fileServerDevice))
            return false;
    }

    if (_cancelled.load()) return false;

    _nextStageFound.store(false);
    _stopScanner.store(false);
    const uint8_t priorDeviceAddress = fileServerDevice.deviceAddress;

    std::thread nextStageScanner;
    if (mode == SideloadMode::Fastboot) {
        nextStageScanner = std::thread([this, &fastbootId]() {
            pollForFastbootDevice(_nextStageFound, fastbootId);
        });
    } else if (mode == SideloadMode::SecureBootRecovery) {
        nextStageScanner = std::thread([this, priorDeviceAddress]() {
            pollForRpibootReturn(_nextStageFound, priorDeviceAddress);
        });
    }

    struct ScannerGuard {
        std::thread& thread;
        std::atomic<bool>& stopScanner;
        ~ScannerGuard() {
            if (thread.joinable()) {
                stopScanner.store(true);
                thread.join();
            }
        }
    } scannerGuard{nextStageScanner, _stopScanner};

    {
        bool fileServerOk = false;
        try {
            auto ctx = makeUsbContext();
            auto transport = ctx ? ctx->openDevice(fileServerDevice) : nullptr;
            if (!transport || !transport->isOpen()) {
                emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), false,
                                          QStringLiteral("Failed to open USB device after re-enumeration"));
                reportOpenFailure(ctx.get(), tr("Failed to open USB device after re-enumeration"));
                return false;
            }

            fileServeDiag = transport->initDiagnostics();

            std::atomic<bool> combinedCancel{false};
            auto wrappedProgress = [&](uint64_t current, uint64_t total, const std::string& status) {
                if (_nextStageFound.load() || _cancelled.load())
                    combinedCancel.store(true);
                progressCb(current, total, status);
            };
            fileServerOk = protocol.serveFiles(*transport, _device.chipGeneration, mode,
                                                fwDir, wrappedProgress, combinedCancel);
        } catch (const std::exception& e) {
            if (!_nextStageFound.load()) {
                emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), false,
                                          QString::fromUtf8(e.what()));
                emit error(tr("USB error: %1").arg(e.what()));
                return false;
            }
            fileServerOk = true;
        }

        if (_nextStageFound.load())
            fileServerOk = true;

        if (!fileServerOk) {
            emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), false,
                                      QStringLiteral("fs_usb=[%1] %2").arg(fileServeDiag,
                                      QString::fromStdString(protocol.lastError())));
            if (_cancelled.load())
                return false;
            if (mode == SideloadMode::Fastboot && fastbootGadgetLacksDriver())
                reportDriverMissing();
            else
                emit error(tr("rpiboot protocol failed: %1")
                           .arg(QString::fromStdString(protocol.lastError())));
            return false;
        }
    }

    emit eventRpibootProtocol(static_cast<quint32>(phaseTimer.elapsed()), true,
                              QStringLiteral("chip=%1; mode=%2; bc_usb=[%3]; fs_usb=[%4]")
                                  .arg(static_cast<int>(_device.chipGeneration))
                                  .arg(static_cast<int>(mode))
                                  .arg(bootcodeDiag)
                                  .arg(fileServeDiag));

    if (_cancelled.load())
        return false;

    switch (mode) {
    case SideloadMode::Fastboot:
        if (_nextStageFound.load()) {
            qDebug() << "Fastboot device already detected during file server phase";
        } else {
            emit preparationStatusUpdate(tr("Waiting for fastboot device..."));
            phaseTimer.restart();
        }
        if (nextStageScanner.joinable())
            nextStageScanner.join();

        if (!_nextStageFound.load() && !_cancelled.load()) {
            emit eventFastbootWait(static_cast<quint32>(phaseTimer.elapsed()), false);
            if (fastbootGadgetLacksDriver())
                reportDriverMissing();
            else
                emit error(tr("Timed out waiting for fastboot device to appear."));
            return false;
        }
        // Only when the device actually turned up. Cancelling reaches here
        // too, and recording that as a successful wait put a wait that never
        // completed into the report as one that did.
        if (_nextStageFound.load())
            emit eventFastbootWait(static_cast<quint32>(phaseTimer.elapsed()), true);
        break;

    case SideloadMode::SecureBootRecovery:
        if (_nextStageFound.load())
            qDebug() << "SBR: device re-enumerated into rpiboot post-recovery";
        if (nextStageScanner.joinable())
            nextStageScanner.join();
        break;
    }

    return true;
}

void RpibootThread::run()
{
    using namespace rpiboot;

    std::vector<SideloadMode> phases;
    if (_reprovisionDevice && _device.chipGeneration == ChipGeneration::BCM2712) {
        phases = {SideloadMode::SecureBootRecovery, SideloadMode::Fastboot};
        qDebug() << "rpiboot: special re-provision — SBR then fastboot";
    } else {
        phases = {_mode};
    }

    QString fastbootId;
    QString bootcodeDiag;
    QString fileServeDiag;

    for (size_t i = 0; i < phases.size(); ++i) {
        const auto phase = phases[i];
        if (i > 0) {
            emit preparationStatusUpdate(tr("Re-provisioning complete, starting fastboot..."));
            _nextStageFound.store(false);
        }

        if (!runPhase(phase, fastbootId, bootcodeDiag, fileServeDiag))
            return;

        if (_cancelled.load())
            return;

        // SBR ends by rebooting into rpiboot.  If it never arrived, fastboot
        // has nothing to open.
        if (i + 1 < phases.size() && !_nextStageFound.load()) {
            emit error(tr("Device did not return to rpiboot after the recovery "
                          "reboot, so the fastboot stage cannot start."));
            return;
        }
    }

    const auto finalMode = phases.back();
    if (finalMode == SideloadMode::Fastboot) {
        emit fastbootDeviceReady(fastbootId);
    } else if (finalMode == SideloadMode::SecureBootRecovery) {
        emit success();
    }
}

bool RpibootThread::waitForBootDeviceReEnum(rpiboot::UsbDeviceInfo& outDevice)
{
    using namespace rpiboot;

    auto matchesPort = [this](const UsbDeviceInfo& dev) {
        if (!_device.portPath.empty())
            return dev.portPath == _device.portPath;
        if (_device.busNumber != 0)
            return dev.busNumber == _device.busNumber &&
                   dev.deviceAddress == _device.deviceAddress;
        qWarning() << "rpiboot: no port path or bus info — accepting any Broadcom boot device";
        return true;
    };

    auto pollCtx = makeUsbContext();
    if (!pollCtx) {
        emit error(tr("Could not open the USB bus while waiting for the "
                      "device to reconnect."));
        return false;
    }

    constexpr int DISCONNECT_POLLS = 6;
    for (int i = 0; i < DISCONNECT_POLLS; ++i) {
        if (_cancelled.load()) return false;
        emit preparationStatusUpdate(tr("Waiting for device to disconnect (%1/%2)...")
                                         .arg(i + 1).arg(DISCONNECT_POLLS));
        QThread::msleep(500);

        try {
            auto devices = pollCtx->scanBootDevices();
            bool stillPresent = false;
            for (const auto& dev : devices) {
                if (matchesPort(dev) &&
                    (dev.serialNumberIndex == 0 || dev.serialNumberIndex == 3)) {
                    stillPresent = true;
                    break;
                }
            }
            if (!stillPresent) {
                emit preparationStatusUpdate(tr("Device disconnected, waiting for reconnect..."));
                break;
            }
        } catch (const std::exception& e) {
            qWarning() << "rpiboot: USB scan failed during disconnect wait:" << e.what();
            break;
        }
    }

    if (_cancelled.load()) return false;

    constexpr int RECONNECT_POLLS = 30;
    for (int i = 0; i < RECONNECT_POLLS; ++i) {
        if (_cancelled.load()) return false;

        emit preparationStatusUpdate(tr("Waiting for device to reconnect (%1/%2s)...")
                                         .arg((i + 1) / 2).arg(RECONNECT_POLLS / 2));

        try {
            auto devices = pollCtx->scanBootDevices();
            for (const auto& dev : devices) {
                if (!matchesPort(dev))
                    continue;
                if (dev.serialNumberIndex == 0 || dev.serialNumberIndex == 3)
                    continue;
                qDebug() << "Device re-enumerated at bus" << dev.busNumber
                         << "addr" << dev.deviceAddress
                         << "serialNum#" << dev.serialNumberIndex;
                outDevice = dev;
                return true;
            }
        } catch (const std::exception& e) {
            qWarning() << "rpiboot: USB scan failed during reconnect wait:" << e.what();
        }

        QThread::msleep(500);
    }

    emit error(tr("Timed out waiting for device to re-enumerate after bootcode upload (waited %1s).")
               .arg(RECONNECT_POLLS / 2));
    return false;
}

bool RpibootThread::pollForFastbootDevice(std::atomic<bool>& found, QString& fastbootId)
{
    using namespace rpiboot;

    auto pollCtx = makeUsbContext();
    if (!pollCtx)
        return false;

    constexpr int FB_POLLS = 120;
    for (int attempt = 0; attempt < FB_POLLS; ++attempt) {
        if (_cancelled.load() || _stopScanner.load()) return false;

        QThread::msleep(500);

        try {
            auto devices = pollCtx->scanFastbootDevices();

            for (const auto& dev : devices) {
                if (!_device.portPath.empty() && dev.portPath == _device.portPath) {
                    fastbootId = QStringLiteral("%1:%2")
                        .arg(dev.busNumber)
                        .arg(dev.deviceAddress);
                    qDebug() << "Fastboot device appeared on same port:" << fastbootId;
                    found.store(true);
                    return true;
                }
            }

            if (_device.portPath.empty() && devices.size() == 1) {
                const auto& dev = devices[0];
                fastbootId = QStringLiteral("%1:%2")
                    .arg(dev.busNumber)
                    .arg(dev.deviceAddress);
                qDebug() << "Fastboot device appeared (no port path, sole device):" << fastbootId;
                found.store(true);
                return true;
            } else if (_device.portPath.empty() && devices.size() > 1) {
                qWarning() << "rpiboot: multiple fastboot devices present but no port path"
                           << "— cannot identify which device to use";
            }
        } catch (const std::exception& e) {
            qWarning() << "rpiboot: USB scan failed during fastboot wait:" << e.what();
            continue;
        }
    }

    return false;
}

bool RpibootThread::pollForRpibootReturn(std::atomic<bool>& found,
                                          uint8_t priorDeviceAddress)
{
    using namespace rpiboot;

    auto pollCtx = makeUsbContext();
    if (!pollCtx)
        return false;

    // Report the port's occupant on each change: whether it leaves the bus
    // separates a reboot that returned oddly from one that never happened.
    int lastSeenStage = -2;   // -1 means absent; no device reports that
    // Two misses, not one: the scanner runs beside the file server, and a
    // glitched scan would read as the reboot and cancel it.
    int absentPolls = 0;
    bool sawAbsent = false;

    constexpr int POLLS = 120;
    for (int attempt = 0; attempt < POLLS; ++attempt) {
        if (_cancelled.load() || _stopScanner.load()) return false;

        QThread::msleep(500);

        try {
            auto devices = pollCtx->scanBootDevices();

            int stageNow = -1;
            for (const auto& dev : devices) {
                if (!_device.portPath.empty() && dev.portPath == _device.portPath)
                    stageNow = static_cast<int>(dev.serialNumberIndex);
            }
            if (stageNow != lastSeenStage) {
                if (stageNow < 0)
                    qDebug() << "SBR wait: port" << QString::fromStdString(
                                    rpiboot::portPathToUriField(_device.portPath))
                             << "went away after" << (attempt * 500) << "ms";
                else
                    qDebug() << "SBR wait: port" << QString::fromStdString(
                                    rpiboot::portPathToUriField(_device.portPath))
                             << "present, serial#" << stageNow
                             << "after" << (attempt * 500) << "ms";
                lastSeenStage = stageNow;
            }

            // The reboot is a disappearance then a reappearance; that is all
            // of it.  What returns is the bootloader just written, with the
            // same serial# as before -- only the gap tells them apart.
            if (sawAbsent && stageNow >= 0) {
                for (const auto& dev : devices) {
                    if (_device.portPath.empty() || dev.portPath != _device.portPath)
                        continue;
                    qDebug() << "SBR: device returned on port"
                             << QString::fromStdString(
                                    rpiboot::portPathToUriField(_device.portPath))
                             << "at bus" << dev.busNumber
                             << "addr" << dev.deviceAddress
                             << "serial#" << dev.serialNumberIndex
                             << "(prior addr" << priorDeviceAddress << ")";
                    found.store(true);
                    return true;
                }
            }
            if (stageNow < 0) {
                if (++absentPolls >= 2)
                    sawAbsent = true;
            } else {
                absentPolls = 0;
            }
        } catch (const std::exception& e) {
            qWarning() << "rpiboot: USB scan failed during SBR re-enum wait:" << e.what();
            continue;
        }
    }

    return false;
}
