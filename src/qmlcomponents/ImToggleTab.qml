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
