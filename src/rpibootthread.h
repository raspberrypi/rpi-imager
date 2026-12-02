/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 *
 * QThread that executes the rpiboot sideload protocol, then detects
 * the resulting fastboot device.
 */

#ifndef RPIBOOTTHREAD_H
#define RPIBOOTTHREAD_H

#include <QThread>

#include <memory>
#include <QString>

#include "rpiboot/rpiboot_types.h"

namespace rpiboot { class IUsbContext; class FirmwareManager; }

namespace rpiboot { struct UsbDeviceInfo; }

class RpibootThread : public QThread
{
    Q_OBJECT
public:
    struct DeviceInfo {
        uint8_t  busNumber = 0;
        uint8_t  deviceAddress = 0;
        uint16_t productId = 0;
        std::vector<uint8_t> portPath;
        rpiboot::ChipGeneration chipGeneration = rpiboot::ChipGeneration::BCM2711;
    };

    explicit RpibootThread(const DeviceInfo& device,
                           rpiboot::SideloadMode mode,
                           QObject* parent = nullptr);
    ~RpibootThread() override;

    void cancel();
    void setCustomFastbootGadget(const QString &path) { _customFastbootGadget = path; }
    void setSignFastbootGadgetKey(const QString &keyPath) { _signFastbootGadgetKey = keyPath; }
    // Match rpi-sb-provisioner's special-reprovision-device: run the SBR
    // phase (re-sign recovery.bin, reuse cached pieeprom) before fastboot.
    void setReprovisionDevice(bool enabled) { _reprovisionDevice = enabled; }

signals:
    void success();
    void error(QString msg);
    void preparationStatusUpdate(QString msg);
    void progressChanged(quint64 current, quint64 total);
    void fastbootDeviceReady(const QString& fastbootId);
    // Emitted just before error() when Windows has no driver for the board.
    void usbDriverMissing();
    void eventFirmwareSetup(quint32 durationMs, bool success, QString metadata);
    void eventRpibootProtocol(quint32 durationMs, bool success, QString metadata);
    void eventFastbootWait(quint32 durationMs, bool success);

protected:
    void run() override;

    void reportOpenFailure(const rpiboot::IUsbContext *ctx, const QString &fallback);

    // The whole sideload sequence talks to the bus through this. Each step
    // used to construct a LibusbContext inline, which is what kept every
    // line below unreachable without a Pi in boot mode on the bus; behind a
    // factory, a test supplies its own bus and drives the sequence.
    virtual std::unique_ptr<rpiboot::IUsbContext> makeUsbContext();

    // Where the firmware comes from. Constructed inline the same way the bus
    // was, so the first thing runPhase() did was reach for the network --
    // which is as far as a test could follow it.
    virtual std::unique_ptr<rpiboot::FirmwareManager> makeFirmwareManager();

    // A gadget with no driver bound can be invisible to the scanner, so a
    // missing driver surfaces as a gadget that never appeared.
    virtual bool fastbootGadgetLacksDriver();
    void reportDriverMissing();

// Protected rather than private for the same reason FastbootFlashThread's
// are: these decide whether a board is about to be reflashed and what is
// sent to it, and every one of them already takes or returns plain data.
// The only thing standing in the way was the access specifier.
protected:
    bool pollForFastbootDevice(std::atomic<bool>& found, QString& fastbootId);
    // SBR equivalent of pollForFastbootDevice: watches for the original
    // rpiboot device returning on the same port path after the EEPROM
    // write + reboot.  `priorDeviceAddress` is the address the device had
    // while file_server was running — a fresh enumeration assigns a
    // different address, which is how we tell "device returned" from
    // "device hasn't disappeared yet".
    bool pollForRpibootReturn(std::atomic<bool>& found, uint8_t priorDeviceAddress);
    bool waitForBootDeviceReEnum(rpiboot::UsbDeviceInfo& outDevice);
    // Virtual so run()'s decision about which phases to run, and in what
    // order, can be checked without running them.
    virtual bool runPhase(rpiboot::SideloadMode mode,
                  QString& fastbootId,
                  QString& bootcodeDiag,
                  QString& fileServeDiag);

// Next-stage device observed by the mode-specific scanner:
//   Fastboot  → fastboot gadget enumerated on the same port path.
//   SBR       → rpiboot device re-enumerated after the recovery reboot.
// Either way, set by the scanner thread and read via the wrappedProgress
// bridge that feeds file_server's cancellation flag.
//
// The one piece of state that is not private, and deliberately: run() will not
// start the fastboot phase unless this is set, so a subclass that substitutes
// runPhase() for the real one -- which is how the phase order is checked
// without a board on the bus -- has no way to say the device came back.
protected:
    std::atomic<bool> _nextStageFound{false};

// The rest stays private. Widening the sequence above is what makes it
// testable; the members it works on are nobody else's business.
private:
    DeviceInfo _device;
    rpiboot::SideloadMode _mode;
    std::atomic<bool> _cancelled{false};
    std::atomic<bool> _stopScanner{false};
    QString _customFastbootGadget;
    QString _signFastbootGadgetKey;
    bool _reprovisionDevice = false;
};

#endif // RPIBOOTTHREAD_H
