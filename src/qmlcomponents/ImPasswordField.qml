/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 */

import QtQuick
import QtQuick.Controls
import RpiImager

pragma ComponentBehavior: Bound

/**
 * A password input field with an optional "show/hide password" eye icon toggle.
 * 
 * The eye icon is only shown when the user has entered text (text.length > 0),
 * NOT when a password is loaded from saved settings.
 */
Item {
    id: root

    // Public API (forwards from internal TextField)
    property alias text: textField.text
    // Control characters are always scrubbed by ImTextField; trimWhitespace stays
    // at its default of false here, since surrounding spaces are a legitimate part
    // of a secret. Callers can still read `value` for symmetry with ImTextField.
    property alias trimWhitespace: textField.trimWhitespace
    readonly property string value: textField.value
    property alias placeholderText: textField.placeholderText
    property alias font: textField.font
    property alias enabled: textField.enabled
    property alias readOnly: textField.readOnly
    property alias validator: textField.validator
    
    // Forward the internal TextField for focus management and activeFocus access
    // Note: activeFocus is FINAL on Item, so access it via textField.activeFocus
    property alias textField: textField
    
    // Convenience read-only property to check if the text field has focus
    readonly property bool textFieldHasFocus: textField.activeFocus
    
    // Accessibility
    property string accessibleDescription: ""
    // Qt blanks a password box's name once a screen reader is on; the
    // Label relation to this item still reaches VoiceOver, NVDA and Orca.
    property Item accessibleLabel: null
    onAccessibleLabelChanged: if (accessibleLabel) textField.Accessible.labelledBy = accessibleLabel
    
    // Control whether the eye icon should be shown
    // Set to false to hide the eye icon (e.g., when password is loaded from settings and field is empty)
    property bool showToggle: true
    
    // Internal state for password visibility
    property bool passwordVisible: false

    // Layout
    implicitHeight: textField.implicitHeight
    implicitWidth: 200

    // Enable tab navigation to this field
    activeFocusOnTab: true
    focusPolicy: Qt.TabFocus

    // Accessibility lives on the inner ImTextField only. Decorating both the
    // wrapping Item and the inner field as EditableText creates two
    // QAccessibleInterfaces for the same control, which has been observed to
    // crash VoiceOver on macOS during focus transitions (issue #1607).
    Accessible.ignored: true

    ImTextField {
        id: textField
        anchors.fill: parent
        
        // Toggle between password and normal mode
        echoMode: root.passwordVisible ? TextInput.Normal : TextInput.Password
        
        // Make room for the eye icon button
        rightPadding: root.eyeToggleVisible ? eyeButton.width + 8 : 12
        
        // Accessibility: update the description when toggle state changes
        Accessible.description: {
            var base = root.accessibleDescription
            if (root.eyeToggleVisible) {
                // Mac keyboards send F2 only with Fn by default.
                var mac = Qt.platform.os === "osx" || Qt.platform.os === "macos"
                var toggleHint = root.passwordVisible
                    ? (mac ? qsTr("Password is visible. Press Fn-F2 to hide.") : qsTr("Password is visible. Press F2 to hide."))
                    : (mac ? qsTr("Password is hidden. Press Fn-F2 to show.") : qsTr("Password is hidden. Press F2 to show."))
                return base ? base + " " + toggleHint : toggleHint
            }
            return base
        }
        
        // Handle keyboard shortcut to toggle visibility
        Keys.onPressed: function(event) {
            if (event.key === Qt.Key_F2 && root.eyeToggleVisible) {
                root.passwordVisible = !root.passwordVisible
                event.accepted = true
            }
            // Forward Tab/Shift+Tab navigation to parent Item's KeyNavigation
            else if (event.key === Qt.Key_Tab) {
                var nextItem = event.modifiers & Qt.ShiftModifier 
                    ? root.KeyNavigation.backtab 
                    : root.KeyNavigation.tab
                if (nextItem) {
                    nextItem.forceActiveFocus()
                    event.accepted = true
                }
            }
        }
    }
    
    // Computed property: show eye icon only when user has entered text
    readonly property bool eyeToggleVisible: showToggle && textField.text.length > 0
    
    // Eye icon toggle button - using Button for proper accessibility
    Button {
        id: eyeButton
        objectName: "passwordRevealButton"
        
        anchors.right: textField.right
        anchors.rightMargin: 4
        anchors.verticalCenter: textField.verticalCenter
        
        // Match the text field height for a balanced look
        height: textField.height - 8
        // Every pixel here comes off the floating label at the default window size.
        width: Math.min(height, Style.scaled(32))
        padding: 0
        // Material sets each side, overriding padding, and left the icon 8 px.
        leftPadding: 2
        rightPadding: 2
        
        visible: root.eyeToggleVisible
        opacity: root.eyeToggleVisible ? 1.0 : 0.0
        
        // Don't include in normal tab order - use F2 shortcut instead
        // This keeps focus flow simple: tab moves between fields, F2 toggles visibility
        focusPolicy: Qt.NoFocus
        
        Behavior on opacity {
            NumberAnimation { duration: PlatformHelper.prefersReducedMotion ? 0 : 150 }
        }
        
        // Accessibility
        Accessible.role: Accessible.Button
        Accessible.name: root.passwordVisible ? qsTr("Hide password") : qsTr("Show password")
        Accessible.description: root.passwordVisible 
            ? qsTr("Password is currently visible. Activate to hide it.")
            : qsTr("Password is currently hidden. Activate to show it.")
        
        background: Rectangle {
            radius: 4
            color: eyeButton.hovered ? Style.buttonHoveredBackgroundColor : "transparent"
            border.width: eyeButton.visualFocus ? Style.focusOutlineWidth : 0
            border.color: Style.focusOutlineColor
        }
        
        contentItem: Image {
            id: eyeIcon
            // Fill most of the button, leaving a small margin
            width: eyeButton.width - 4
            height: eyeButton.height - 4
            source: root.passwordVisible ? "../icons/ic_eye_hidden_24px.svg" : "../icons/ic_eye_visible_24px.svg"
            fillMode: Image.PreserveAspectFit
            smooth: true
            antialiasing: true
            anchors.centerIn: parent
        }
        
        onClicked: {
            root.passwordVisible = !root.passwordVisible
            // Return focus to the text field
            textField.forceActiveFocus()
        }
    }
    
    // Focus handling - delegate to the text field
    onActiveFocusChanged: {
        if (activeFocus) {
            textField.forceActiveFocus()
        }
    }
    
    // Sync KeyNavigation from parent Item to textField
    // This ensures Tab navigation works correctly since focus is on textField but KeyNavigation is set on Item
    function syncKeyNavigation() {
        if (root.KeyNavigation && textField.KeyNavigation) {
            textField.KeyNavigation.tab = root.KeyNavigation.tab
            textField.KeyNavigation.backtab = root.KeyNavigation.backtab
        }
    }
    
    Component.onCompleted: {
        if (accessibleLabel)
            textField.Accessible.labelledBy = accessibleLabel
        // Sync after a short delay to ensure WizardStepBase has finished setting KeyNavigation
        Qt.callLater(function() {
            syncKeyNavigation()
        })
    }
    
    // Also sync when textField gets focus (in case KeyNavigation was set after Component.onCompleted)
    Connections {
        target: textField
        function onActiveFocusChanged() {
            if (textField.activeFocus) {
                Qt.callLater(syncKeyNavigation)
            }
        }
    }
}

