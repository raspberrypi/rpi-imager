/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2020 Raspberry Pi Ltd
 */

#include "drivelistmodel.h"
#include "rpiboot/rpiboot_types.h"
#include "config.h"
#include "drivelist/drivelist.h"
#include "rpiboot/rpiboot_scanner.h"
#include <QSet>
#include <QDebug>
#include <iterator>

DriveListModel::DriveListModel(QObject *parent)
    : QAbstractListModel(parent)
{
    _rolenames = {
        {deviceRole, "device"},
        {descriptionRole, "description"},
        {sizeRole, "size"},
        {isUsbRole, "isUsb"},
        {isScsiRole, "isScsi"},
        {isReadOnlyRole, "isReadOnly"},
        {isSystemRole, "isSystem"},
        {mountpointsRole, "mountpoints"},
        {childDevicesRole, "childDevices"},
        {isRpibootRole, "isRpiboot"},
        {isFastbootStorageRole, "isFastbootStorage"},
        {fastbootBlockDeviceRole, "fastbootBlockDevice"},
        {fastbootStorageTypeRole, "fastbootStorageType"}
    };

    // Enumerate drives in separate thread, but process results in UI thread
    connect(&_thread, &DriveListModelPollThread::newDriveList,
            this, &DriveListModel::onPolledDriveList);
    
    // Forward performance event signal
    connect(&_thread, &DriveListModelPollThread::eventDriveListPoll,
            this, &DriveListModel::eventDriveListPoll);
    connect(&_thread, &DriveListModelPollThread::usbBootDeviceWithoutDriver,
            this, &DriveListModel::usbBootDeviceWithoutDriver);
}

int DriveListModel::rowCount(const QModelIndex &parent) const
{
    Q_UNUSED(parent)
    return _drivelist.count();
}

QHash<int, QByteArray> DriveListModel::roleNames() const
{
    return _rolenames;
}

QVariant DriveListModel::data(const QModelIndex &index, int role) const
{
    int row = index.row();
    if (row < 0 || row >= _drivelist.count())
        return QVariant();

    QByteArray propertyName = _rolenames.value(role);
    if (propertyName.isEmpty())
        return QVariant();
    else {
        auto it = _drivelist.cbegin();
        std::advance(it, row);
        return it.value()->property(propertyName);
    }
}

void DriveListModel::processDriveList(std::vector<Drivelist::DeviceDescriptor> l)
{
    // Check for enumeration error sentinel
    // If present, emit error signal and don't process further
    // The sentinel has device == "__error__" and error contains the message
    if (!l.empty() && l[0].device == "__error__") {
        QString errorMsg = QString::fromStdString(l[0].error);
        if (_lastError != errorMsg) {
            _lastError = errorMsg;
            qWarning() << "Drive enumeration failed:" << errorMsg;
            emit lastErrorChanged();        // For Q_PROPERTY binding
            emit enumerationError(errorMsg); // For QML signal handler
        }
        // Don't clear the existing drive list - keep showing what we had
        // This prevents UI flicker during transient errors
        return;
    }
    
    // Clear any previous error since enumeration succeeded
    if (!_lastError.isEmpty()) {
        _lastError.clear();
        emit lastErrorChanged();         // For Q_PROPERTY binding
        emit enumerationError(QString()); // For QML signal handler (empty = cleared)
    }
    
    QSet<QString> drivesInNewList;
    QSet<QString> rpibootInThisPoll;  // separate tracking for naked rpiboot devices

    // First pass: collect all valid drives from the new list
    // We need to do this before modifications to correctly calculate row indices
    struct NewDriveInfo {
        QString key;
        QString device;
        QString description;
        quint64 size;
        bool isUSB;
        bool isScsi;
        bool isReadOnly;
        bool isSystem;
        QStringList mountpoints;
        QStringList childDevices;
        bool isRpiboot = false;
        bool isFastbootStorage = false;
        QString fastbootBlockDevice;
        QString fastbootStorageType;
    };
    QList<NewDriveInfo> drivesToAdd;
    QList<NewDriveInfo> drivesToUpdate;

    for (const auto &i : l)
    {
        // Convert STL vector<string> to Qt QStringList
        QStringList mountpoints;
        for (const auto &s : i.mountpoints)
        {
            mountpoints.append(QString::fromStdString(s));
        }

        // Should already be caught by isSystem variable, but just in case...
        if (mountpoints.contains("/") || mountpoints.contains("C://"))
            continue;

        bool isRpibootDevice = i.isRpiboot;
        bool isFastbootStorage = i.isFastbootStorage;

        // Naked rpiboot devices aren't user-selectable storage — they're just
        // a device-state we react to by triggering auto-bootstrap.  Track
        // them in a separate set so we still:
        //   - emit rpibootDeviceDetected exactly once per new device
        //   - keep them out of _drivelist (and therefore out of the QML
        //     storage selection list, where a "Compute Module 5 / SD" entry
        //     with no actual block device is just confusing UX)
        // We continue past this entry without touching drivesInNewList /
        // drivesToAdd / _drivelist.
        if (isRpibootDevice) {
            QString devUri = QString::fromStdString(i.device);
            rpibootInThisPoll.insert(devUri);
            if (!_seenRpibootDevices.contains(devUri)) {
                QList<uint8_t> portPath(i.usbPortPath.begin(), i.usbPortPath.end());
                // rpiboot://bus:addr:port.path:pid -- see rpiboot_types.h
                const rpiboot::DeviceUri parsedUri =
                    rpiboot::parseDeviceUri(devUri.toStdString());
                const uint8_t bus = parsedUri.busNumber;
                const uint8_t addr = parsedUri.deviceAddress;
                emit rpibootDeviceDetected(devUri, bus, addr, portPath, i.rpibootPid);
            }
            continue;
        }

        // Skip zero-sized devices (but not fastboot devices, which can be
        // valid storage targets even when their reported size is 0)
        if (i.size == 0 && !isFastbootStorage)
            continue;

        // Filter virtual devices (loop devices, APFS volumes, VHDs, Storage Spaces).
        // Read-only and system virtual devices are always hidden.
        // On macOS/Windows, also require removable/ejectable — isSystem detection
        // can miss edge cases (e.g., APFS on non-ejectable external enclosures,
        // non-system Storage Spaces pools).
        // On Linux, isSystem is set by explicit mountpoint checks (/, /usr, /var,
        // /home, /boot, /snap/*) which is sufficient — and loop devices created
        // via losetup are never removable, so requiring it would hide them.
        if (i.isVirtual) {
            if (i.isReadOnly || i.isSystem)
                continue;
#ifndef Q_OS_LINUX
            if (!i.isRemovable)
                continue;
#endif
        }

        QString deviceNamePlusSize = QString::fromStdString(i.uniqueKey());
        drivesInNewList.insert(deviceNamePlusSize);

        // Mark virtual disks as system drives to trigger confirmation dialog
        const bool isSystemOverride = i.isSystem || i.isVirtual;

        // Treat NVMe drives like SCSI for icon purposes
        QString busType = QString::fromStdString(i.busType);
        QString devicePath = QString::fromStdString(i.device);
        bool isNvme = (busType.compare("NVME", Qt::CaseInsensitive) == 0) || devicePath.startsWith("/dev/nvme");
        bool isScsiForIcon = i.isSCSI || isNvme;

        // Convert child devices (APFS volumes on macOS) to QStringList
        QStringList childDevices;
        for (const auto &s : i.childDevices)
        {
            childDevices.append(QString::fromStdString(s));
        }

        NewDriveInfo info;
        info.key = deviceNamePlusSize;
        info.device = QString::fromStdString(i.device);
        info.description = QString::fromStdString(i.description);
        info.size = i.size;
        info.isUSB = i.isUSB;
        info.isScsi = isScsiForIcon;
        info.isReadOnly = i.isReadOnly;
        info.isSystem = isSystemOverride;
        info.mountpoints = mountpoints;
        info.childDevices = childDevices;
        info.isRpiboot = isRpibootDevice;
        info.isFastbootStorage = isFastbootStorage;
        info.fastbootBlockDevice = QString::fromStdString(i.fastbootBlockDevice);
        info.fastbootStorageType = QString::fromStdString(i.fastbootStorageType);

        // The key is the device and its size, so a drive that gains or loses
        // a drive letter keeps its row; only its details move.
        const DriveListItem *listed = _drivelist.value(deviceNamePlusSize);
        if (!listed)
            drivesToAdd.append(info);
        else if (listed->property("mountpoints").toStringList() != info.mountpoints
                 || listed->property("description").toString() != info.description
                 || listed->property("isReadOnly").toBool() != info.isReadOnly
                 || listed->property("isSystem").toBool() != info.isSystem
                 || listed->property("childDevices").toStringList() != info.childDevices)
            drivesToUpdate.append(info);
    }

    // Update the rpiboot tracking set so disappeared devices can re-fire
    // rpibootDeviceDetected if they reconnect later (e.g. user reseats USB).
    _seenRpibootDevices = rpibootInThisPoll;

    // Remove drives that are no longer present (iterate in reverse to maintain valid indices)
    QStringList drivesInOldList = _drivelist.keys();
    for (int i = drivesInOldList.size() - 1; i >= 0; --i)
    {
        const QString &key = drivesInOldList.at(i);
        if (!drivesInNewList.contains(key))
        {
            // Find the row index for this key
            int row = _drivelist.keys().indexOf(key);
            if (row >= 0)
            {
                QString devicePath = _drivelist.value(key)->property("device").toString();
                qDebug() << "Drive removed:" << devicePath;

                beginRemoveRows(QModelIndex(), row, row);
                _drivelist.value(key)->deleteLater();
                _drivelist.remove(key);
                endRemoveRows();

                // Emit signal for this specific device removal
                emit deviceRemoved(devicePath);
            }
        }
    }

    // Add new drives
    for (const auto &info : drivesToAdd)
    {
        // Calculate the row index where this key will be inserted
        // QMap is sorted, so we need to find where this key fits
        int row = 0;
        for (auto it = _drivelist.constBegin(); it != _drivelist.constEnd(); ++it)
        {
            if (it.key() >= info.key)
                break;
            ++row;
        }

        beginInsertRows(QModelIndex(), row, row);
        _drivelist[info.key] = new DriveListItem(
            info.device, info.description, info.size,
            info.isUSB, info.isScsi, info.isReadOnly, info.isSystem,
            info.mountpoints, info.childDevices,
            info.isRpiboot,
            info.isFastbootStorage, info.fastbootBlockDevice, info.fastbootStorageType,
            this);
        endInsertRows();

        qDebug() << "Drive added:" << info.device;
    }

    for (const auto &info : drivesToUpdate)
    {
        const int row = static_cast<int>(std::distance(_drivelist.begin(), _drivelist.find(info.key)));
        _drivelist.value(info.key)->deleteLater();
        _drivelist[info.key] = new DriveListItem(
            info.device, info.description, info.size,
            info.isUSB, info.isScsi, info.isReadOnly, info.isSystem,
            info.mountpoints, info.childDevices,
            info.isRpiboot,
            info.isFastbootStorage, info.fastbootBlockDevice, info.fastbootStorageType,
            this);
        emit dataChanged(index(row), index(row));
    }

    // Update the per-port chip map and notify if the set of connected chips
    // changed.  Both device states a Pi passes through under imager's control
    // name their silicon — rpiboot from the USB PID, fastboot from the
    // gadget's revision-processor — and the map is keyed on the USB port path
    // so the two are recognised as one device rather than as one appearing as
    // the other disappears.
    QSet<QString> portsThisPoll;
    for (const auto &i : l) {
        if (!i.isRpiboot && !i.isFastbootStorage)
            continue;

        const auto &portPath = i.isRpiboot ? i.usbPortPath : i.fastbootPortPath;
        const QString port = QString::fromStdString(rpiboot::portPathToString(portPath));
        portsThisPoll.insert(port);
        if (!i.rpibootChipName.empty())
            _chipByPort[port] = QString::fromStdString(i.rpibootChipName);
    }

    // Forget the ports that are gone.  A port whose device is mid-bootstrap is
    // kept: it is off the bus while the gadget boots, and dropping it there is
    // what makes the annotation blink.  Seeing the port again ends the hold —
    // by then whichever mode it came back in has named the chip itself.
    for (auto it = _chipByPort.begin(); it != _chipByPort.end(); ) {
        if (portsThisPoll.contains(it.key())) {
            _bootstrapPorts.remove(it.key());
            ++it;
            continue;
        }
        auto hold = _bootstrapPorts.find(it.key());
        if (hold != _bootstrapPorts.end() && --hold.value() > 0) {
            ++it;
            continue;
        }
        if (hold != _bootstrapPorts.end())
            _bootstrapPorts.erase(hold);
        it = _chipByPort.erase(it);
    }

    QStringList newChips;
    for (const auto &chip : _chipByPort) {
        if (!newChips.contains(chip))
            newChips.append(chip);
    }
    newChips.sort();
    if (newChips != _connectedRpibootChips) {
        _connectedRpibootChips = newChips;
        emit connectedRpibootChipsChanged(_connectedRpibootChips);
    }
}

void DriveListModel::onPolledDriveList(std::vector<Drivelist::DeviceDescriptor> l)
{
    if (!_polling)
        return;
    processDriveList(std::move(l));
}

void DriveListModel::setBootstrapInFlight(const QString &portPathKey, bool inFlight)
{
    if (inFlight)
        _bootstrapPorts[portPathKey] = kBootstrapHoldPolls;
    else
        _bootstrapPorts.remove(portPathKey);
}

void DriveListModel::startPolling()
{
    _polling = true;
    _thread.start();
}

void DriveListModel::stopPolling()
{
    _polling = false;
    _thread.stop();
}

void DriveListModel::pausePolling()
{
    _thread.pause();
}

void DriveListModel::resumePolling()
{
    _thread.resume();
}

void DriveListModel::setSlowPolling()
{
    _thread.setScanMode(DriveListModelPollThread::ScanMode::Slow);
}

void DriveListModel::setRpibootEnabled(bool enabled)
{
    _thread.setRpibootEnabled(enabled);
}

void DriveListModel::setFastbootScanEnabled(bool enabled)
{
    _thread.setFastbootScanEnabled(enabled);
}