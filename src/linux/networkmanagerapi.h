#ifndef NETWORKMANAGERAPI_H
#define NETWORKMANAGERAPI_H

/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2022 Raspberry Pi Ltd
 */

#include "wlancredentials.h"

class NetworkManagerApi : public WlanCredentials
{
public:
    NetworkManagerApi();
    virtual QByteArray getSSID();
    virtual QByteArray getPSK();
    virtual QByteArray getPSKForSSID(const QByteArray &ssid);
    virtual unsigned getAkmsForSSID(const QByteArray &ssid);

protected:
    QByteArray _getSSIDofInterface(const QByteArray &iface);
};

#endif // NETWORKMANAGERAPI_H
