#ifndef MACWLANCREDENTIALS_H
#define MACWLANCREDENTIALS_H

/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2023 Raspberry Pi Ltd
 */

#include "wlancredentials.h"

class MacWlanCredentials : public WlanCredentials
{
public:
    ~MacWlanCredentials();
    virtual QByteArray getSSID();
    virtual QByteArray getPSK();
    virtual QByteArray getPSKForSSID(const QByteArray &ssid);
    virtual unsigned getAkmsForSSID(const QByteArray &ssid);

protected:
    QByteArray _ssid;
};

#endif // MACWLANCREDENTIALS_H
