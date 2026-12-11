#ifndef WLAN_SECURITY_H
#define WLAN_SECURITY_H

/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 */

#include <cstddef>
#include <cstdint>

namespace rpi_wlan {

// What one SSID's access points advertise, merged across BSSes.
enum AkmFlag : unsigned {
    AkmOpen  = 1u << 0,
    AkmPsk   = 1u << 1,   // WPA/WPA2-Personal
    AkmSae   = 1u << 2,   // WPA3-Personal
    AkmOther = 1u << 3,   // Enterprise, OWE, WEP
};

enum class Security { Unknown, Open, Wpa2, Wpa2Wpa3, Wpa3Only, Other };

// The AP's offer, not the host's association: a Mac joins transition networks
// with SAE, and copying that would lock out OS images without WPA3.
inline Security classify(unsigned akms)
{
    if (akms == 0)
        return Security::Unknown;
    if (akms & AkmOther)
        return Security::Other;
    if ((akms & AkmSae) && (akms & AkmPsk))
        return Security::Wpa2Wpa3;
    if (akms & AkmSae)
        return (akms & AkmOpen) ? Security::Other : Security::Wpa3Only;
    if (akms & AkmPsk)
        return (akms & AkmOpen) ? Security::Other : Security::Wpa2;
    return Security::Open;
}

// The wizard's wifiMode; empty when no tab fits.
inline const char *wifiModeFor(Security s)
{
    switch (s) {
    case Security::Open:     return "open";
    case Security::Wpa2:
    case Security::Wpa2Wpa3: return "secure";
    case Security::Wpa3Only: return "wpa3";
    default:                 return "";
    }
}

namespace detail {
inline unsigned akmSuite(const uint8_t *s)
{
    // 00-0F-AC is the IEEE 802.11 OUI; vendor suites count as other.
    if (s[0] != 0x00 || s[1] != 0x0F || s[2] != 0xAC)
        return AkmOther;
    switch (s[3]) {
    case 2: case 4: case 6:    return AkmPsk;
    case 8: case 9: case 24: case 25: return AkmSae;
    default:                   return AkmOther;
    }
}

// Group cipher, pairwise list, AKM list.
inline unsigned parseSuites(const uint8_t *p, size_t len, bool wpa1)
{
    if (len < 4 + 2)
        return AkmOther;
    p += 4; len -= 4;
    const size_t pairwise = p[0] | (p[1] << 8);
    p += 2; len -= 2;
    if (len < pairwise * 4 + 2)
        return AkmOther;
    p += pairwise * 4; len -= pairwise * 4;
    const size_t count = p[0] | (p[1] << 8);
    p += 2; len -= 2;
    if (count == 0 || len < count * 4)
        return AkmOther;
    unsigned akms = 0;
    for (size_t i = 0; i < count; ++i, p += 4) {
        if (wpa1) {
            // WPA1 uses 00-50-F2; type 2 is PSK.
            akms |= (p[0] == 0x00 && p[1] == 0x50 && p[2] == 0xF2 && p[3] == 2) ? AkmPsk : AkmOther;
        } else {
            akms |= akmSuite(p);
        }
    }
    return akms;
}
} // namespace detail

// AKMs one BSS offers, from its beacon or probe-response elements.
inline unsigned akmsFromElements(const uint8_t *ies, size_t len, bool privacy)
{
    unsigned rsn = 0, wpa = 0;
    bool sawRsn = false, sawWpa = false;
    while (len >= 2) {
        const uint8_t id = ies[0];
        const size_t elen = ies[1];
        if (elen > len - 2)
            break;
        const uint8_t *body = ies + 2;
        if (id == 48 && elen >= 2) {
            sawRsn = true;
            rsn |= detail::parseSuites(body + 2, elen - 2, false);
        } else if (id == 221 && elen >= 6 && body[0] == 0x00 && body[1] == 0x50
                   && body[2] == 0xF2 && body[3] == 1) {
            sawWpa = true;
            wpa |= detail::parseSuites(body + 6, elen - 6, true);
        }
        ies += 2 + elen;
        len -= 2 + elen;
    }
    if (sawRsn || sawWpa)
        return rsn | wpa;
    return privacy ? AkmOther : AkmOpen;
}

} // namespace rpi_wlan

#endif // WLAN_SECURITY_H
