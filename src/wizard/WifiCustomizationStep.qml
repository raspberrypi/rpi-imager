/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2020 Raspberry Pi Ltd
 */

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Controls
import "../qmlcomponents"
import "components"

import RpiImager

WizardStepBase {
    id: root
    
    // "secure" (WPA2/WPA3) | "wpa3" (WPA3 only) | "open"
    property string wifiMode: "secure"
    property string originalSavedSSID: ""
    property bool hadSavedPassword: false
    property bool showPw: wifiMode !== "open"

    function ssidUnchanged(ssid, prev) { return (ssid || "") === (prev || "") }
    
    title: qsTr("Customisation: Choose Wi‑Fi")
    showSkipButton: !wizardContainer.userRequired
    nextButtonAccessibleDescription: qsTr("Save Wi-Fi settings and continue to next customisation step")
    backButtonAccessibleDescription: qsTr("Return to previous step")
    skipButtonAccessibleDescription: qsTr("Skip all customisation and proceed directly to writing the image")
    
    // Initial focus will automatically go to title, then subtitle (if present), then first control (handled by WizardStepBase)

    // Track whether we've already auto-detected SSID/PSK to avoid re-prompting
    property bool ssidAutoDetected: false
    property string detectedWifiMode: ""
    property string detectedSsid: ""

    // Else rows shown later are skipped by Tab.
    onShowPwChanged: root.requestFocusRebuild()

    function applyDetectedSecurity(ssid) {
        var mode = ImageWriterSingleton.getWifiModeForSSID(ssid)
        console.log("WifiCustomizationStep: detected security:", mode)
        if (mode === "secure" || mode === "wpa3" || mode === "open") {
            root.detectedWifiMode = mode
            root.detectedSsid = ssid
            root.wifiMode = mode
            if (mode === "wpa3")
                ImageWriterSingleton.announceToScreenReader(
                    qsTr("%1 accepts only WPA3, so WPA3 only is selected. Use the latest Raspberry Pi OS, or another OS that supports WPA3.").arg(ssid))
            else if (mode === "open")
                ImageWriterSingleton.announceToScreenReader(
                    qsTr("%1 has no password, so Open is selected.").arg(ssid))
        }
    }

    // Said on leaving a filled password box; an empty confirm is no mismatch yet.
    function announcePasswordError(leavingConfirm) {
        var left = leavingConfirm ? fieldWifiPasswordConfirm : fieldWifiPassword
        var err = passwordErrorMessage()
        if (err === " " || left.text.length === 0)
            return
        if (!leavingConfirm && fieldWifiPasswordConfirm.text.length === 0
                && err === qsTr("Passwords don't match"))
            return
        ImageWriterSingleton.announceToScreenReader(err)
    }

    Component.onCompleted: {
        root.registerFocusGroup("wifi_modes", function() {
            return [tabSecure, tabWpa3, tabOpen]
        }, 0)
        // Labels are automatically skipped when screen reader is not active (via activeFocusOnTab)
        root.registerFocusGroup("wifi_fields", function(){
            var items = [labelSSID, fieldWifiSSID]
            if (showPw) {
                items.push(lblPassword)
                items.push(fieldWifiPassword)
                items.push(lblPasswordConfirm)
                items.push(fieldWifiPasswordConfirm)
            }
            return items
        }, 1)
        root.registerFocusGroup("wifi_options", function(){ return [chkWifiHidden] }, 2)

        // Set SSID placeholder before prefilling text content
        fieldWifiSSID.placeholderText = qsTr("Network name")

        // Prefill from conserved customization settings
        var settings = wizardContainer.customizationSettings

        // Set SSID placeholder first (before setting any text)
        fieldWifiSSID.placeholderText = qsTr("Network name")

        // Then set text values after, so they properly override the placeholder
        if (settings.wifiSSID) {
            fieldWifiSSID.text = settings.wifiSSID
        }

        // If not saved, try to auto-detect the current SSID from the system
        if (fieldWifiSSID.value.length === 0) {
            var detectedSsid = ImageWriterSingleton.getSSID()
            console.log("WifiCustomizationStep: detected SSID:", detectedSsid)
            if (detectedSsid && detectedSsid.length > 0) {
                fieldWifiSSID.text = detectedSsid
                ssidAutoDetected = true
            }
        }
        if (settings.wifiHidden !== undefined) {
            chkWifiHidden.checked = (settings.wifiHidden === true || settings.wifiHidden === "true")
        }

        originalSavedSSID = settings.wifiSSID || ""
        // Remember if a passphrase is already saved (affects placeholder/keep
        // semantics and keychain auto-prefill).
        hadSavedPassword = !!settings.wifiPassword

        // wifiMode: prefer saved value; otherwise infer from whether a password is present
        wifiMode = (settings.wifiMode === "secure" || settings.wifiMode === "wpa3"
                    || settings.wifiMode === "open")
            ? settings.wifiMode
            : "secure"
        if (ssidAutoDetected)
            applyDetectedSecurity(fieldWifiSSID.value)

        // if no saved passphrase, try to prefill a PSK from system
        // IMPORTANT: Only attempt PSK retrieval if we have an SSID (either saved or detected)
        // Pass the SSID to getPSKForSSID() to avoid race condition where SSID detection
        // might fail during the keychain permission dialog on macOS
        if (!hadSavedPassword && fieldWifiSSID.value.length > 0 && wifiMode !== "open") {
            // Auto-populate WiFi password from system keychain when available
            // Only when no passphrase is already saved
            var psk = ImageWriterSingleton.getPSKForSSID(fieldWifiSSID.value)
            if (psk && psk.length > 0) {
                fieldWifiPassword.text = psk
                fieldWifiPasswordConfirm.text = psk
            }
        }

        updatePasswordFieldUI()
        // UpdatePasswordFieldUI already takes care of this
        //root.rebuildFocusOrder()
    }

    // Handle location permission granted after timeout (macOS race condition fix)
    // This is called when the user clicks "Allow" in the macOS location permission dialog
    // after the initial 5-second timeout has expired
    Connections {
        target: ImageWriterSingleton
        function onLocationPermissionGranted() {
            console.log("WifiCustomizationStep: Location permission granted, retrying SSID detection")
            // Only retry if SSID field is still empty (user hasn't manually entered one)
            if (fieldWifiSSID.value.length === 0) {
                var detectedSsid = ImageWriterSingleton.getSSID()
                console.log("WifiCustomizationStep: re-detected SSID:", detectedSsid)
                if (detectedSsid && detectedSsid.length > 0) {
                    fieldWifiSSID.text = detectedSsid
                    root.ssidAutoDetected = true
                    root.applyDetectedSecurity(detectedSsid)
                    root.updatePasswordFieldUI()
                    
                    // Also try to auto-populate the password if we don't have one saved
                    if (!root.hadSavedPassword && root.wifiMode !== "open"
                            && (!fieldWifiPassword.text || fieldWifiPassword.text.length === 0)) {
                        var psk = ImageWriterSingleton.getPSKForSSID(detectedSsid)
                        if (psk && psk.length > 0) {
                            fieldWifiPassword.text = psk
                            fieldWifiPasswordConfirm.text = psk
                        }
                    }
                }
            }
        }
    }

    function updatePasswordFieldUI() {
        var ssid = fieldWifiSSID.value
        var prevSSID = originalSavedSSID

        if (wifiMode === "open") {
            fieldWifiPassword.text = ""
            fieldWifiPassword.enabled = false
            fieldWifiPassword.placeholderText = qsTr("No password (open network)")

            fieldWifiPasswordConfirm.text = ""
            return
        }

        // secure or wpa3
        fieldWifiPassword.enabled = true
        var canKeep = hadSavedPassword && ssidUnchanged(ssid, prevSSID)
        fieldWifiPassword.placeholderText = canKeep
           ? qsTr("Saved (hidden) — leave blank to keep")
           : qsTr("Network password")
    }

    function passwordErrorMessage() {
        if (!showPw) return " ";

        // Gather state
        var ssidNow = fieldWifiSSID.value;
        var canKeep = hadSavedPassword && ssidUnchanged(ssidNow, originalSavedSSID);
        var pwd = fieldWifiPassword.text || "";
        var conf = fieldWifiPasswordConfirm.text || "";

        // Open mode: no errors
        if (wifiMode === "open") return " ";

        // SAE has no raw-key form, so a saved 64-hex key cannot be kept.
        if (canKeep && pwd.length === 0) {
            if (wifiMode === "wpa3" && isHex64(wizardContainer.customizationSettings.wifiPassword || ""))
                return qsTr("WPA3 needs the network password, not a 64-character key");
            return " ";
        }

        // New/changed password is required from here
        // Empty -> prompt explicitly
        if (pwd.length === 0) return qsTr("Enter a password");

        // Detailed validity (mirrors isValidWifiPassword)
        // 64 hex is allowed => if it's 64 chars but not hex, say invalid chars
        if (wifiMode === "wpa3" && isHex64(pwd))
            return qsTr("WPA3 needs the network password, not a 64-character key");
        if (!isHex64(pwd)) {
            if (pwd.length < 8) return qsTr("Password is too short (min 8 characters)");
            if (pwd.length > maxPassphraseLength())
                return wifiMode === "wpa3" ? qsTr("Password is too long (max 128 characters)")
                                           : qsTr("Password is too long (max 63 characters)");
            if (!isAsciiPrintable(pwd)) return qsTr("Password contains unsupported characters");
        }

        // Always enforce match when either field has content (like user customization step)
        if ((conf.length > 0 || pwd.length > 0) && pwd !== conf)
            return qsTr("Passwords don't match");

        // No errors -> keep row height stable
        return " ";
    }

    // Content
    content: [
    ScrollView {
        id: wifiScroll
        // Size explicitly instead of anchors.fill: an anchored height is not an
        // "explicit" height as far as QQuickItem is concerned, so the holder's
        // implicitHeight below would propagate up through ScrollView's implicit
        // size, transiently resize this view and feed back into availableHeight
        // — a binding loop.
        width: parent.width
        height: parent.height
        clip: true
        ScrollBar.vertical.policy: ScrollBar.AsNeeded

        // Smoothly bring a child item into view (vertical)
        function scrollToItem(item, margin) {
            if (!item || !wifiScroll.contentItem) return;
            var flick = wifiScroll.contentItem;              // QQuickFlickable
            var content = flick.contentItem;                 // the inner Item holding children
            if (!content) return;

            var pos = item.mapToItem(content, 0, 0);         // item position in content coords
            var top = pos.y;
            var bottom = top + item.height;
            var m = (margin === undefined ? 12 : margin);

            var viewTop = flick.contentY;
            var viewBottom = viewTop + flick.height;

            if (top < viewTop + m) {
                flick.contentY = Math.max(0, top - m);
            } else if (bottom > viewBottom - m) {
                var target = bottom - flick.height + m;
                flick.contentY = Math.min(target, flick.contentHeight - flick.height);
            }
        }

        // Holder that is at least as tall as the viewport so the content can be
        // vertically centred when it fits, and scroll when it doesn't. Anchoring
        // verticalCenter directly inside the ScrollView's flickable would be a
        // no-op (the flickable content item is sized to the content itself).
        Item {
            id: wifiContentHolder
            width: wifiScroll.availableWidth
            implicitWidth: wifiScroll.availableWidth
            implicitHeight: Math.max(wifiScroll.availableHeight, wifiContentColumn.implicitHeight)

        ColumnLayout {
            id: wifiContentColumn
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.margins: Style.sectionPadding
            spacing: Style.stepContentSpacing

            WizardSectionContainer {
                // Natural-width tabs would set the row's minimum and widen every row
                // past the viewport. Rounded up: layouts floor, eliding by a fraction.
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Style.spacingSmall

                    ImToggleTab {
                        id: tabSecure
                        Layout.fillWidth: true
                        Layout.preferredWidth: Math.ceil(implicitWidth)
                        Layout.maximumWidth: Math.ceil(implicitWidth)
                        Layout.minimumWidth: Style.scaled(48)
                        objectName: "wifiSecureTab"
                        text: qsTr("WPA2/WPA3")
                        accessibleDescription: qsTr("Password-protected network. Choose this for most home and office networks.")
                        active: root.wifiMode === "secure"
                        onClicked: { root.wifiMode = "secure"; updatePasswordFieldUI() }

                        onActiveFocusChanged: {
                            if (activeFocus) wifiScroll.scrollToItem(this);
                        }
                    }

                    ImToggleTab {
                        id: tabWpa3
                        Layout.fillWidth: true
                        Layout.preferredWidth: Math.ceil(implicitWidth)
                        Layout.maximumWidth: Math.ceil(implicitWidth)
                        Layout.minimumWidth: Style.scaled(48)
                        objectName: "wifiWpa3Tab"
                        text: qsTr("WPA3 only")
                        accessibleDescription: wpa3Note.visible
                            ? wpa3Note.text
                            : qsTr("Only for a router set to accept the newest WPA3 security alone. If unsure, choose the first option.")
                        active: root.wifiMode === "wpa3"
                        onClicked: { root.wifiMode = "wpa3"; updatePasswordFieldUI() }

                        onActiveFocusChanged: {
                            if (activeFocus) wifiScroll.scrollToItem(this);
                        }
                    }

                    ImToggleTab {
                        id: tabOpen
                        Layout.fillWidth: true
                        Layout.preferredWidth: Math.ceil(implicitWidth)
                        Layout.maximumWidth: Math.ceil(implicitWidth)
                        Layout.minimumWidth: Style.scaled(48)
                        objectName: "wifiOpenTab"
                        text: qsTr("Open")
                        accessibleDescription: qsTr("Network with no password, such as some public hotspots.")
                        active: root.wifiMode === "open"
                        onClicked: { root.wifiMode = "open"; updatePasswordFieldUI() }

                        onActiveFocusChanged: {
                            if (activeFocus) wifiScroll.scrollToItem(this);
                        }
                    }

                    Item { Layout.fillWidth: true }
                }

                // Not a Tab stop: the WPA3 tab reads it out.
                Text {
                    id: wpa3Note
                    objectName: "wifiWpa3Note"
                    // Detected only, to save height.
                    visible: root.wifiMode === "wpa3" && root.detectedWifiMode === "wpa3"
                             && fieldWifiSSID.value === root.detectedSsid
                    Layout.fillWidth: true
                    textFormat: Text.PlainText
                    wrapMode: Text.WordWrap
                    font.pointSize: Style.fontSizeDescription
                    color: Style.textDescriptionColor
                    text: qsTr("This network only accepts WPA3. Use the latest Raspberry Pi OS, or another OS that supports WPA3.")
                }

                // No explicit enable checkbox; intent is inferred from inputs
                WizardFormGrid {
                    Layout.fillWidth: true

                    WizardFormLabel {
                        id: labelSSID
                        text: qsTr("SSID:")
                        accessibleDescription: qsTr("Enter the network name (SSID) of your Wi-Fi network. This is the name that appears when you search for available networks.")
                    }

                    ImTextField {
                        id: fieldWifiSSID
                        objectName: "wifiSsidField"
                        Layout.fillWidth: true
                        font.pointSize: Style.fontSizeInput
                        trimWhitespace: true
                        onTextChanged: updatePasswordFieldUI()
                        onActiveFocusChanged: {
                            if (activeFocus)
                                wifiScroll.scrollToItem(this);
                        }
                    }

                    WizardFormLabel {
                        id: lblPassword
                        text: CommonStrings.password
                        visible: root.showPw
                        accessibleDescription: {
                            var canKeep = root.hadSavedPassword && ssidUnchanged(fieldWifiSSID.value, root.originalSavedSSID)
                            return canKeep 
                                ? (root.wifiMode === "wpa3"
                                   ? qsTr("Enter a new Wi-Fi password, or leave blank to keep the previously saved password. Must be 8 to 128 characters.")
                                   : qsTr("Enter a new Wi-Fi password, or leave blank to keep the previously saved password. Must be 8 to 63 characters."))
                                : (root.wifiMode === "wpa3"
                                   ? qsTr("Enter your Wi-Fi network password. Must be 8 to 128 characters. You will need to re-enter it in the next field to confirm.")
                                   : qsTr("Enter your Wi-Fi network password. Must be 8 to 63 characters. You will need to re-enter it in the next field to confirm."))
                        }
                    }

                    ImPasswordField {
                        id: fieldWifiPassword
                        accessibleLabel: lblPassword
                        objectName: "wifiPasswordField"
                        Layout.fillWidth: true
                        font.pointSize: Style.fontSizeInput
                        visible: root.showPw

                        accessibleDescription: pwdHint.text !== " " ? pwdHint.text : ""
                        textField.onActiveFocusChanged: {
                            if (textField.activeFocus)
                                wifiScroll.scrollToItem(fieldWifiPassword);
                            else
                                root.announcePasswordError(false)
                        }
                        textField.onTextChanged: {
                            updatePasswordFieldUI()
                            wifiScroll.scrollToItem(fieldWifiPassword)
                        }
                    }

                    /* Confirm password row */
                    WizardFormLabel {
                        id: lblPasswordConfirm
                        text: qsTr("Confirm password:")
                        visible: root.showPw
                        accessibleDescription: {
                            var canKeep = root.hadSavedPassword && ssidUnchanged(fieldWifiSSID.value, root.originalSavedSSID)
                            return canKeep 
                                ? qsTr("Re-enter the new Wi-Fi password to confirm, or leave blank to keep the previously saved password.")
                                : qsTr("Re-enter the Wi-Fi password to confirm it matches.")
                        }
                    }

                    ImPasswordField {
                        id: fieldWifiPasswordConfirm
                        accessibleLabel: lblPasswordConfirm
                        objectName: "wifiPasswordConfirmField"
                        Layout.fillWidth: true
                        font.pointSize: Style.fontSizeInput
                        placeholderText: {
                            var canKeep = root.hadSavedPassword && ssidUnchanged(fieldWifiSSID.value, root.originalSavedSSID)
                            return canKeep ? qsTr("Re-enter to change password") : qsTr("Re-enter password")
                        }
                        visible: root.showPw
                        accessibleDescription: pwdHint.text !== " " ? pwdHint.text : ""
                        textField.onActiveFocusChanged: {
                            if (textField.activeFocus)
                                wifiScroll.scrollToItem(fieldWifiPasswordConfirm);
                            else
                                root.announcePasswordError(true)
                        }
                        textField.onTextChanged: {
                            // keep scroll behavior pleasant while typing
                            wifiScroll.scrollToItem(fieldWifiPasswordConfirm);
                        }
                    }

                    // Empty label to maintain grid alignment
                    Item { width: 1; height: 1; visible: root.showPw }

                    Text {
                        id: pwdHint
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        Layout.columnSpan: 1
                        visible: root.showPw
                        wrapMode: Text.WordWrap
                        text: passwordErrorMessage()
                        color: (text === " ") ? "transparent" : Style.formLabelErrorColor
                        font.pointSize: Style.fontSizeDescription

                        // lock a minimum height so even " " keeps the same line height
                        // TextMetrics is lighter than FontMetrics in Controls:
                        TextMetrics { id: pwdHintMetrics; font: pwdHint.font; text: "X" }
                        Layout.preferredHeight: pwdHintMetrics.height
                    }

                    ImCheckBox {
                        id: chkWifiHidden
                        objectName: "wifiHiddenToggle"
                        text: qsTr("Hidden SSID")
                        Accessible.description: qsTr("Tick this if your network's name doesn't appear in the list of networks on your phone or computer.")

                        onActiveFocusChanged: {
                            if (activeFocus)
                                wifiScroll.scrollToItem(this);
                        }
                    }
                }
            }
        }
        }
    }
    ]
    
    // WPA2/3 passphrase validation helpers
    function isAsciiPrintable(text) {
        for (var i = 0; i < text.length; i++) {
            var code = text.charCodeAt(i)
            if (code < 32 || code > 126) {
                return false
            }
        }
        return true
    }

    function isHex64(text) {
        return /^[0-9A-Fa-f]{64}$/.test(text)
    }

    // WPA2 stops at 63; SAE has none, so 128 is ours, as run_wifi_sim.sh tests.
    function maxPassphraseLength() {
        return wifiMode === "wpa3" ? 128 : 63
    }

    function isValidWifiPassword(text) {
        if (!text || text.length === 0) {
            // Allow open networks
            return true
        }
        if (isHex64(text)) {
            return true
        }
        return text.length >= 8 && text.length <= maxPassphraseLength() && isAsciiPrintable(text)
    }

    // Validation: allow proceed when
    // - SSID entered and either a new passphrase provided or a saved one exists; or
    // - all WiFi fields are empty (skip)
    nextButtonEnabled: (function(){
        var haveSSID = fieldWifiSSID.value.length > 0
        if (!haveSSID) return true  // allow skipping by leaving fields empty

        if (wifiMode === "open") return true

        // secure / wpa3
        var ssidNow = fieldWifiSSID.value
        var canKeep = hadSavedPassword && ssidUnchanged(ssidNow, originalSavedSSID)
        var pwd = fieldWifiPassword.text || ""

        // If we *can* keep and user left blank, OK
        if (canKeep && pwd.length === 0) {
            return !(wifiMode === "wpa3"
                     && isHex64(wizardContainer.customizationSettings.wifiPassword || ""))
        }

        // Need a new password -> must be valid and must match confirm (like user customization step)
        if (pwd.length === 0) return false
        if (!root.isValidWifiPassword(pwd)) return false
        if (wifiMode === "wpa3" && isHex64(pwd)) return false

        // Always check that passwords match
        if (pwd !== (fieldWifiPasswordConfirm.text || "")) return false
        return true
    })()

    // Save settings when moving to next step
    onNextClicked: {
        var ssid = fieldWifiSSID.value
        var pwd = fieldWifiPassword.text
        var prevSSID = wizardContainer.customizationSettings.wifiSSID || ""
        var hidden = chkWifiHidden.checked
        var hadPasswordBefore = !!wizardContainer.customizationSettings.wifiPassword
        var sameSSID = ssidUnchanged(ssid, prevSSID)

        // Stored in the clear: NetworkManager needs the passphrase itself to
        // negotiate WPA3/SAE, so it cannot be pre-derived into a PSK.
        var havePassword = false
        if (ssid.length > 0 && wifiMode !== "open" && pwd.length > 0) {
            // extra safety; normally unreachable because nextButtonEnabled prevents this
            if (pwd !== fieldWifiPasswordConfirm.text) return;
            havePassword = true
        }

        // Update conserved customization settings (runtime state)
        wizardContainer.customizationSettings.wifiMode = wifiMode
        
        // Handle SSID and password
        if (ssid.length > 0) {
            wizardContainer.customizationSettings.wifiSSID = ssid
            wizardContainer.customizationSettings.wifiSsidOctetsBase64 = ImageWriterSingleton.wifiSsidOctetsBase64(ssid)

            if (wifiMode === "open") {
               // always clear in open mode
               delete wizardContainer.customizationSettings.wifiPassword
            } else if (havePassword) {
               // overwrite with the newly entered passphrase
               wizardContainer.customizationSettings.wifiPassword = pwd
            } else if (hadPasswordBefore && sameSSID) {
               // keep the existing passphrase (do nothing)
            } else {
               // no password provided and can't keep -> ensure cleared
               delete wizardContainer.customizationSettings.wifiPassword
            }

            wizardContainer.customizationSettings.wifiHidden = hidden
            wizardContainer.wifiConfigured = true
        } else {
            // No SSID -> clear SSID and password settings
            delete wizardContainer.customizationSettings.wifiSSID
            delete wizardContainer.customizationSettings.wifiSsidOctetsBase64
            delete wizardContainer.customizationSettings.wifiPassword
            delete wizardContainer.customizationSettings.wifiHidden
            wizardContainer.wifiConfigured = false
        }
        
        // Also persist for future sessions
        var saved = ImageWriterSingleton.getSavedCustomisationSettings()
        saved.wifiMode = wifiMode
        if (ssid.length > 0) {
            saved.wifiSSID = ssid
            saved.wifiSsidOctetsBase64 = ImageWriterSingleton.wifiSsidOctetsBase64(ssid)
            if (wifiMode === "open") {
               delete saved.wifiPassword
            } else if (havePassword) {
               saved.wifiPassword = pwd
            } else if (hadPasswordBefore && sameSSID) {
               // keep existing persisted passphrase
            } else {
               delete saved.wifiPassword
            }
            saved.wifiHidden = hidden
        } else {
            delete saved.wifiSSID
            delete saved.wifiSsidOctetsBase64
            delete saved.wifiPassword
            delete saved.wifiHidden
        }
        ImageWriterSingleton.setSavedCustomisationSettings(saved)
        // Do not log sensitive data
    }
    
    // Handle skip button
    // Skipping means skipping all of it, wherever the button is pressed.
    onSkipClicked: wizardContainer.skipAllCustomisation()
} 
