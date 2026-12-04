/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2022 Raspberry Pi Ltd
 */

#include "networkmanagerapi.h"
#include "wlan_security.h"
#include <QDebug>
#include <QNetworkInterface>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#ifdef Q_OS_LINUX
#include <linux/wireless.h>
#endif
#ifdef Q_OS_BSD4
#include <net/if.h>
#include <net80211/ieee80211.h>
#include <net80211/ieee80211_ioctl.h>
#endif

#ifndef QT_NO_DBUS
#include <QDBusMetaType>
#include <QDBusInterface>
#include <QDBusReply>
#endif

typedef QMap<QString, QVariantMap> VariantMapMap;
Q_DECLARE_METATYPE(VariantMapMap)

NetworkManagerApi::NetworkManagerApi()
{
#ifndef QT_NO_DBUS
    qDBusRegisterMetaType<VariantMapMap>();
#endif
}

QByteArray NetworkManagerApi::getSSID()
{
    QByteArray ssid;
    const auto interfaces = QNetworkInterface::allInterfaces();

    for (const auto &interface : interfaces)
    {
        if (interface.type() == interface.Wifi)
        {
            ssid = _getSSIDofInterface(interface.name().toLatin1());
            if (!ssid.isEmpty())
                break;
        }
    }

    return ssid;
}

#if defined(Q_OS_LINUX)
QByteArray NetworkManagerApi::_getSSIDofInterface(const QByteArray &iface)
{
    char ssid[IW_ESSID_MAX_SIZE+1] = {0};
    struct iwreq iw = {0};
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);

    if (s == -1)
        return QByteArray();

    strncpy(iw.ifr_ifrn.ifrn_name, iface.data(), sizeof(iw.ifr_ifrn.ifrn_name));
    iw.u.essid.pointer = ssid;
    iw.u.essid.length = IW_ESSID_MAX_SIZE;
    ::ioctl(s, SIOCGIWESSID, &iw);
    ::close(s);

    return QByteArray(ssid);
}
#elif defined(SIOCG80211NWID)
QByteArray NetworkManagerApi::_getSSIDofInterface(const QByteArray &iface)
{
    QByteArray ssid;
    struct ieee80211_nwid nwid = {0};
    struct ifreq ifr = {0};
    int s = ::socket(AF_INET, SOCK_DGRAM, 0);

    if (s == -1)
        return QByteArray();

    strncpy(ifr.ifr_name, iface.data(), sizeof(ifr.ifr_name));
    ifr.ifr_data = &nwid;
    if (::ioctl(s, SIOCG80211NWID, &ifr) == 0)
        ssid = QByteArray(nwid.i_nwid, nwid.i_len);
    ::close(s);
    return ssid;
}
#else
QByteArray NetworkManagerApi::_getSSIDofInterface(const QByteArray &iface)
{
    return QByteArray();
}
#endif

QByteArray NetworkManagerApi::getPSK()
{
#ifndef QT_NO_DBUS
    QDBusInterface nm("org.freedesktop.NetworkManager", "/org/freedesktop/NetworkManager",
                      "org.freedesktop.NetworkManager", QDBusConnection::systemBus());

    if (!nm.isValid())
    {
        qDebug() << "NetworkManager not available";
        return QByteArray();
    }

    const auto activeConnections = nm.property("ActiveConnections").value<QList<QDBusObjectPath>>();
    for (const QDBusObjectPath &activeConnection : activeConnections)
    {
        QString activeConnectionPath = activeConnection.path();
        if (activeConnectionPath.isEmpty())
            continue;
        QDBusInterface ac("org.freedesktop.NetworkManager", activeConnectionPath,
                          "org.freedesktop.NetworkManager.Connection.Active", QDBusConnection::systemBus());
        if (!ac.isValid())
            continue;
        QString settingsPath = ac.property("Connection").value<QDBusObjectPath>().path();
        if (settingsPath.isEmpty())
            continue;
        QDBusInterface settings("org.freedesktop.NetworkManager", settingsPath,
                          "org.freedesktop.NetworkManager.Settings.Connection", QDBusConnection::systemBus());
        if (!settings.isValid())
            continue;
        QDBusReply<VariantMapMap> reply = settings.call("GetSecrets", "802-11-wireless-security");
        if (!reply.isValid())
            continue;
        QVariantMap secrets = reply.value().value("802-11-wireless-security");
        if (secrets.contains("psk"))
            return secrets.value("psk").toByteArray();
    }
#endif

    return QByteArray();
}

QByteArray NetworkManagerApi::getPSKForSSID(const QByteArray &ssid)
{
    // For NetworkManager, PSK retrieval requires the connection settings
    // which are typically only available for the currently active connection
    // For simplicity, check if requested SSID matches current SSID
    QByteArray currentSsid = getSSID();
    if (!currentSsid.isEmpty() && currentSsid == ssid) {
        return getPSK();
    }
    return QByteArray();
}

unsigned NetworkManagerApi::getAkmsForSSID(const QByteArray &ssid)
{
    unsigned akms = 0;
#ifndef QT_NO_DBUS
    // NM80211ApSecurityFlags and NM80211ApFlags.
    constexpr uint KeyMgmtPsk = 0x100, KeyMgmt8021x = 0x200, KeyMgmtSae = 0x400,
                   KeyMgmtOwe = 0x800, KeyMgmtOweTm = 0x1000, KeyMgmtSuiteB = 0x2000;
    constexpr uint ApPrivacy = 0x1;
    constexpr uint DeviceTypeWifi = 2;
    const QString service = QStringLiteral("org.freedesktop.NetworkManager");
    QDBusConnection bus = QDBusConnection::systemBus();

    QDBusInterface nm(service, QStringLiteral("/org/freedesktop/NetworkManager"), service, bus);
    if (!nm.isValid() || ssid.isEmpty())
        return 0;
    QDBusReply<QList<QDBusObjectPath>> devices = nm.call(QStringLiteral("GetDevices"));
    if (!devices.isValid())
        return 0;

    for (const QDBusObjectPath &dev : devices.value()) {
        QDBusInterface device(service, dev.path(), service + QStringLiteral(".Device"), bus);
        if (device.property("DeviceType").toUInt() != DeviceTypeWifi)
            continue;
        QDBusInterface wireless(service, dev.path(), service + QStringLiteral(".Device.Wireless"), bus);
        QDBusReply<QList<QDBusObjectPath>> aps = wireless.call(QStringLiteral("GetAllAccessPoints"));
        if (!aps.isValid())
            continue;
        for (const QDBusObjectPath &apPath : aps.value()) {
            QDBusInterface ap(service, apPath.path(), service + QStringLiteral(".AccessPoint"), bus);
            if (ap.property("Ssid").toByteArray() != ssid)
                continue;
            const uint sec = ap.property("WpaFlags").toUInt() | ap.property("RsnFlags").toUInt();
            if (sec & KeyMgmtPsk)
                akms |= rpi_wlan::AkmPsk;
            if (sec & KeyMgmtSae)
                akms |= rpi_wlan::AkmSae;
            if (sec & (KeyMgmt8021x | KeyMgmtOwe | KeyMgmtOweTm | KeyMgmtSuiteB))
                akms |= rpi_wlan::AkmOther;
            if (sec == 0)
                akms |= (ap.property("Flags").toUInt() & ApPrivacy) ? rpi_wlan::AkmOther
                                                                    : rpi_wlan::AkmOpen;
        }
    }
#else
    Q_UNUSED(ssid);
#endif
    return akms;
}

WlanCredentials *WlanCredentials::_instance = NULL;
WlanCredentials *WlanCredentials::instance()
{
    if (!_instance)
        _instance = new NetworkManagerApi();

    return _instance;
}
