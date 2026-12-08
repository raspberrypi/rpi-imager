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
    
    // Allow instances to provide a custom accessibility description
    property string accessibleDescription: ""
    
    font.family: Style.fontFamily
    font.pointSize: Style.fontSizeSm
    font.capitalization: Font.AllUppercase

    // Fill says which tab is selected and nothing else. Focus used to tint
    // it too, so a focused selection and a focused alternative each looked
    // like the other. Focus is the outline, drawn only for keyboard use.
    background: Rectangle {
        color: !control.enabled
               ? Qt.rgba(0, 0, 0, 0.1)
               : control.active
                 ? Style.button2BackgroundColor
                 : (control.hovered ? Style.buttonHoveredBackgroundColor : Style.buttonBackgroundColor)
        radius: Style.cornerRadius(4)
        border.color: (control.enabled && !control.active) ? Style.popupBorderColor : "transparent"
        border.width: control.active ? 0 : 1
        antialiasing: true  // Smooth edges at non-integer scale factors

        Rectangle {
            objectName: "focusOutline"
            anchors.fill: parent
            anchors.margins: -(Style.focusOutlineWidth + 1)
            radius: parent.radius + Style.focusOutlineWidth + 1
            color: "transparent"
            border.color: Style.focusOutlineColor
            border.width: Style.focusOutlineWidth
            visible: control.visualFocus
            antialiasing: true
        }
    }

    contentItem: Text {
        text: control.text
        font: control.font
        color: control.enabled
              ? (control.active ? Style.button2ForegroundColor : Style.buttonForegroundColor)
              : Qt.rgba(0, 0, 0, 0.3)
        horizontalAlignment: Text.AlignHCenter
        verticalAlignment: Text.AlignVCenter
    }

    activeFocusOnTab: true
    focusPolicy: Qt.TabFocus
    
    // Accessibility properties
    Accessible.role: Accessible.Button
    Accessible.name: {
        // Combine text with description in name since VoiceOver reads name more reliably
        var name = text
        var desc = accessibleDescription
        if (!enabled && desc !== "") {
            return name + ", " + desc + " (disabled)"
        } else if (!enabled) {
            return name + " (disabled)"
        } else if (active && desc !== "") {
            return name + ", " + desc + " (currently selected)"
        } else if (active) {
            return name + " (currently selected)"
        } else if (desc !== "") {
            return name + ", " + desc
        } else {
            return name
        }
    }
    Accessible.description: ""
    Accessible.onPressAction: if (control.enabled) control.clicked()
    
    Keys.onEnterPressed: clicked()
    Keys.onReturnPressed: clicked()
}
