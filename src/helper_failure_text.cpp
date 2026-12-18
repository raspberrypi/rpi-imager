// SPDX-License-Identifier: Apache-2.0
// Copyright (C) 2026 Raspberry Pi Ltd

#include "helper_failure_text.h"
#include "privileged_io/privileged_writer.h"

#include <QCoreApplication>

namespace rpi_imager {

// The DownloadThread context keeps the translations made before Erase
// shared these strings.
QString helperFailureText(int code, const QString &detail)
{
    namespace proto = rpi_imager::privileged::proto;
    switch (code) {
    case proto::ERROR_HELPER_INSTALL_REJECTED:
        return QCoreApplication::translate("DownloadThread",
            "Raspberry Pi Imager was not given permission to write to "
            "the storage device. Nothing has been written.");
    case proto::ERROR_DEVICE_DISCONNECTED:
        return QCoreApplication::translate("DownloadThread",
            "The part of Raspberry Pi Imager that writes to storage "
            "devices stopped unexpectedly. Nothing has been written.");
    case proto::ERROR_HELPER_UNSAFE_LOCATION:
        return QCoreApplication::translate("DownloadThread",
            "Raspberry Pi Imager is in a folder that other people on this "
            "computer can change, so it will not ask for permission to write "
            "to storage devices. Nothing has been written.\n\n"
            "Move Raspberry Pi Imager to a folder only you can change, such as "
            "your home folder, and try again.\n\n"
            "Detail: %1").arg(detail);
#ifndef Q_OS_DARWIN
    // macOS has a dialog for this, opened by the caller.
    case proto::ERROR_HELPER_NOT_INSTALLED:
        return QCoreApplication::translate("DownloadThread",
            "Raspberry Pi Imager could not start the part of itself that "
            "writes to storage devices. Nothing has been written.\n\n"
            "Detail: %1").arg(detail);
#endif
    default:
        return {};
    }
}

} // namespace rpi_imager
