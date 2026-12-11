/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2023 Raspberry Pi Ltd
 */

#include "winwlancredentials.h"
#include <cstring>
#include <windows.h>
#include <winioctl.h>
#include <wlanapi.h>
#include <Windot11.h>
#include <QDebug>
#include <QRegularExpression>

#include "wlan_profile_xml.h"
#include "wlan_security.h"
#ifndef WLAN_PROFILE_GET_PLAINTEXT_KEY
#define WLAN_PROFILE_GET_PLAINTEXT_KEY 4
#endif

namespace {

// wlanapi.dll is absent where the WLAN service is not installed, so it is
// resolved at run time rather than linked. Not delay-loaded either: the
// thunks write to an import table that GNU ld 2.44 places in a read-only
// .idata.
struct WlanApi {
    decltype(&::WlanOpenHandle) openHandle = nullptr;
    decltype(&::WlanCloseHandle) closeHandle = nullptr;
    decltype(&::WlanEnumInterfaces) enumInterfaces = nullptr;
    decltype(&::WlanQueryInterface) queryInterface = nullptr;
    decltype(&::WlanGetProfileList) getProfileList = nullptr;
    decltype(&::WlanGetProfile) getProfile = nullptr;
    decltype(&::WlanFreeMemory) freeMemory = nullptr;
    // Optional: security detection only.
    decltype(&::WlanGetNetworkBssList) getNetworkBssList = nullptr;
};

template <typename Fn>
bool resolve(HMODULE module, const char *name, Fn &out)
{
    out = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(module, name)));
    return out != nullptr;
}

const WlanApi *wlanApi()
{
    static const WlanApi *api = [] () -> const WlanApi * {
        HMODULE module = LoadLibraryExA("wlanapi.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            return nullptr;
        static WlanApi loaded;
        const bool complete = resolve(module, "WlanOpenHandle", loaded.openHandle)
            && resolve(module, "WlanCloseHandle", loaded.closeHandle)
            && resolve(module, "WlanEnumInterfaces", loaded.enumInterfaces)
            && resolve(module, "WlanQueryInterface", loaded.queryInterface)
            && resolve(module, "WlanGetProfileList", loaded.getProfileList)
            && resolve(module, "WlanGetProfile", loaded.getProfile)
            && resolve(module, "WlanFreeMemory", loaded.freeMemory);
        resolve(module, "WlanGetNetworkBssList", loaded.getNetworkBssList);
        return complete ? &loaded : nullptr;
    }();
    return api;
}

} // namespace


WinWlanCredentials::~WinWlanCredentials()
{
    // The passphrase is wiped where it lives, which is the whole point: it
    // must not survive in a core dump, in swap, or in memory handed back to
    // the allocator and read by whatever gets it next.
    _psk.wipe();

    // The SSID is not a secret and is not shared with anyone by the time we
    // get here, so const_cast is enough to clear it without detaching into a
    // fresh copy and zeroing that instead.
    if (!_ssid.isEmpty()) {
        rpi_imager::secureZero(const_cast<char *>(_ssid.constData()),
                               static_cast<size_t>(_ssid.size()));
        _ssid.clear();
    }
}

WinWlanCredentials::WinWlanCredentials()
{
    const WlanApi *api = wlanApi();
    if (!api)
    {
        qDebug() << "wlanapi.dll not available";
        return;
    }

    /* Get both SSID and PSK in one go, and store it in variables */
    HANDLE h;
    DWORD supportedVersion = 0;
    DWORD clientVersion = 2;

    if (api->openHandle(clientVersion, NULL, &supportedVersion, &h) != ERROR_SUCCESS)
        return;

    PWLAN_INTERFACE_INFO_LIST ifList = NULL;

    if (api->enumInterfaces(h, NULL, &ifList) == ERROR_SUCCESS)
    {
        for (DWORD i=0; i < ifList->dwNumberOfItems; i++)
        {
            PWLAN_PROFILE_INFO_LIST profileList = NULL;

            if (ifList->InterfaceInfo[i].isState != wlan_interface_state_connected)
                continue; /* Wlan adapter not connected */

            /* Get current connection info for SSID */
            PWLAN_CONNECTION_ATTRIBUTES pConnectInfo = NULL;
            DWORD connectInfoSize = sizeof(WLAN_CONNECTION_ATTRIBUTES);
            WLAN_OPCODE_VALUE_TYPE opCode = wlan_opcode_value_type_invalid;

            if (api->queryInterface(h, &ifList->InterfaceInfo[i].InterfaceGuid,
                               wlan_intf_opcode_current_connection, NULL,
                               &connectInfoSize, (PVOID *) &pConnectInfo, &opCode) != ERROR_SUCCESS || !pConnectInfo)
            {
                continue;
            }

            if (pConnectInfo->wlanAssociationAttributes.dot11Ssid.uSSIDLength)
            {
                _ssid = QByteArray((const char *) pConnectInfo->wlanAssociationAttributes.dot11Ssid.ucSSID,
                                   pConnectInfo->wlanAssociationAttributes.dot11Ssid.uSSIDLength);
            }
            api->freeMemory(pConnectInfo);

            if (_ssid.isEmpty())
                continue;

            if (api->getProfileList(h, &ifList->InterfaceInfo[i].InterfaceGuid,
                                   NULL, &profileList) == ERROR_SUCCESS)
            {
                for (DWORD j=0; j < profileList->dwNumberOfItems; j++)
                {
                    QString s = QString::fromWCharArray(profileList->ProfileInfo[j].strProfileName);
                    qDebug() << "Enumerating wlan profiles, SSID found:" << s << " looking for:" << _ssid;

                    if (s == _ssid) {
                        DWORD flags = WLAN_PROFILE_GET_PLAINTEXT_KEY;
                        DWORD access = 0;
                        DWORD ret = 0;
                        LPWSTR xmlstr = NULL;

                        if ( (ret = api->getProfile(h, &ifList->InterfaceInfo[i].InterfaceGuid, profileList->ProfileInfo[j].strProfileName,
                                          NULL, &xmlstr, &flags, &access)) == ERROR_SUCCESS && xmlstr)
                        {
                            QString xml = QString::fromWCharArray(xmlstr);
                            QByteArray psk = rpi_wlan::pskFromProfileXml(xml);
                            _psk.assign(psk);
                            // The intermediate goes too: it held the same
                            // passphrase, and it is ours alone to clear.
                            rpi_imager::secureZero(psk.data(), psk.size());
                            psk.clear();

                            // Zero the local XML string that contains the plaintext PSK
                            // inside <keyMaterial> tags before it goes out of scope.
                            if (xml.size() > 0) {
                                SecureZeroMemory(xml.data(), xml.size() * sizeof(QChar));
                            }

                            api->freeMemory(xmlstr);
                            break;
                        }
                    }
                }
            }

            if (profileList) {
                api->freeMemory(profileList);
            }
        }
    }

    if (ifList)
        api->freeMemory(ifList);
    api->closeHandle(h, NULL);
}

QByteArray WinWlanCredentials::getSSID()
{
    return _ssid;
}

QByteArray WinWlanCredentials::getPSK()
{
    // A copy, sharing nothing with our storage -- so wiping ours later
    // cannot reach into the caller's, and the caller cannot keep ours alive.
    return _psk.copy();
}

QByteArray WinWlanCredentials::getPSKForSSID(const QByteArray &ssid)
{
    // Windows implementation caches both SSID and PSK during construction
    // If requested SSID matches cached SSID, return cached PSK
    if (ssid == _ssid && !_psk.empty()) {
        return _psk.copy();
    }
    // Otherwise, return empty (would need to re-query Windows WLAN API)
    return QByteArray();
}

unsigned WinWlanCredentials::getAkmsForSSID(const QByteArray &ssid)
{
    const WlanApi *api = wlanApi();
    if (!api || !api->getNetworkBssList || ssid.isEmpty() || ssid.size() > DOT11_SSID_MAX_LENGTH)
        return 0;

    HANDLE h;
    DWORD supportedVersion = 0;
    if (api->openHandle(2, NULL, &supportedVersion, &h) != ERROR_SUCCESS)
        return 0;

    DOT11_SSID dot11Ssid = {};
    dot11Ssid.uSSIDLength = static_cast<ULONG>(ssid.size());
    memcpy(dot11Ssid.ucSSID, ssid.constData(), ssid.size());

    unsigned akms = 0;
    PWLAN_INTERFACE_INFO_LIST ifList = NULL;
    if (api->enumInterfaces(h, NULL, &ifList) == ERROR_SUCCESS) {
        for (DWORD i = 0; i < ifList->dwNumberOfItems; i++) {
            // With an SSID given, the list is filtered on this flag, so ask both ways.
            for (BOOL secured : {TRUE, FALSE}) {
                PWLAN_BSS_LIST bssList = NULL;
                if (api->getNetworkBssList(h, &ifList->InterfaceInfo[i].InterfaceGuid, &dot11Ssid,
                                           dot11_BSS_type_infrastructure, secured, NULL,
                                           &bssList) != ERROR_SUCCESS || !bssList)
                    continue;
                for (DWORD j = 0; j < bssList->dwNumberOfItems; j++) {
                    const WLAN_BSS_ENTRY &bss = bssList->wlanBssEntries[j];
                    const auto *ies = reinterpret_cast<const uint8_t *>(&bss) + bss.ulIeOffset;
                    const bool privacy = (bss.usCapabilityInformation & 0x0010) != 0;
                    akms |= rpi_wlan::akmsFromElements(ies, bss.ulIeSize, privacy);
                }
                api->freeMemory(bssList);
            }
        }
        api->freeMemory(ifList);
    }
    api->closeHandle(h, NULL);
    return akms;
}

WlanCredentials *WlanCredentials::_instance = NULL;
WlanCredentials *WlanCredentials::instance()
{
    if (!_instance)
        _instance = new WinWlanCredentials();

    return _instance;
}
