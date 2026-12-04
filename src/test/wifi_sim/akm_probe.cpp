/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * Runs Imager's NetworkManager security detection for one SSID and prints
 * the wizard tab it would pick.
 *
 *   akm_probe SSID   ->   akms=0x6 mode=secure
 */

#include "linux/networkmanagerapi.h"
#include "wlan_security.h"

#include <QCoreApplication>
#include <cstdio>

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s SSID\n", argv[0]);
        return 2;
    }
    const unsigned akms = WlanCredentials::instance()->getAkmsForSSID(QByteArray(argv[1]));
    std::printf("akms=0x%x mode=%s\n", akms, rpi_wlan::wifiModeFor(rpi_wlan::classify(akms)));
    return 0;
}
