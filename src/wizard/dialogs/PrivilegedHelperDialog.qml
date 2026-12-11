/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 */

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import "../../qmlcomponents"
import RpiImager

// Four states served by one dialog:
//
//   1. NeedsInstall  – SMAppService has never been registered for this
//      bundle. The "Continue" button calls the C++ side which invokes
//      SMAppService.register(); macOS shows its native "Allow in
//      Background?" sheet immediately afterwards.
//
//   2. NeedsApproval – Already registered but the user must flip the
//      toggle in System Settings (either they declined the first
//      prompt, or they disabled it later). Offers a deep-link button
//      that opens the Login Items pane.
//
//   3. Unknown – Registered/enabled according to SMAppService but the
//      helper did not respond over XPC (disabled in Background Items,
//      mismatched/unsigned build, etc.).
//
//   4. NeedsRepair – Enabled, and this build is one the helper would
//      accept, yet macOS is not starting it. Offers a fresh registration.
//
// The owning view binds `state` to ImageWriter.privilegedHelperState
// and shows the dialog for every state but Ready and Unavailable.
BaseDialog {
    id: root

    property int helperState: 0   // ImageWriter.PrivilegedHelperState enum
    property string installError: ""
    // Login Items and approval exist only on macOS; elsewhere Continue
    // starts the helper, through UAC or polkit.
    readonly property bool isMac: Qt.platform.os === "osx"
    onHelperStateChanged: installError = ""
    readonly property bool isNeedsInstall:
        helperState === ImageWriterSingleton.NeedsInstall
    readonly property bool isNeedsApproval:
        helperState === ImageWriterSingleton.NeedsApproval
    readonly property bool isNeedsAttention:
        helperState === ImageWriterSingleton.Unknown
    // Enabled in System Settings, yet macOS cannot start it. Imager has
    // already registered it afresh once by the time this shows.
    readonly property bool isNeedsRepair:
        helperState === ImageWriterSingleton.NeedsRepair

    function escapePressed() {
        root.reject()
    }

    Component.onCompleted: {
        registerFocusGroup("content", function(){
            return root.installError.length > 0
                   ? [titleText, descriptionText, hintText, errorText]
                   : [titleText, descriptionText, hintText]
        }, 0)
        registerFocusGroup("buttons", function(){
            if (root.isNeedsRepair) {
                return [cancelButton, openSettingsButton, repairButton]
            }
            if (root.isMac && (root.isNeedsApproval || root.isNeedsAttention)) {
                return [cancelButton, openSettingsButton]
            }
            return [cancelButton, primaryButton]
        }, 1)
    }

    Text {
        id: titleText
        textFormat: Text.PlainText
        objectName: "helperDialogTitle"
        text: root.isNeedsRepair
              ? qsTr("Privileged Helper not responding")
              : root.isNeedsAttention
              ? qsTr("Privileged Helper unavailable")
              : (root.isNeedsApproval
                 ? qsTr("Allow Raspberry Pi Imager Privileged Helper")
                 : qsTr("Privileged Helper required"))
        font.pointSize: Style.fontSizeHeading
        font.family: Style.fontFamilyBold
        font.bold: true
        color: Style.formLabelColor
        Layout.fillWidth: true
        Accessible.role: Accessible.Heading
        Accessible.name: text
    }

    Text {
        id: descriptionText
        textFormat: Text.PlainText
        objectName: "helperDialogDescription"
        text: root.isNeedsRepair
              ? qsTr("macOS has the privileged helper enabled, but is not "
                     + "starting it. This can happen after replacing "
                     + "Raspberry Pi Imager with a different version.\n\n"
                     + "Raspberry Pi Imager tried registering the helper "
                     + "again, and it still did not respond.")
              : !root.isMac
              ? (root.isNeedsAttention
                 ? qsTr("Raspberry Pi Imager could not communicate with its "
                        + "privileged helper, which is required to unmount "
                        + "and write to storage devices.")
                 : qsTr("Raspberry Pi Imager uses a privileged helper to "
                        + "write to storage devices safely. Your system will "
                        + "ask for permission to start it."))
              : root.isNeedsAttention
              ? qsTr("Raspberry Pi Imager could not communicate with its "
                     + "privileged helper service, which is required to "
                     + "unmount and write to storage devices.\n\n"
                     + "This usually means the helper is disabled under "
                     + "Login Items, or you are running an unsigned build "
                     + "that cannot talk to the installed helper.")
              : (root.isNeedsApproval
                 ? qsTr("Raspberry Pi Imager has a privileged helper service "
                        + "that handles writing to your storage device, but "
                        + "macOS is currently blocking it.\n\n"
                        + "Please enable \"Raspberry Pi Imager\" under "
                        + "Allow in the Background, then return to this app.")
                 : qsTr("Raspberry Pi Imager uses a privileged helper "
                        + "service to write to storage devices safely. "
                        + "macOS will ask you to allow it in the next step.\n\n"
                        + "You only need to do this once - the helper is "
                        + "automatically launched when needed and exits "
                        + "when you're done."))
        wrapMode: Text.WordWrap
        color: Style.textDescriptionColor
        font.pointSize: Style.fontSizeDescription
        Layout.fillWidth: true
        Accessible.role: Accessible.StaticText
        Accessible.name: text
    }

    Text {
        id: hintText
        textFormat: Text.PlainText
        objectName: "helperDialogHint"
        text: root.isNeedsRepair
              ? qsTr("Try again, or turn Raspberry Pi Imager off and on under "
                     + "General → Login Items & Extensions → Allow in the "
                     + "Background. Restarting your Mac also clears it.")
              : !root.isMac
              ? (Qt.platform.os === "windows"
                 ? qsTr("Windows will ask through User Account Control.")
                 : qsTr("You will be asked for your password."))
              : root.isNeedsAttention
              ? qsTr("Use the signed app from /Applications if you are "
                     + "developing locally, or enable the helper under "
                     + "General → Login Items & Extensions → Allow in the Background.")
              : (root.isNeedsApproval
                 ? qsTr("Look for it under General → Login Items & Extensions → Allow in the Background.")
                 : qsTr("The system prompt may appear behind this window."))
        visible: text.length > 0
        wrapMode: Text.WordWrap
        color: Style.textMetadataColor
        font.pointSize: Style.fontSizeSmall
        Layout.fillWidth: true
        Accessible.role: Accessible.StaticText
        Accessible.name: text
    }

    Text {
        id: errorText
        textFormat: Text.PlainText
        objectName: "helperDialogError"
        text: root.installError
        visible: text.length > 0
        wrapMode: Text.WordWrap
        color: Style.formLabelErrorColor
        font.pointSize: Style.fontSizeSmall
        Layout.fillWidth: true
        Accessible.role: Accessible.AlertMessage
        Accessible.name: text
    }

    RowLayout {
        Layout.fillWidth: true
        spacing: Style.spacingMedium
        Item { Layout.fillWidth: true }

        ImButton {
            id: cancelButton
            text: qsTr("Cancel")
            accessibleDescription: qsTr("Dismiss this dialog without installing or enabling the helper")
            Layout.preferredWidth: 100
            activeFocusOnTab: true
            onClicked: root.reject()
        }

        ImButtonRed {
            id: openSettingsButton
            objectName: "helperDialogOpenSettings"
            visible: root.isNeedsRepair
                     || (root.isMac && (root.isNeedsApproval || root.isNeedsAttention))
            text: qsTr("Open System Settings")
            accessibleDescription: qsTr("Open the Login Items pane in System Settings so you can allow the helper")
            Layout.preferredWidth: 200
            activeFocusOnTab: true
            onClicked: {
                if (ImageWriterSingleton) ImageWriterSingleton.openLoginItemsSettings()
                // Don't close - let the user toggle in Settings and
                // return. ImageWriter.privilegedHelperStateChanged will
                // close us when state transitions to Ready.
            }
        }

        ImButtonRed {
            id: repairButton
            objectName: "helperDialogRepair"
            visible: root.isNeedsRepair
            text: qsTr("Try again")
            accessibleDescription: qsTr("Register the privileged helper with macOS again")
            Layout.preferredWidth: 130
            activeFocusOnTab: true
            onClicked: {
                root.installError = ImageWriterSingleton
                    ? ImageWriterSingleton.repairPrivilegedHelper() : ""
            }
        }

        ImButtonRed {
            id: primaryButton
            objectName: "helperDialogContinue"
            visible: root.isNeedsInstall || (!root.isMac && root.isNeedsAttention)
            text: qsTr("Continue")
            accessibleDescription: qsTr("Ask the system to allow the privileged helper")
            Layout.preferredWidth: 130
            activeFocusOnTab: true
            // Stays open: the new state turns it into the approval
            // dialog, or closes it once the helper is ready.
            onClicked: {
                root.installError = ImageWriterSingleton
                    ? ImageWriterSingleton.installPrivilegedHelper() : ""
            }
        }
    }
}
