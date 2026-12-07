/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * PrivilegedHelperDialog: one dialog, a different remedy for each state.
 *
 * A helper macOS has enabled but cannot start used to be reported as one
 * waiting for approval, sending the user to a switch that was already on.
 */

import QtQuick
import QtQuick.Controls
import QtTest
import RpiImager

TestCase {
    id: testCase
    name: "PrivilegedHelperDialog"
    when: windowShown
    width: 900
    height: 700
    visible: true

    Component { id: dialogComponent; PrivilegedHelperDialog {} }

    property var dialog: null

    function show(state) {
        dialog = dialogComponent.createObject(testCase, { helperState: state })
        verify(dialog, "the dialog was created")
        dialog.open()
        tryVerify(function () { return dialog.opened }, 3000, "the dialog opened")
    }

    function cleanup() {
        if (dialog) {
            dialog.close()
            dialog.destroy()
            dialog = null
        }
    }

    function part(name) {
        const found = findChild(dialog.contentItem, name) || findChild(dialog, name)
        verify(found, name + " exists")
        return found
    }

    function test_a_helper_that_will_not_start_is_not_called_unapproved() {
        show(ImageWriterSingleton.NeedsRepair)

        compare(part("helperDialogTitle").text, "Privileged Helper not responding")
        verify(part("helperDialogDescription").text.indexOf("enabled") >= 0)
        verify(part("helperDialogHint").text.indexOf("Restarting your Mac") >= 0)
        verify(part("helperDialogRepair").visible, "it offers to try again")
        verify(part("helperDialogOpenSettings").visible, "and the way to the switch")
        verify(!part("helperDialogContinue").visible)
    }

    function test_the_other_states_do_not_offer_a_repair_data() {
        return [
            { tag: "needs install", state: ImageWriterSingleton.NeedsInstall, cont: true },
            { tag: "needs approval", state: ImageWriterSingleton.NeedsApproval, cont: false }
        ]
    }

    function test_the_other_states_do_not_offer_a_repair(data) {
        show(data.state)

        verify(!part("helperDialogRepair").visible)
        compare(part("helperDialogContinue").visible, data.cont)
        verify(part("helperDialogTitle").text !== "Privileged Helper not responding")
    }

    function test_a_state_change_clears_the_last_failure() {
        show(ImageWriterSingleton.NeedsRepair)
        dialog.installError = "The privileged helper could not be repaired"
        verify(part("helperDialogError").visible)

        dialog.helperState = ImageWriterSingleton.NeedsApproval

        compare(dialog.installError, "")
        verify(!part("helperDialogRepair").visible)
    }
}
