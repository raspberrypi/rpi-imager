/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * WifiCustomizationStep through a screen reader: what Tab reaches, what each
 * stop is called, and what is said without the user moving.
 */

import QtQuick
import QtQuick.Controls
import QtTest
import RpiImager

TestCase {
    id: testCase
    name: "WifiA11y"
    when: windowShown
    width: 480
    height: 450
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
        function jumpToStep(n) {}
    }

    Component {
        id: stepComponent
        WifiCustomizationStep {
            wizardContainer: fakeContainer
            width: 480
            height: 450
        }
    }

    property var step: null

    function screenReader(on) {
        TestAccessibility.setActive(on)
        tryVerify(function () { return ImageWriterSingleton.screenReaderActive === on },
                  4000, "the app noticed the screen reader")
    }

    function make(settings) {
        fakeContainer.customizationSettings = settings
        step = stepComponent.createObject(testCase)
        verify(step)
        wait(100)
    }

    function cleanup() {
        if (step) { step.destroy(); step = null }
        screenReader(false)
    }

    function c(name) {
        var it = findChild(step, name)
        verify(it, "found " + name)
        return it
    }

    function focused() { return testCase.Window.window.activeFocusItem }

    // Object names of the stops Tab reaches from `from`, up to `count`.
    function stopsFrom(from, count) {
        from.forceActiveFocus()
        var names = []
        for (var i = 0; i < count; i++) {
            keyClick(Qt.Key_Tab)
            var f = focused()
            var p = f
            while (p && !p.objectName) p = p.parent
            names.push(p ? p.objectName : "?")
        }
        return names
    }

    // -- Tab order ---------------------------------------------------------

    function test_password_rows_are_reachable_after_leaving_open() {
        // Built while the rows were hidden, the order used to skip them.
        make({ wifiSSID: "Cafe", wifiMode: "open" })
        c("wifiSecureTab").clicked()
        wait(100)
        var stops = stopsFrom(c("wifiSsidField"), 2)
        compare(stops, ["wifiPasswordField", "wifiPasswordConfirmField"])
    }

    function test_hidden_password_rows_are_skipped() {
        make({})
        c("wifiOpenTab").clicked()
        wait(100)
        compare(stopsFrom(c("wifiSsidField"), 1), ["wifiHiddenToggle"])
    }

    // -- Names ---------------------------------------------------------------

    function test_password_boxes_are_named_by_their_labels() {
        // Qt blanks a password box's own name once a reader is on.
        screenReader(true)
        make({})
        compare(TestAccessibility.describe(c("wifiPasswordField").textField).labelledBy,
                ["Password:"])
        compare(TestAccessibility.describe(c("wifiPasswordConfirmField").textField).labelledBy,
                ["Confirm password:"])
    }

    function test_tabs_are_radio_buttons_with_one_checked() {
        screenReader(true)
        make({})
        var tabs = ["wifiSecureTab", "wifiWpa3Tab", "wifiOpenTab"]
        for (var i = 0; i < tabs.length; i++) {
            var d = TestAccessibility.describe(c(tabs[i]))
            compare(d.role, Accessible.RadioButton, tabs[i])
            compare(d.checked, i === 0, tabs[i])
        }
        c("wifiWpa3Tab").clicked()
        verify(TestAccessibility.describe(c("wifiWpa3Tab")).checked)
        verify(!TestAccessibility.describe(c("wifiSecureTab")).checked)
    }

    function test_the_detected_wpa3_note_is_read_on_its_tab() {
        make({})
        step.detectedSsid = "Pi Towers"
        step.detectedWifiMode = "wpa3"
        step.wifiMode = "wpa3"
        c("wifiSsidField").text = "Pi Towers"
        verify(c("wifiWpa3Tab").Accessible.name.indexOf(c("wifiWpa3Note").text) > 0)
    }

    // -- Announcements -------------------------------------------------------

    function test_a_mismatch_is_said_on_leaving_the_confirm_box() {
        screenReader(true)
        make({})
        TestAccessibility.recordAnnouncements()
        c("wifiSsidField").text = "Pi Towers"
        c("wifiPasswordField").text = "correct horse"
        c("wifiPasswordConfirmField").text = "correct hose"
        c("wifiPasswordConfirmField").textField.forceActiveFocus()
        c("wifiHiddenToggle").forceActiveFocus()
        compare(TestAccessibility.announcements(), ["Passwords don't match"])
    }

    function test_an_unfinished_pair_is_not_a_mismatch() {
        // Leaving the first box for the second must not say "don't match".
        screenReader(true)
        make({})
        TestAccessibility.recordAnnouncements()
        c("wifiPasswordField").text = "correct horse"
        c("wifiPasswordField").textField.forceActiveFocus()
        c("wifiPasswordConfirmField").textField.forceActiveFocus()
        compare(TestAccessibility.announcements(), [])
    }

    function test_tabbing_past_empty_boxes_is_silent() {
        screenReader(true)
        make({})
        TestAccessibility.recordAnnouncements()
        c("wifiPasswordField").textField.forceActiveFocus()
        c("wifiPasswordConfirmField").textField.forceActiveFocus()
        c("wifiHiddenToggle").forceActiveFocus()
        compare(TestAccessibility.announcements(), [])
    }

    function test_a_short_password_is_said_on_leaving_its_box() {
        screenReader(true)
        make({})
        TestAccessibility.recordAnnouncements()
        c("wifiPasswordField").text = "short"
        c("wifiPasswordField").textField.forceActiveFocus()
        c("wifiPasswordConfirmField").textField.forceActiveFocus()
        compare(TestAccessibility.announcements(), ["Password is too short (min 8 characters)"])
    }

    function test_the_error_is_in_the_box_description() {
        make({})
        c("wifiPasswordField").text = "short"
        verify(c("wifiPasswordField").textField.Accessible.description
               .indexOf("Password is too short") === 0)
    }
}
