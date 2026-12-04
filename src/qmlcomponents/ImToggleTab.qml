/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2025 Raspberry Pi Ltd
 */
pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls

import RpiImager

Button {
    id: control

    // Externally drive which tab is "on"
    property bool active: false

    // Controls reports its own checked state to screen readers, not the
    // attached one. A click must not flip it: the step decides.
    checkable: true
    checked: active
    onToggled: checked = Qt.binding(function() { return control.active })
    
    // Allow instances to provide a custom accessibility description
    property string accessibleDescription: ""
    
    font.family: Style.fontFamily
    font.pointSize: Style.fontSizeSm
    font.capitalization: Font.AllUppercase
    // Material's 24 makes three tabs wider than the default window. Material
    // sets each side, so horizontalPadding alone loses.
    leftPadding: Style.spacingSmall
    rightPadding: Style.spacingSmall

    // Background matches ImButton when inactive, ImButtonRed when active
    background: Rectangle {
        color: control.enabled
              ? (control.active
                   ? (control.activeFocus
                        ? Style.button2HoveredBackgroundColor
                        : (control.hovered ? Style.button2HoveredBackgroundColor : Style.button2BackgroundColor))
                   : (control.activeFocus
                        ? Style.buttonFocusedBackgroundColor
                        : (control.hovered ? Style.buttonHoveredBackgroundColor : Style.buttonBackgroundColor)))
              : Qt.rgba(0, 0, 0, 0.1)
        radius: Style.cornerRadius(4)
        border.color: (control.enabled && !control.active) ? Style.popupBorderColor : "transparent"
        border.width: control.active ? 0 : 1
        antialiasing: true  // Smooth edges at non-integer scale factors
        clip: true  // Prevent content overflow at non-integer scale factors
    }

    contentItem: Text {
        text: control.text
        font: control.font
        color: control.enabled
              ? (control.active
                   ? ((control.activeFocus || control.hovered) ? Style.raspberryRed : Style.button2ForegroundColor)
                   : Style.buttonForegroundColor)
              : Qt.rgba(0, 0, 0, 0.3)
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
        elide: Text.ElideRight
    }

    activeFocusOnTab: true
    focusPolicy: Qt.TabFocus
    
    // A radio button, so readers announce selection and "2 of 3" themselves.
    // The description stays in the name: VoiceOver reads names more reliably.
    Accessible.role: Accessible.RadioButton
    Accessible.name: accessibleDescription !== "" ? text + ", " + accessibleDescription : text
    Accessible.description: ""
    Accessible.onPressAction: if (control.enabled) control.clicked()
    Accessible.onToggleAction: if (control.enabled) control.clicked()
    
    Keys.onEnterPressed: clicked()
    Keys.onReturnPressed: clicked()
}
