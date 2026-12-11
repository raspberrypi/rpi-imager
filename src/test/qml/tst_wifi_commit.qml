/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * WifiCustomizationStep: what credentials reach the image.
 *
 * The existing Wi-Fi file covers what the fields accept. This covers what
 * leaving the step writes, which is where the failures are: a Pi that never
 * joins the network, discovered after first boot with no way to see why.
 */

import QtQuick
import QtQuick.Controls
import QtTest
import RpiImager

TestCase {
    id: testCase
    name: "WifiCommit"
    when: windowShown
    width: 900
    height: 700
    visible: true

    QtObject {
        id: fakeContainer
        property var customizationSettings: ({})
        property bool wifiConfigured: false
        property bool hostnameConfigured: false
        property bool localeConfigured: false
        property bool userConfigured: false
        property bool sshEnabled: false
        property string networkInfoText: ""
        property int stepWriting: 9
        property int jumpedTo: -1
        function jumpToStep(n) { jumpedTo = n }
    }

    Component {
        id: stepComponent
        WifiCustomizationStep {
            wizardContainer: fakeContainer
            width: 900
            height: 700
        }
    }

    property var step: null

    readonly property string passphrase: "correct horse battery"

    function init() {
        fakeContainer.customizationSettings = ({})
        fakeContainer.wifiConfigured = false
        step = stepComponent.createObject(testCase)
        verify(step, "the step was created")
    }

    function cleanup() {
        if (step) {
            step.destroy()
            step = null
        }
    }

    function child(name) {
        var c = findChild(step, name)
        verify(c, "found " + name)
        return c
    }

    function enter(ssid, pwd) {
        child("wifiSsidField").text = ssid
        child("wifiPasswordField").text = pwd
        child("wifiPasswordConfirmField").text = pwd
    }

    // ── The passphrase is stored, not a derived key ───────────────────
    //
    // A PSK derived here only works for WPA2: NetworkManager needs the
    // passphrase itself to negotiate WPA3/SAE.

    function test_the_passphrase_is_stored_in_the_clear() {
        enter("My Network", passphrase)

        step.nextClicked()

        var s = fakeContainer.customizationSettings
        compare(s.wifiSSID, "My Network")
        compare(s.wifiPassword, passphrase)
        verify(s.wifiPasswordCrypt === undefined, "no key was derived")
        verify(fakeContainer.wifiConfigured)
    }

    function test_the_passphrase_is_persisted() {
        enter("My Network", passphrase)

        step.nextClicked()

        var saved = ImageWriterSingleton.getSavedCustomisationSettings()
        compare(saved.wifiPassword, passphrase)
        verify(saved.wifiPasswordCrypt === undefined, "and no derived key is")
    }

    // ── A key belongs to its network ──────────────────────────────────

    function test_an_open_network_never_carries_a_key() {
        // Switching a configured network to open has to drop the key, or the
        // image describes an open network with a passphrase attached.
        enter("My Network", passphrase)
        step.nextClicked()
        verify(fakeContainer.customizationSettings.wifiPassword)

        step.wifiMode = "open"
        step.nextClicked()

        verify(fakeContainer.customizationSettings.wifiPassword === undefined)
    }

    function test_revisiting_the_same_network_keeps_the_saved_key() {
        // Coming back to this step shows the password blank. Blank has to
        // mean "keep it" for the same network, or every revisit silently
        // drops the credentials.
        enter("My Network", passphrase)
        step.nextClicked()
        var first = fakeContainer.customizationSettings.wifiPassword
        verify(first)

        enter("My Network", "")
        step.nextClicked()

        compare(fakeContainer.customizationSettings.wifiPassword, first,
                "the key survived a revisit")
    }

    function test_changing_network_without_a_password_drops_the_old_key() {
        // The sharp one. Keeping it would write the first network's key
        // against the second network's name -- credentials that cannot work
        // and cannot be explained by looking at the image.
        enter("My Network", passphrase)
        step.nextClicked()
        verify(fakeContainer.customizationSettings.wifiPassword)

        enter("A Different Network", "")
        step.nextClicked()

        compare(fakeContainer.customizationSettings.wifiSSID, "A Different Network")
        verify(fakeContainer.customizationSettings.wifiPassword === undefined,
               "the previous network's key was not carried over")
    }

    function test_a_new_passphrase_replaces_the_old_key() {
        enter("My Network", passphrase)
        step.nextClicked()
        enter("My Network", "an entirely different passphrase")
        step.nextClicked()

        compare(fakeContainer.customizationSettings.wifiPassword,
                "an entirely different passphrase")
    }

    // ── Clearing the network ──────────────────────────────────────────

    function test_clearing_the_ssid_removes_everything() {
        enter("My Network", passphrase)
        child("wifiHiddenToggle").checked = true
        step.nextClicked()
        verify(fakeContainer.wifiConfigured)

        enter("", "")
        step.nextClicked()

        var s = fakeContainer.customizationSettings
        verify(s.wifiSSID === undefined, "the network name is gone")
        verify(s.wifiPassword === undefined, "so is the key")
        verify(s.wifiSsidOctetsBase64 === undefined)
        verify(s.wifiHidden === undefined)
        verify(!fakeContainer.wifiConfigured)
    }

    // ── A hidden network, and one whose name is not text ──────────────

    function test_a_hidden_network_is_recorded_as_hidden() {
        // Without this the Pi will not find the network at all: it has to be
        // told to probe for one that does not advertise itself.
        enter("My Network", passphrase)
        child("wifiHiddenToggle").checked = true

        step.nextClicked()

        compare(fakeContainer.customizationSettings.wifiHidden, true)
    }

    function test_the_ssid_is_also_recorded_as_octets() {
        // An SSID is bytes, not text. The octet form is what survives a name
        // that is not valid UTF-8, which the plain string would mangle.
        enter("My Network", passphrase)

        step.nextClicked()

        var octets = fakeContainer.customizationSettings.wifiSsidOctetsBase64
        verify(octets && octets.length > 0, "the octets were recorded")
        verify(octets !== "My Network", "and they are encoded, not the name")
    }

    function test_a_mismatched_confirmation_writes_nothing() {
        // Next is disabled in this state, but the handler is reachable by
        // other routes and must not store half a credential.
        child("wifiSsidField").text = "My Network"
        child("wifiPasswordField").text = passphrase
        child("wifiPasswordConfirmField").text = "something else"

        step.nextClicked()

        verify(fakeContainer.customizationSettings.wifiSSID === undefined,
               "nothing was written")
        verify(!fakeContainer.wifiConfigured)
    }


    // ── Choosing between a secure and an open network ─────────────────
    //
    // The cases above set wifiMode directly. The two tabs that set it were
    // uncovered, and they are the only way a user reaches it.

    function tab(name) {
        var t = findChild(step, name)
        verify(t, "found " + name)
        return t
    }

    function field(name) {
        var f = findChild(step, name)
        verify(f, "found " + name)
        return f
    }

    function test_choosing_an_open_network_takes_the_password_away() {
        field("wifiSsidField").text = "Pi Towers"
        field("wifiPasswordField").text = passphrase
        field("wifiPasswordConfirmField").text = passphrase

        tab("wifiOpenTab").clicked()

        compare(step.wifiMode, "open", "the step is on an open network")
        compare(field("wifiPasswordField").text, "",
                "and the passphrase typed for a secure one is gone")
        compare(field("wifiPasswordConfirmField").text, "")
        verify(!field("wifiPasswordField").enabled,
               "with nothing to type into")
    }

    function test_an_open_network_chosen_by_its_tab_writes_no_key() {
        // End to end: the tab, not the property, and then what is written.
        field("wifiSsidField").text = "Pi Towers"
        field("wifiPasswordField").text = passphrase
        field("wifiPasswordConfirmField").text = passphrase

        tab("wifiOpenTab").clicked()
        step.nextClicked()

        compare(fakeContainer.customizationSettings.wifiSSID, "Pi Towers")
        verify(fakeContainer.customizationSettings.wifiPassword === undefined,
               "no key was written for a network that has none")
    }

    function test_choosing_a_secure_network_gives_the_password_back() {
        field("wifiSsidField").text = "Pi Towers"
        tab("wifiOpenTab").clicked()
        verify(!field("wifiPasswordField").enabled)

        tab("wifiSecureTab").clicked()

        compare(step.wifiMode, "secure")
        verify(field("wifiPasswordField").enabled,
               "the field is usable again")
    }

    function test_the_tabs_show_which_one_is_in_use() {
        // Two tabs and no other indication of which network type is being
        // configured; a highlight that does not follow the choice is a step
        // whose state the user cannot read.
        tab("wifiOpenTab").clicked()
        verify(tab("wifiOpenTab").active, "open is shown as chosen")
        verify(!tab("wifiSecureTab").active)

        tab("wifiSecureTab").clicked()
        verify(tab("wifiSecureTab").active, "and secure when it is")
        verify(!tab("wifiOpenTab").active)
    }

    // ── The network this computer is on, arriving late ────────────────
    //
    // On macOS the SSID cannot be read until the user allows location
    // access, and they may take longer to answer than the initial attempt
    // waits. The signal that arrives when they do allow it retries the
    // detection -- but only into a field the user has not filled in
    // themselves, because overwriting what they typed would put them on a
    // different network than the one they asked for.

    function test_a_late_permission_fills_in_a_network_name_not_yet_given() {
        field("wifiSsidField").text = ""

        ImageWriterSingleton.locationPermissionGranted()
        wait(100)

        // What is detected depends on the machine, so what is checked is
        // that the field is only ever filled from a detection, never
        // cleared or left in a state the user did not put it in.
        const detected = ImageWriterSingleton.getSSID()
        if (detected && detected.length > 0) {
            compare(field("wifiSsidField").text, detected,
                    "the network this computer is on was filled in")
            verify(step.ssidAutoDetected, "and marked as a detection")
        } else {
            compare(field("wifiSsidField").text, "",
                    "nothing was detected, so nothing was invented")
        }
    }

    function test_a_late_permission_does_not_overwrite_a_typed_name() {
        // The one that matters. Someone who has typed the network they want
        // must not have it replaced by the one this computer happens to be
        // on -- they would write a card for the wrong network and only find
        // out when the board does not appear.
        field("wifiSsidField").text = "A network I chose myself"

        ImageWriterSingleton.locationPermissionGranted()
        wait(100)

        compare(field("wifiSsidField").text, "A network I chose myself")
    }

    // ── WPA3 only ─────────────────────────────────────────────────────

    function test_wpa3_tab_is_stored_and_keeps_the_password() {
        enter("Pi Towers", passphrase)

        tab("wifiWpa3Tab").clicked()
        verify(tab("wifiWpa3Tab").active)
        verify(!tab("wifiSecureTab").active)
        verify(!child("wifiWpa3Note").visible, "the note is for detected networks only")
        verify(step.nextButtonEnabled)
        step.nextClicked()

        compare(fakeContainer.customizationSettings.wifiMode, "wpa3")
        compare(fakeContainer.customizationSettings.wifiPassword, passphrase)
        compare(ImageWriterSingleton.getSavedCustomisationSettings().wifiMode, "wpa3")
    }

    function test_wpa3_note_shows_only_for_the_detected_network() {
        step.detectedSsid = "Pi Towers"
        step.detectedWifiMode = "wpa3"
        step.wifiMode = "wpa3"
        enter("Pi Towers", passphrase)
        verify(child("wifiWpa3Note").visible)

        child("wifiSsidField").text = "Another network"
        verify(!child("wifiWpa3Note").visible, "not for a network typed by hand")
    }

    function test_wpa3_refuses_a_raw_hex_key() {
        // SAE has no raw-key form: the board would never join.
        var hex = ""
        for (var i = 0; i < 64; i++) hex += "a"
        enter("Pi Towers", hex)
        verify(step.nextButtonEnabled, "WPA2/WPA3 accepts the key")

        tab("wifiWpa3Tab").clicked()
        verify(!step.nextButtonEnabled, "WPA3 only does not")
    }

    function test_wpa3_allows_a_passphrase_longer_than_wpa2() {
        var passphrase = ""
        while (passphrase.length < 128) passphrase += "Correct horse "
        passphrase = passphrase.substring(0, 128)
        enter("Pi Towers", passphrase)
        verify(!step.nextButtonEnabled, "WPA2/WPA3 stops at 63")

        tab("wifiWpa3Tab").clicked()
        verify(step.nextButtonEnabled, "WPA3 only takes 128")
        step.nextClicked()
        compare(fakeContainer.customizationSettings.wifiPassword, passphrase)
    }

    function test_wpa3_stops_at_128_characters() {
        var tooLong = ""
        for (var i = 0; i < 129; i++) tooLong += "x"
        enter("Pi Towers", tooLong)
        tab("wifiWpa3Tab").clicked()
        verify(!step.nextButtonEnabled)
    }

    function test_wpa3_refuses_a_saved_raw_hex_key() {
        var hex = ""
        for (var i = 0; i < 64; i++) hex += "b"
        cleanup()
        fakeContainer.customizationSettings = ({ wifiSSID: "Pi Towers", wifiPassword: hex,
                                                 wifiMode: "wpa3" })
        step = stepComponent.createObject(testCase)
        compare(step.wifiMode, "wpa3", "the saved mode is restored")
        verify(!step.nextButtonEnabled, "and the saved key cannot be kept")
    }
}
