/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2021 Raspberry Pi Ltd
 */

pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Controls
import QtQuick.Controls.Material
import QtQuick.Window

import RpiImager

ComboBox {
    id: root
    
    font.family: Style.fontFamily
    font.pointSize: Style.fontSizeInput

    // Focus properties
    activeFocusOnTab: true
    focusPolicy: Qt.TabFocus
    
    // What this control is for, which the label beside it carries. A label
    // is not associated with the control in any way an assistive technology
    // can follow, so nothing of it is read out when focus arrives: without
    // this the announcement was the value alone -- "English", never
    // "Language, English". Pass the label's own text and let the colon be
    // dealt with below, so the wording stays one translatable string.
    property string accessiblePurpose: ""

    readonly property string _purposeWithoutColon: {
        var t = accessiblePurpose.trim()
        // Several languages end the label with their own punctuation, so
        // trim by character rather than by looking for ":".
        while (t.length > 0 && ":：﹕︓ 	".indexOf(t.charAt(t.length - 1)) >= 0)
            t = t.substring(0, t.length - 1)
        return t
    }

    // Accessibility properties
    Accessible.role: Accessible.ComboBox
    // Purpose first, then value: the order a screen reader user needs them
    // in, and the comma is where it pauses. Translatable as a whole, because
    // that order is not the same in every language.
    Accessible.name: _purposeWithoutColon.length > 0
                     ? qsTr("%1, %2").arg(_purposeWithoutColon).arg(displayText)
                     : displayText
    Accessible.description: indicateError ? "Error: Invalid selection" : ""
    Accessible.editable: editable
    Accessible.focused: activeFocus
    
    // Enhanced properties
    property bool indicateError: false

    // Keep the model's values stable for find(), recommendations and saving.
    // Labels affect only presentation and searching.
    property var displayLabels: []
    property bool searchable: false
    property string searchPlaceholder: qsTr("Search…")
    displayText: currentIndex >= 0 ? labelAt(currentIndex) : ""

    function labelAt(index) {
        return displayLabels[index] || textAt(index)
    }
    
    // Filter-as-you-type state
    property string searchString: ""
    property int originalIndex: -1
    property var fullModelData: []
    
    // Scroll settings for native-like wheel behavior
    readonly property int itemHeight: 40
    readonly property int wheelScrollItems: 3
    
    // Configuration
    selectTextByMouse: true
    editable: false

    // The Material style's content item is a read-only TextField, which cannot
    // elide, so a field squeezed below its content width clips mid-character. A
    // plain Text can elide, so use one and mirror the style's own metrics. Only
    // the rendering is shortened - displayText, currentText and the accessible
    // name all keep the full string. Every box in the app is non-editable; an
    // editable one would need the style's TextField content item back.
    contentItem: Text {
        leftPadding: root.Material.textFieldHorizontalPadding
        topPadding: root.Material.textFieldVerticalPadding
        bottomPadding: root.Material.textFieldVerticalPadding

        text: root.editable ? root.editText : root.displayText
        font: root.font
        color: root.enabled ? root.Material.foreground : root.Material.hintTextColor
        elide: Text.ElideRight
        verticalAlignment: Text.AlignVCenter
    }

    // ComboBox mirrors editText from its content item only while that item is a
    // TextInput, and ours no longer is. Call sites read editText on these
    // (always non-editable) boxes to persist the selection, so keep the mirror
    // explicit. This remains the model value even when displayLabels supplies
    // a human-readable name, so settings never store a label instead of a code.
    function syncEditText() {
        if (!editable)
            editText = currentText
    }

    onCurrentTextChanged: root.syncEditText()
    Component.onCompleted: root.syncEditText()

    ListModel {
        id: filteredModel
    }

    // How many entries are currently passing the type-to-search filter.
    // The model itself stays private -- this makes the result of a search
    // observable from outside the box, which is otherwise only visible by
    // looking at the popup.
    readonly property int filteredCount: filteredModel.count

    
    function wordBoundaryMatch(text, search) {
        var textLower = text.toLowerCase()
        var pos = 0
        while (pos <= textLower.length - search.length) {
            var idx = textLower.indexOf(search, pos)
            if (idx === -1) return false
            // Underscore counts as a word boundary: the IANA names spell
            // spaces that way, so without it someone in New York typing
            // "york" is told there are no matches. 65 zones are affected --
            // Los_Angeles, Hong_Kong, Sao_Paulo, Mexico_City among them.
            if (idx === 0 || /[\s,_()/]/.test(textLower.charAt(idx - 1)))
                return true
            pos = idx + 1
        }
        return false
    }
    
    function rebuildFilteredModel() {
        filteredModel.clear()
        var search = searchString.trim().toLowerCase()
        var matches = []
        for (var i = 0; i < fullModelData.length; i++) {
            var text = displayLabels[i] || fullModelData[i]
            var value = fullModelData[i].toLowerCase()
            if (search.length === 0 ||
                text.toLowerCase().startsWith(search) ||
                wordBoundaryMatch(text, search) || value === search) {
                matches.push({displayText: text, originalIndex: i})
            }
        }
        if (displayLabels.length > 0)
            matches.sort(function(a, b) { return a.displayText.localeCompare(b.displayText) })
        for (var j = 0; j < matches.length; j++)
            filteredModel.append(matches[j])
        dropdownList.currentIndex = filteredModel.count > 0 ? 0 : -1
        dropdownList.positionViewAtBeginning()
    }
    
    function performSearch(inputText) {
        searchString += inputText.toLowerCase()
        rebuildFilteredModel()
    }
    
    function handleBackspace() {
        if (searchString.length > 0) {
            searchString = searchString.substring(0, searchString.length - 1)
            rebuildFilteredModel()
        }
    }
    
    function selectFilteredItem(filteredIdx) {
        if (filteredIdx >= 0 && filteredIdx < filteredModel.count) {
            var originalIdx = filteredModel.get(filteredIdx).originalIndex
            root.currentIndex = originalIdx
            root.activated(originalIdx)
        }
        popupComponent.close()
    }
    
    // Handle Enter/Return to open popup when ComboBox is focused (but popup closed)
    Keys.onReturnPressed: (event) => {
        if (!popup.visible) {
            popup.open()
            event.accepted = true
        }
    }
    Keys.onEnterPressed: (event) => {
        if (!popup.visible) {
            popup.open()
            event.accepted = true
        }
    }
    
    // Improve mouse wheel behavior: step selection without opening the popup
    WheelHandler {
        id: wheelHandler
        enabled: root.enabled
        target: null
        onWheel: (event) => {
            if (!root.popup.visible) {
                var dy = event.pixelDelta && Math.abs(event.pixelDelta.y) > 0 ? event.pixelDelta.y : event.angleDelta.y
                
                // Use PlatformHelper.isScrollInverted() instead of event.inverted directly,
                // because Qt doesn't reliably report the scroll direction on all platforms.
                // PlatformHelper reads the actual OS setting for accuracy.
                //
                // When natural scrolling is active, Qt's deltas are content-oriented,
                // which feels backwards for discrete selection. We invert to match user expectations.
                if (PlatformHelper.isScrollInverted(event.inverted)) {
                    dy = -dy
                }
                
                // After adjustment:
                // Negative delta = scroll down = next item (increase index)
                // Positive delta = scroll up = previous item (decrease index)
                if (dy < 0 && root.currentIndex < root.model.length - 1) {
                    root.currentIndex++
                } else if (dy > 0 && root.currentIndex > 0) {
                    root.currentIndex--
                }
                event.accepted = true
            }
        }
    }

    // Provide a default popup with filter-as-you-type search
    popup: Popup {
        id: popupComponent
        padding: 0
        // Long lists can open above a field near the bottom of the wizard.
        property real spaceBelow: 300
        property real spaceAbove: 0
        property int focusDirection: 0
        onOpened: dropdownList.positionViewAtIndex(dropdownList.currentIndex, ListView.Contain)
        onClosed: {
            if (focusDirection !== 0) {
                var forward = focusDirection > 0
                focusDirection = 0
                Qt.callLater(function() {
                    var target = forward ? root.KeyNavigation.tab : root.KeyNavigation.backtab
                    if (!target) {
                        target = root.nextItemInFocusChain(forward)
                        while (target && target !== root &&
                               (!target.visible || !target.enabled || !target.activeFocusOnTab))
                            target = target.nextItemInFocusChain(forward)
                    }
                    if (target)
                        target.forceActiveFocus(forward ? Qt.TabFocusReason : Qt.BacktabFocusReason)
                })
            }
        }
        onAboutToShow: {
            var win = root.Window.window
            spaceBelow = win ? win.height - root.mapToItem(null, 0, root.height).y - 8 : 300
            spaceAbove = root.mapToItem(null, 0, 0).y - 8
        }
        readonly property real idealHeight: Math.min(300, Math.max(150,
                                                root.count * root.itemHeight + (root.searchable ? 60 : 0)))
        readonly property bool opensAbove: spaceBelow < idealHeight && spaceAbove > spaceBelow
        y: opensAbove ? -height : root.height
        width: root.width
        height: Math.min(idealHeight, Math.max(root.itemHeight * 2,
                                              opensAbove ? spaceAbove : spaceBelow))
        closePolicy: Popup.CloseOnPressOutside | Popup.CloseOnEscape
        
        onVisibleChanged: {
            if (visible) {
                root.originalIndex = root.currentIndex
                root.searchString = ""
                searchField.text = ""
                // Snapshot the full model into a JS array for filtering
                root.fullModelData = []
                for (var i = 0; i < root.model.length; i++) {
                    root.fullModelData.push(root.textAt ? root.textAt(i) : (root.model[i] + ""))
                }
                root.rebuildFilteredModel()
                // Scroll to the currently selected item
                for (var j = 0; j < filteredModel.count; j++) {
                    if (filteredModel.get(j).originalIndex === root.currentIndex) {
                        dropdownList.currentIndex = j
                        break
                    }
                }
                dropdownList.positionViewAtIndex(dropdownList.currentIndex, ListView.Contain)
                if (root.searchable) {
                    searchField.forceActiveFocus()
                } else {
                    dropdownList.forceActiveFocus()
                }
            } else {
                root.searchString = ""
                filteredModel.clear()
            }
        }
        
        background: Rectangle {
            color: Style.mainBackgroundColor
            radius: Style.cornerRadius(Style.sectionBorderRadius)
            border.color: Style.popupBorderColor
            border.width: Style.sectionBorderWidth
            antialiasing: true
            clip: true
        }
        
        contentItem: Item {
            ImTextField {
                id: searchField
                objectName: "comboSearchField"
                visible: root.searchable
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.margins: Style.spacingTiny
                placeholderText: root.searchPlaceholder
                Accessible.name: qsTr("Search %1").arg(root._purposeWithoutColon)
                onTextChanged: {
                    if (root.searchable && popupComponent.visible) {
                        root.searchString = text
                        root.rebuildFilteredModel()
                    }
                }
                Keys.onPressed: (event) => {
                    if (event.key === Qt.Key_Down || event.key === Qt.Key_Up) {
                        if (filteredModel.count > 0) {
                            var delta = event.key === Qt.Key_Down ? 1 : -1
                            dropdownList.currentIndex = Math.max(0, Math.min(filteredModel.count - 1,
                                                                           dropdownList.currentIndex + delta))
                            dropdownList.positionViewAtIndex(dropdownList.currentIndex, ListView.Contain)
                        }
                        event.accepted = true
                    } else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        if (dropdownList.currentIndex >= 0)
                            root.selectFilteredItem(dropdownList.currentIndex)
                        event.accepted = true
                    } else if (event.key === Qt.Key_Tab || event.key === Qt.Key_Backtab) {
                        popupComponent.focusDirection = event.key === Qt.Key_Backtab ||
                                                        (event.modifiers & Qt.ShiftModifier) ? -1 : 1
                        popupComponent.close()
                        event.accepted = true
                    }
                }
            }

            // Search indicator bar at the top of the popup
            Rectangle {
                id: searchIndicator
                visible: !root.searchable && root.searchString.length > 0
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                height: visible ? 28 : 0
                color: Style.buttonFocusedBackgroundColor
                z: 1
                
                Text {
                    textFormat: Text.PlainText
                    anchors.left: parent.left
                    anchors.leftMargin: Style.spacingTiny
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("Search: \"%1\"").arg(root.searchString)
                    font.pointSize: Style.fontSizeSmall
                    font.italic: true
                    color: Style.textDescriptionColor
                }
                
                Text {
                    textFormat: Text.PlainText
                    anchors.right: parent.right
                    anchors.rightMargin: Style.spacingTiny
                    anchors.verticalCenter: parent.verticalCenter
                    text: qsTr("%1 of %2").arg(filteredModel.count).arg(root.fullModelData.length)
                    font.pointSize: Math.round(10 * Style.fontScale)
                    font.italic: true
                    color: Style.textMetadataColor
                }
            }
            
            ListView {
                id: dropdownList
                objectName: "comboDropdownList"
                clip: true
                anchors.top: root.searchable ? searchField.bottom : searchIndicator.visible ? searchIndicator.bottom : parent.top
                anchors.topMargin: root.searchable ? Style.spacingTiny : 0
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                model: filteredModel
                boundsBehavior: Flickable.StopAtBounds
                Accessible.name: root._purposeWithoutColon
            
            focus: popupComponent.visible && !root.searchable
            interactive: true
            flickDeceleration: PlatformHelper.prefersReducedMotion ? 100000 : 3000
            maximumFlickVelocity: PlatformHelper.prefersReducedMotion ? 0 : 2500
            
            preferredHighlightBegin: 0
            preferredHighlightEnd: height
            highlightRangeMode: ListView.ApplyRange
            
            // Placeholder when filter yields no results
            Text {
                anchors.centerIn: parent
                visible: filteredModel.count === 0 && root.searchString.length > 0
                text: qsTr("No matches")
                font.pointSize: Style.fontSizeSmall
                font.italic: true
                color: Style.textMetadataColor
            }
            
            delegate: ItemDelegate {
                id: filterDelegate
                required property string displayText
                required property int originalIndex
                required property int index
                
                // Not parent.width. A delegate's parent is the view's
                // contentItem, whose width is derived from the delegates in
                // it, so asking it for a width closes a loop: Qt detects it,
                // abandons the binding and leaves the delegate whatever
                // width it last had. The view itself is anchored and knows.
                width: filterDelegate.ListView.view ? filterDelegate.ListView.view.width : 0
                height: root.itemHeight
                padding: 0
                leftPadding: Style.spacingTiny
                rightPadding: Style.spacingTiny
                topPadding: 0
                bottomPadding: 0

                contentItem: Text {
                    text: filterDelegate.displayText
                    font: root.font
                    elide: Text.ElideRight
                    verticalAlignment: Text.AlignVCenter
                    color: root.indicateError ? Style.formLabelErrorColor : Style.textDescriptionColor
                }
                
                highlighted: dropdownList.currentIndex === filterDelegate.index
                // The custom contentItem leaves `text` unset, which is where the
                // accessible name would otherwise come from.
                Accessible.name: filterDelegate.displayText
                
                onClicked: {
                    root.selectFilteredItem(filterDelegate.index)
                }
                
                Keys.onPressed: (event) => {
                    if (event.key === Qt.Key_Escape) {
                        root.currentIndex = root.originalIndex
                        popupComponent.close()
                        event.accepted = true
                    }
                    else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                        root.selectFilteredItem(dropdownList.currentIndex)
                        event.accepted = true
                    }
                    else if (event.key === Qt.Key_Backspace) {
                        root.handleBackspace()
                        event.accepted = true
                    }
                    else if (event.key === Qt.Key_Space && root.searchString.length > 0) {
                        root.performSearch(" ")
                        event.accepted = true
                    }
                    else if (event.key === Qt.Key_Tab) {
                        event.accepted = false
                    }
                    else if (!root.searchable && event.text && event.text.length === 1) {
                        root.performSearch(event.text)
                        event.accepted = true
                    }
                }
            }
            
            Keys.onPressed: (event) => {
                if (event.key === Qt.Key_Escape) {
                    root.currentIndex = root.originalIndex
                    popupComponent.close()
                    event.accepted = true
                }
                else if (event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
                    root.selectFilteredItem(dropdownList.currentIndex)
                    event.accepted = true
                }
                else if (event.key === Qt.Key_Backspace) {
                    root.handleBackspace()
                    event.accepted = true
                }
                else if (event.key === Qt.Key_Space && root.searchString.length > 0) {
                    root.performSearch(" ")
                    event.accepted = true
                }
                else if (event.key === Qt.Key_Tab) {
                    event.accepted = false
                }
                else if (!root.searchable && event.text && event.text.length === 1) {
                    root.performSearch(event.text)
                    event.accepted = true
                }
            }
            
            highlightMoveDuration: 100
            highlightResizeDuration: 100
            add: null
            remove: null
            move: null
            displaced: null
            
            // Custom highlight that respects popup border radius
            highlight: Rectangle {
                color: Style.listViewHighlightColor
                radius: Style.cornerRadius(Style.sectionBorderRadius)
                border.color: dropdownList.activeFocus ? Style.buttonFocusedBackgroundColor : "transparent"
                border.width: dropdownList.activeFocus ? 2 : 0
                antialiasing: true
                
                anchors.margins: 2
                // Unconditional: SelectionListView.qml records why the
                // conditional form fed back into the layout.
                anchors.rightMargin: 2 + Style.scrollBarWidth
            }
            
            ScrollBar.vertical: ScrollBar {
                policy: dropdownList.contentHeight > dropdownList.height ? ScrollBar.AsNeeded : ScrollBar.AlwaysOff
                width: Style.scrollBarWidth
            }
            
            // Smooth scroll animation for wheel events
            NumberAnimation {
                id: listScrollAnimation
                target: dropdownList
                property: "contentY"
                duration: PlatformHelper.prefersReducedMotion ? 0 : 150
                easing.type: Easing.OutCubic
            }
            
            // Native-like wheel scrolling: smooth, proportional, no flicking
            WheelHandler {
                onWheel: (event) => {
                    listScrollAnimation.stop()
                    
                    var dy
                    if (event.pixelDelta && Math.abs(event.pixelDelta.y) > 0) {
                        dy = event.pixelDelta.y
                    } else {
                        var notches = event.angleDelta.y / 120.0
                        dy = notches * root.itemHeight * root.wheelScrollItems
                    }
                    
                    // Handle OS scroll direction preference (natural vs traditional)
                    if (PlatformHelper.isScrollInverted(event.inverted)) {
                        dy = -dy
                    }
                    
                    var newY = dropdownList.contentY + dy
                    var maxY = Math.max(0, dropdownList.contentHeight - dropdownList.height)
                    newY = Math.max(0, Math.min(newY, maxY))
                    
                    listScrollAnimation.to = newY
                    listScrollAnimation.restart()
                    
                    event.accepted = true
                }
            }
            }
        } // Item contentItem
    }
}
