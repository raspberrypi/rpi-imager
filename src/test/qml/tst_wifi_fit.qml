/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * WifiCustomizationStep at the default window size: nothing may run past the
 * right edge or be elided. A row that cannot shrink widens every row beside it.
 */

import QtQuick
import QtQuick.Controls
import QtTest
import RpiImager

TestCase {
    id: testCase
    name: "WifiFit"
    when: windowShown
    // The 680 x 450 default window less the 200-pixel sidebar.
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

    function init() {
        fakeContainer.customizationSettings = ({})
        step = stepComponent.createObject(testCase)
        verify(step)
    }

    function cleanup() {
        if (step) { step.destroy(); step = null }
    }

    function overflowing(item, rightEdge) {
        var found = []
        for (var i = 0; i < item.children.length; i++) {
            var c = item.children[i]
            if (!c.visible || c.width <= 0) continue
            var right = c.mapToItem(step, c.width, 0).x
            if (right > rightEdge + 0.5)
                found.push(c.toString().split("(")[0] + " " + (c.objectName || c.text || "") + " ends at " + right)
            if (c.truncated === true)
                found.push("\"" + c.text + "\" is elided")
            found = found.concat(overflowing(c, rightEdge))
        }
        return found
    }

    function checkFits(mode) {
        var tab = findChild(step, mode)
        verify(tab, mode)
        tab.clicked()
        findChild(step, "wifiSsidField").text = "Pi Towers"
        // Typed text floats the placeholders and shows the reveal button.
        findChild(step, "wifiPasswordField").text = "correct horse"
        waitForRendering(step)
        var scroll = findChild(step, "wifiPasswordField")
        // The ScrollView's viewport is the visible area.
        var view = scroll
        while (view && !(view instanceof ScrollView)) view = view.parent
        verify(view, "found the scroll view")
        var rightEdge = view.mapToItem(step, view.width, 0).x
        compare(overflowing(view.contentItem, rightEdge), [], mode + " fits")
    }

    function test_secure_tab_fits() { checkFits("wifiSecureTab") }
    function test_wpa3_tab_fits() { checkFits("wifiWpa3Tab") }
    function test_open_tab_fits() { checkFits("wifiOpenTab") }

    function test_reveal_icon_is_visible() {
        findChild(step, "wifiPasswordField").text = "correct horse"
        waitForRendering(step)
        var eye = findChild(step, "passwordRevealButton")
        verify(eye && eye.visible)
        verify(eye.contentItem.width >= 16, "icon is " + eye.contentItem.width + " px wide")
    }

    function test_detected_wpa3_note_fits() {
        step.detectedSsid = "Pi Towers"
        step.detectedWifiMode = "wpa3"
        checkFits("wifiWpa3Tab")
        verify(findChild(step, "wifiWpa3Note").visible)
    }
}
