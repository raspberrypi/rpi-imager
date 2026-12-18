/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2020 Raspberry Pi Ltd
 */

#include "driveformatthread.h"
#include "drivelist/drivelist.h"
#include "disk_formatter.h"
#include "platformquirks.h"
#include "privileged_io_glue.h"
#include "privileged_io/privileged_writer.h"
#include "helper_failure_text.h"
#include <QDebug>
#include <QProcess>
#include <QTemporaryFile>
#include <QElapsedTimer>

#ifdef Q_OS_LINUX
#include <unistd.h>
#endif

#ifdef Q_OS_WIN
#include <windows.h>
#include <regex>
#include <chrono>
#include "windows/diskpart_util.h"
#endif

DriveFormatThread::DriveFormatThread(const QByteArray &device, QObject *parent)
    : QThread(parent), _device(device)
{

}

DriveFormatThread::~DriveFormatThread()
{
    wait();
}

std::uint64_t DriveFormatThread::getDeviceSize(const QByteArray &device)
{
    auto driveList = Drivelist::ListStorageDevices();
    for (const auto &drive : driveList) {
        if (QByteArray::fromStdString(drive.device) == device) {
            return drive.size;
        }
    }
    
    qDebug() << "Warning: Could not find device size for" << device << ", using default";
    return 64ULL * 1024 * 1024 * 1024;  // Default to 64GB if not found
}

void DriveFormatThread::run()
{
#ifdef Q_OS_WIN
    // Suppress Windows "Insert a disk" / "not accessible" system error dialogs
    // for this thread. Error mode is per-thread, so we set it once at thread start.
    DWORD oldMode;
    if (!SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &oldMode)) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
    }
#endif

    if (!prepareDevice())
        return;

    qDebug() << "Formatting device" << _device << "with cross-platform implementation";
    emit preparationStatusUpdate(tr("Writing filesystem..."));

#ifdef Q_OS_LINUX
    // Get device size for logging
    std::uint64_t deviceSize = getDeviceSize(_device);
    qDebug() << "Device size:" << deviceSize << "bytes";
#endif

    // Use cross-platform disk formatter
    QElapsedTimer formatTimer;
    formatTimer.start();
    
    rpi_imager::DiskFormatter formatter;
    auto formatResult = formatter.FormatDrive(_device.toStdString());

    quint32 formatDurationMs = static_cast<quint32>(formatTimer.elapsed());
    
    if (!formatResult) {
        emit eventDriveFormat(formatDurationMs, false);
        emit error(formatErrorToString(formatResult.error()));
    } else {
        emit eventDriveFormat(formatDurationMs, true);
        qDebug() << "Cross-platform disk formatter succeeded in" << formatDurationMs << "ms";
        emit success();
    }
}

// The same preparation a write does, through the same privileged writer: the
// app itself may not be allowed to touch the device.
bool DriveFormatThread::prepareDevice()
{
    namespace proto = rpi_imager::privileged::proto;
    auto &writer = rpi_imager::getProcessPrivilegedWriter();

    // The helper starts on the first privileged call; the prompt comes then.
    auto announcePermissionPrompt = [&] {
        if (!writer.helperActive()) {
            emit preparationStatusUpdate(
                tr("Waiting for your permission to write to the storage device..."));
        }
    };
    auto reportHelperFailure = [&](const rpi_imager::privileged::proto_ns::ErrorInfo &err) {
        qDebug() << "Privileged call failed:" << QString::fromStdString(err.detail())
                 << "(code" << err.code() << ")";
#ifdef Q_OS_DARWIN
        if (err.code() == proto::ERROR_HELPER_NOT_INSTALLED) {
            emit privilegedHelperRequired();
            emit error(tr("Raspberry Pi Imager cannot write to storage devices "
                          "because the privileged helper is not available."));
            return true;
        }
#endif
        const QString text = rpi_imager::helperFailureText(
            err.code(), QString::fromStdString(err.detail()));
        if (text.isEmpty())
            return false;
        emit error(text);
        return true;
    };

#ifdef Q_OS_LINUX
    // Only an in-process format opens the device as this user.
    if (writer.backend() != rpi_imager::privileged::BackendKind::LinuxPolkit
        && ::access(_device.constData(), W_OK) != 0)
    {
        emit error(tr("Cannot format device: insufficient permissions. Please run with elevated privileges (sudo)."));
        return false;
    }
#endif

#ifdef Q_OS_WIN
    emit preparationStatusUpdate(tr("Cleaning disk..."));
    announcePermissionPrompt();
    const auto helperClean = writer.cleanDisk(_device.toStdString());
    if (helperClean.ok)
        return true;
    if (helperClean.error.code() != proto::ERROR_NOT_IMPLEMENTED) {
        if (!reportHelperFailure(helperClean.error))
            emit error(tr("Failed to clean disk '%1'. Please close any applications using the disk and try again.")
                           .arg(QString::fromLatin1(_device)));
        return false;
    }

    // No helper: diskpart, which needs this process to be elevated.
    auto diskpartResult = DiskpartUtil::cleanDisk(_device, std::chrono::seconds(60), 3, DiskpartUtil::VolumeHandling::UnmountFirst);
    if (!diskpartResult.success)
    {
        emit error(diskpartResult.errorMessage);
        return false;
    }
    return true;
#else
    // Block device path for unmount (e.g., /dev/disk on macOS, not /dev/rdisk)
    const QString unmountPath = PlatformQuirks::getEjectDevicePath(QString::fromLatin1(_device));
    qDebug() << "Unmounting:" << unmountPath;
    emit preparationStatusUpdate(tr("Unmounting drive..."));
    announcePermissionPrompt();
    const auto unmountResult = writer.unmount(unmountPath.toStdString());
    if (unmountResult.ok)
        return true;
    if (reportHelperFailure(unmountResult.error))
        return false;
#ifdef Q_OS_DARWIN
    emit error(tr("Failed to unmount disk '%1'. Please close any applications using the disk and try again.").arg(unmountPath));
#else
    emit error(tr("Failed to unmount disk '%1'.").arg(unmountPath));
#endif
    return false;
#endif
}

QString DriveFormatThread::formatErrorToString(rpi_imager::FormatError error)
{
    switch (error) {
        case rpi_imager::FormatError::kFileOpenError:
            return tr("Error opening device for formatting");
        case rpi_imager::FormatError::kFileWriteError:
            return tr("Error writing to device during formatting");
        case rpi_imager::FormatError::kFileSeekError:
            return tr("Error seeking on device during formatting");
        case rpi_imager::FormatError::kInvalidParameters:
            return tr("Invalid parameters for formatting");
        case rpi_imager::FormatError::kInsufficientSpace:
            return tr("Insufficient space on device");
        case rpi_imager::FormatError::kCancelled:
            // Reachable: disk_formatter maps FileError::kCancelled through to
            // here. It used to fall into the default below and tell a user who
            // had just pressed Cancel that something unknown had gone wrong.
            return tr("Formatting cancelled");
    }

    // Deliberately no `default:` in the switch above, so that -Wswitch flags a
    // new FormatError nobody has written a message for -- which is how the
    // cancelled case went unnoticed. Only reached for a value outside the enum.
    return tr("Unknown formatting error");
}
