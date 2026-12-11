/*
 * SPDX-License-Identifier: Apache-2.0
 * Copyright (C) 2026 Raspberry Pi Ltd
 *
 * Does what a step shows agree with what the wizard holds?
 *
 * Going back and forward rebuilds a step, so anything a step kept for
 * itself is lost while the container still has the choice. That is how the
 * storage step came to offer Next with no drive marked. These cases walk
 * the real container back and forward and compare the two.
 */

import QtQuick
import QtQuick.Controls
import QtTest
import RpiImager

TestCase {
    id: testCase
    name: "WizardGating"
    when: windowShown
    width: 1000
    height: 760
    visible: true

    property var wiz: null

    Component { id: containerComponent; WizardContainer {} }
    Item { id: overlayRoot; anchors.fill: parent }

    function init() {
        TestDrives.clear()
        ImageWriterSingleton.setSrc("")
        ImageWriterSingleton.setDst("")
        wiz = containerComponent.createObject(testCase)
        verify(wiz, "the wizard was built")
        wiz.overlayRootRef = overlayRoot
        wiz.width = testCase.width
        wiz.height = testCase.height
        waitForRendering(wiz)
    }

    function cleanup() {
        if (wiz) {
            wiz.destroy()
            wiz = null
        }
        TestDrives.clear()
        ImageWriterSingleton.setSrc("")
        ImageWriterSingleton.setDst("")
    }

    function findStepStack(item) {
        if (!item)
            return null
        if (item.currentItem !== undefined && item.depth !== undefined)
            return item
        const kids = item.children || []
        for (let i = 0; i < kids.length; i++) {
            const found = findStepStack(kids[i])
            if (found)
                return found
        }
        return null
    }

    // The step on screen, once the stack has settled on it.
    function liveStep() {
        const stack = findStepStack(wiz)
        verify(stack, "the container has a step stack")
        tryVerify(function() { return stack.currentItem !== null && !stack.busy }, 3000,
                  "a step is on the stack")
        return stack.currentItem
    }

    // A board and an image, as the first two steps would leave them.
    function chooseBoardAndImage() {
        wiz.selectedDeviceName = "Raspberry Pi 5"
        ImageWriterSingleton.setSrc("file:///tmp/gating.img")
        wiz.selectedOsId = "file:///tmp/gating.img"
        wiz.selectedOsName = "gating.img"
    }

    function storageStep(drives) {
        TestDrives.set(drives)
        wiz.jumpToStep(wiz.stepStorageSelection)
        const step = liveStep()
        const list = findChild(step, "storageDeviceList")
        verify(list, "the storage step is the one showing")
        tryVerify(function() { return list.count === drives.length }, 3000,
                  "the list shows " + drives.length + " row(s), not " + list.count)
        waitForRendering(step)
        return step
    }

    function listOf(step) {
        return findChild(step, "storageDeviceList")
    }

    readonly property var twins: [
        { device: "/dev/sda", description: "Twin", size: 32000000000 },
        { device: "/dev/sdb", description: "Twin", size: 32000000000 }
    ]

    // -- The storage step ----------------------------------------------------

    function test_next_waits_for_a_drive() {
        chooseBoardAndImage()
        const step = storageStep(twins)

        verify(!step.nextButtonEnabled)
        compare(listOf(step).currentIndex, -1)
    }

    function test_coming_back_shows_the_drive_next_is_enabled_for() {
        chooseBoardAndImage()
        let step = storageStep(twins)
        mouseClick(listOf(step).itemAtIndex(1))
        verify(step.nextButtonEnabled)
        compare(wiz.selectedStorageDevice, "/dev/sdb")

        wiz.previousStep()
        liveStep()
        wiz.nextStep()
        step = liveStep()

        compare(wiz.currentStep, wiz.stepStorageSelection)
        verify(step.nextButtonEnabled, "the drive is still chosen")
        tryCompare(listOf(step), "currentIndex", 1, 3000,
                   "and the list marks it, by device and not by name")
    }

    function test_a_different_image_leaves_no_drive_and_no_next() {
        chooseBoardAndImage()
        let step = storageStep(twins)
        mouseClick(listOf(step).itemAtIndex(0))
        verify(ImageWriterSingleton.readyToWrite(), "the writer has its target")

        wiz.previousStep()
        liveStep()
        ImageWriterSingleton.setSrc("file:///tmp/other.img")
        wiz.selectedOsId = "file:///tmp/other.img"
        wiz.selectedOsName = "other.img"
        wiz.nextStep()
        step = liveStep()

        verify(!step.nextButtonEnabled)
        compare(listOf(step).currentIndex, -1)
        verify(!ImageWriterSingleton.readyToWrite(),
               "and the writer was not left aimed at the old one")
    }

    function test_a_drive_taken_away_takes_next_with_it() {
        chooseBoardAndImage()
        const step = storageStep(twins)
        mouseClick(listOf(step).itemAtIndex(0))
        verify(step.nextButtonEnabled)

        wiz.clearStorage()

        verify(!step.nextButtonEnabled)
        compare(listOf(step).currentIndex, -1)
        compare(step.chosenDevice, "")
        verify(!ImageWriterSingleton.readyToWrite())
    }

    function test_a_drive_taken_away_closes_the_steps_after_it() {
        chooseBoardAndImage()
        const step = storageStep(twins)
        mouseClick(listOf(step).itemAtIndex(0))
        wiz.furthestStep = wiz.stepRemoteAccess
        verify(wiz.isStepReachable(wiz.stepHostnameCustomization))

        wiz.clearStorage()

        verify(!wiz.isStepReachable(wiz.stepHostnameCustomization),
               "the sidebar cannot walk on with no drive")
    }

    // -- The OS step ---------------------------------------------------------

    function test_the_os_step_offers_next_for_the_image_held() {
        wiz.selectedDeviceName = "Raspberry Pi 5"
        wiz.jumpToStep(wiz.stepOSSelection)
        let step = liveStep()
        verify(!step.nextButtonEnabled, "nothing chosen, nothing to go on with")

        chooseBoardAndImage()
        verify(step.nextButtonEnabled)

        // Rebuilt, with no row highlighted: the answer is the same.
        wiz.jumpToStep(wiz.stepOSSelection)
        step = liveStep()
        verify(step.nextButtonEnabled)

        wiz.resetScopes(["os"])
        verify(!step.nextButtonEnabled)
    }

    // -- Next and Back agree about which steps exist ------------------------

    function test_back_retraces_next_whatever_the_image_offers_data() {
        return [
            { tag: "everything", secureBoot: true, connect: true, interfaces: true, eula: true },
            { tag: "nothing optional", secureBoot: false, connect: false, interfaces: false, eula: false },
            { tag: "connect only", secureBoot: false, connect: true, interfaces: false, eula: false },
            { tag: "licence only", secureBoot: false, connect: false, interfaces: false, eula: true }
        ]
    }

    function test_back_retraces_next_whatever_the_image_offers(data) {
        chooseBoardAndImage()
        wiz.secureBootAvailable = data.secureBoot
        wiz.piConnectAvailable = data.connect
        wiz.ccRpiAvailable = data.interfaces
        wiz.ifAndFeaturesAvailable = data.interfaces
        wiz.eulaRequired = data.eula
        wiz.currentStep = wiz.stepOSSelection

        const forward = [wiz.currentStep]
        while (wiz.currentStep < wiz.stepWriting) {
            wiz.nextStep()
            forward.push(wiz.currentStep)
            verify(wiz.isStepOffered(wiz.currentStep), "Next landed on a step that exists")
        }

        const back = [wiz.currentStep]
        while (wiz.currentStep > wiz.stepOSSelection) {
            wiz.previousStep()
            back.push(wiz.currentStep)
        }

        compare(back.reverse().join(","), forward.join(","))
        compare(forward.indexOf(wiz.stepEulaAcceptance) >= 0, data.eula)
        compare(forward.indexOf(wiz.stepSecureBootCustomization) >= 0, data.secureBoot)
        compare(forward.indexOf(wiz.stepPiConnectCustomization) >= 0, data.connect)
        compare(forward.indexOf(wiz.stepIfAndFeatures) >= 0, data.interfaces)
    }

    // -- The sublist and the steps are one list ------------------------------

    function test_each_sublist_row_is_the_step_it_names() {
        chooseBoardAndImage()
        wiz.secureBootAvailable = true
        wiz.piConnectAvailable = true
        wiz.ccRpiAvailable = true
        wiz.ifAndFeaturesAvailable = true

        const offered = wiz.offeredCustomisationSteps()
        const labels = wiz.getCustomizationSubstepLabels()
        compare(offered.length, 8)
        compare(labels.length, offered.length)
        for (let i = 0; i < offered.length; i++) {
            compare(labels[i], offered[i].label)
            compare(offered[i].step, wiz.firstCustomizationStep + i,
                    "'" + labels[i] + "' is step " + (wiz.firstCustomizationStep + i))
        }
    }
}
