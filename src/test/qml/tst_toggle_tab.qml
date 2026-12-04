/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * ImToggleTab: the tabs choosing Wi-Fi security mode.
 *
 * Which tab is on is driven from outside -- `active` is bound to the step's
 * mode, and clicking sets the mode rather than the tab. A screen reader learns
 * which is on from the radio button's checked state.
 */

import QtQuick
import QtQuick.Controls
import QtTest
import RpiImager

TestCase {
    id: testCase
    name: "ImToggleTab"
    when: windowShown
    width: 400
    height: 200
    visible: true

    Component {
        id: tabComponent

        ImToggleTab {
            id: tab
            text: "Secure"
            property int clickCount: 0
            onClicked: tab.clickCount++
        }
    }

    function create(props) {
        const t = createTemporaryObject(tabComponent, testCase, props)
        verify(t, "the tab was created")
        return t
    }

    // -- Activating it -----------------------------------------------------

    function test_activating_it_data() {
        return [
            { tag: "click",  key: null },
            { tag: "space",  key: Qt.Key_Space },
            { tag: "return", key: Qt.Key_Return },
            { tag: "enter",  key: Qt.Key_Enter }
        ]
    }

    function test_activating_it(data) {
        // The step listens to clicked() to change mode. Unlike the toggle
        // controls, this one reaches it by every route -- Space through
        // Button's own press/release path, Return and Enter by emitting
        // clicked() rather than calling toggle().
        const t = create({})

        if (data.key === null) {
            mouseClick(t)
        } else {
            t.forceActiveFocus()
            verify(t.activeFocus)
            keyClick(data.key)
        }
        compare(t.clickCount, 1)
    }

    function test_a_disabled_tab_does_not_activate() {
        const t = create({ enabled: false })
        mouseClick(t)
        compare(t.clickCount, 0)
    }

    function test_activating_the_tab_does_not_set_active_itself() {
        // `active` is bound to the step's mode, not to the tab. A tab that
        // set its own state would fight the binding and let both tabs show
        // as selected at once.
        const t = create({ active: false })
        mouseClick(t)
        compare(t.active, false, "the step decides, not the tab")
    }

    // -- What a screen reader is told --------------------------------------

    function test_a_plain_tab_reads_as_its_label() {
        const t = create({ text: "Open", accessibleDescription: "" })
        compare(t.Accessible.name, "Open")
    }

    function test_a_description_is_read_after_the_label() {
        const t = create({ text: "Open", accessibleDescription: "No password" })
        compare(t.Accessible.name, "Open, No password")
    }

    function test_tabs_are_radio_buttons() {
        // Readers then say "selected" and "2 of 3" in their own words.
        const t = create({ text: "Secure" })
        compare(t.Accessible.role, Accessible.RadioButton)
        verify(t.checkable)
    }

    function test_the_selected_tab_is_checked_not_renamed() {
        // State lives in the state, or it would be read twice.
        const t = create({ text: "Secure", active: true })
        verify(t.checked)
        compare(t.Accessible.name, "Secure")
    }

    function test_checked_follows_the_tab_changing() {
        // `active` moves when another tab is clicked, so this must be a binding.
        const t = create({ text: "Secure", active: false })
        verify(!t.checked)
        t.active = true
        verify(t.checked)
        t.active = false
        verify(!t.checked)
        mouseClick(t)
        verify(!t.checked, "a click leaves it to the step")
    }

    function test_a_disabled_tab_keeps_its_name() {
        // Qt reports a disabled control as unavailable; the name stays clean.
        const t = create({ text: "Secure", enabled: false, accessibleDescription: "WPA2" })
        compare(t.Accessible.name, "Secure, WPA2")
    }

    // -- What a sighted user is shown ---------------------------------------

    function test_focus_does_not_change_which_tab_looks_selected() {
        const on = create({ text: "Secure", active: true })
        const off = create({ text: "Open", active: false })
        const onFill = on.background.color
        const offFill = off.background.color
        verify(!Qt.colorEqual(onFill, offFill))

        on.forceActiveFocus()
        verify(Qt.colorEqual(on.background.color, onFill))
        off.forceActiveFocus()
        verify(off.activeFocus)
        verify(Qt.colorEqual(off.background.color, offFill))
        verify(Qt.colorEqual(on.background.color, onFill))
    }

    function test_the_outline_is_for_the_keyboard() {
        const t = create({ text: "Secure", active: true })
        const outline = findChild(t, "focusOutline")
        verify(outline)

        // As a step does on loading: focused, with nothing drawn.
        t.forceActiveFocus()
        verify(t.activeFocus)
        verify(!outline.visible)

        t.focus = false
        t.forceActiveFocus(Qt.TabFocusReason)
        verify(outline.visible)
    }
}
