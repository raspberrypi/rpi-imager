/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * Choosing the Wi-Fi security tab from what the host network advertises.
 * A WPA3-only guess on a network that also offers WPA2 locks out every OS
 * image without WPA3, so anything uncertain must fall back to WPA2/WPA3.
 */

#include <catch2/catch_test_macros.hpp>

#include "wlan_security.h"

#include <string>
#include <vector>

using namespace rpi_wlan;

namespace {

using Bytes = std::vector<uint8_t>;

// An RSN element (ID 48) with CCMP and the given 00-0F-AC AKM types.
Bytes rsn(std::initializer_list<uint8_t> akmTypes)
{
    Bytes body = {0x01, 0x00,                    // version
                  0x00, 0x0F, 0xAC, 0x04,        // group: CCMP
                  0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
                  static_cast<uint8_t>(akmTypes.size()), 0x00};
    for (uint8_t t : akmTypes) {
        body.insert(body.end(), {0x00, 0x0F, 0xAC, t});
    }
    body.insert(body.end(), {0x8C, 0x00});      // RSN capabilities
    Bytes ie = {48, static_cast<uint8_t>(body.size())};
    ie.insert(ie.end(), body.begin(), body.end());
    return ie;
}

Bytes wpa1Psk()
{
    Bytes body = {0x00, 0x50, 0xF2, 0x01, 0x01, 0x00,
                  0x00, 0x50, 0xF2, 0x02,
                  0x01, 0x00, 0x00, 0x50, 0xF2, 0x02,
                  0x01, 0x00, 0x00, 0x50, 0xF2, 0x02};
    Bytes ie = {221, static_cast<uint8_t>(body.size())};
    ie.insert(ie.end(), body.begin(), body.end());
    return ie;
}

Bytes ssidIe() { return {0, 4, 'P', 'i', 'T', 'w'}; }

unsigned parse(const Bytes &ies, bool privacy = true)
{
    return akmsFromElements(ies.data(), ies.size(), privacy);
}

Bytes cat(Bytes a, const Bytes &b)
{
    a.insert(a.end(), b.begin(), b.end());
    return a;
}

std::string mode(unsigned akms) { return wifiModeFor(classify(akms)); }

} // namespace

TEST_CASE("Beacon elements give the AKMs on offer", "[wlan][security]") {
    CHECK(parse(cat(ssidIe(), rsn({2}))) == AkmPsk);
    CHECK(parse(cat(ssidIe(), rsn({8}))) == AkmSae);
    CHECK(parse(cat(ssidIe(), rsn({2, 8}))) == (AkmPsk | AkmSae));
    CHECK(parse(rsn({6})) == AkmPsk);            // PSK-SHA256
    CHECK(parse(rsn({24})) == AkmSae);           // SAE-EXT-KEY (Wi-Fi 7)
    CHECK(parse(rsn({1})) == AkmOther);          // 802.1X
    CHECK(parse(rsn({18})) == AkmOther);         // OWE
    CHECK(parse(wpa1Psk()) == AkmPsk);
    CHECK(parse(cat(wpa1Psk(), rsn({2}))) == AkmPsk);
}

TEST_CASE("No RSN or WPA element is open, or WEP if private", "[wlan][security]") {
    CHECK(parse(ssidIe(), false) == AkmOpen);
    CHECK(parse(ssidIe(), true) == AkmOther);
    CHECK(parse({}, false) == AkmOpen);
}

TEST_CASE("Malformed elements never read past the end", "[wlan][security][negative]") {
    Bytes truncated = rsn({2, 8});
    truncated.resize(truncated.size() - 6);       // AKM list cut short, length byte unchanged
    CHECK(parse(truncated, false) == AkmOpen);    // element overruns the buffer: ignored

    Bytes lying = rsn({2});
    lying[1 + 2 + 4 + 2] = 0x7F;                  // pairwise count far too large
    CHECK(parse(lying) == AkmOther);

    Bytes shortRsn = {48, 2, 0x01, 0x00};         // version only: 802.1X by default
    CHECK(parse(shortRsn) == AkmOther);

    Bytes zeroAkms = rsn({});
    CHECK(parse(zeroAkms) == AkmOther);
}

TEST_CASE("Only a network offering nothing but SAE picks WPA3 only", "[wlan][security]") {
    CHECK(mode(AkmSae) == "wpa3");
    CHECK(mode(AkmPsk | AkmSae) == "secure");   // transition mode
    CHECK(mode(AkmPsk) == "secure");
    CHECK(mode(AkmOpen) == "open");
}

TEST_CASE("Anything uncertain leaves the tab alone", "[wlan][security][negative]") {
    CHECK(mode(0) == "");                               // not seen
    CHECK(mode(AkmOther) == "");                        // enterprise, OWE, WEP
    CHECK(mode(AkmSae | AkmOther) == "");
    CHECK(mode(AkmSae | AkmOpen) == "");                // mixed open and secured BSSes
    CHECK(mode(AkmPsk | AkmOpen) == "");
}

TEST_CASE("One band offering WPA2 keeps WPA2/WPA3", "[wlan][security]") {
    // A 6 GHz BSS must be SAE-only; the 2.4 GHz one beside it often is not.
    const unsigned merged = parse(rsn({8})) | parse(rsn({2, 8}));
    CHECK(mode(merged) == "secure");
}
