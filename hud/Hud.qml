import QtQuick
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

/*
 * Notch under the laptop camera. The status row stays pinned to the top edge; the
 * command and any warnings grow the notch downward. Colours come from the Plasma
 * "Complementary" colour set (the one Plasma uses for its own OSDs), so the HUD follows
 * the user's theme instead of hardcoded greys.
 */
Window {
    id: root
    width: 560
    height: Math.ceil(body.implicitHeight + root.padTop + root.padBottom)
    color: "transparent"
    flags: Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint
    visible: false
    title: "fastface-hud"

    readonly property int padTop: 10
    readonly property int padBottom: 14
    readonly property int padSide: 18
    readonly property int radius: 18

    Kirigami.Theme.colorSet: Kirigami.Theme.Complementary
    Kirigami.Theme.inherit: false

    readonly property color cBg: Kirigami.Theme.backgroundColor
    readonly property color cText: Kirigami.Theme.textColor
    readonly property color cMuted: Kirigami.Theme.disabledTextColor
    readonly property color cAccent: Kirigami.Theme.highlightColor
    readonly property color cOk: Kirigami.Theme.positiveTextColor
    readonly property color cBad: Kirigami.Theme.negativeTextColor
    readonly property color cWarn: Kirigami.Theme.neutralTextColor

    readonly property bool active: hud.state === "active"
    readonly property bool ok: hud.state === "ok"
    readonly property bool failed: hud.state === "fail"
    readonly property bool cancelled: failed && hud.failReason === "cancel"
    readonly property color stateColor: ok ? cOk : (cancelled ? cMuted : (failed ? cBad : cAccent))

    function stepLabel(s) {
        if (s === "face") return qsTr("Look at the camera")
        if (s === "finger") return qsTr("Touch the fingerprint sensor")
        if (s === "hand") return qsTr("Raise a hand beside your face")
        if (s === "enter") return qsTr("Press Enter to allow")
        return ""
    }

    function failTitle(r) {
        switch (r) {
        case "cancel": return qsTr("Cancelled")
        case "nomatch": return qsTr("Face not recognised")
        case "spoof": return qsTr("Liveness check failed")
        case "noface": return qsTr("No face seen")
        case "nohand": return qsTr("No hand seen")
        case "nofinger": return qsTr("Fingerprint not recognised")
        case "locked": return qsTr("Face sign-in locked")
        case "notenrolled": return qsTr("No face enrolled")
        case "timeout": return qsTr("Timed out")
        default: return qsTr("Couldn't verify")
        }
    }

    Item {
        id: keyCatcher
        anchors.fill: parent
        focus: true
        Keys.onReturnPressed: hud.confirm()
        Keys.onEnterPressed: hud.confirm()
        Keys.onEscapePressed: hud.cancel()

        /* Extends above the window by `radius`, so only the bottom corners are rounded
         * and the notch reads as attached to the screen edge. */
        Rectangle {
            id: notch
            x: 0
            y: -root.radius
            width: parent.width
            height: parent.height + root.radius
            radius: root.radius
            color: Qt.rgba(root.cBg.r, root.cBg.g, root.cBg.b, 1.0)
            border.width: 3
            border.color: root.stateColor
            clip: true

            Behavior on border.color { ColorAnimation { duration: 180 } }

            /* Time left. Hidden while only the Enter step remains (PAM waits for it). */
            Rectangle {
                id: timeBar
                anchors.bottom: parent.bottom
                anchors.left: parent.left
                anchors.bottomMargin: 3
                anchors.leftMargin: root.radius - 2
                height: 3
                radius: 1.5
                color: root.cAccent
                opacity: 0.9
                property real fullWidth: notch.width - 2 * (root.radius - 2)
                width: fullWidth
                visible: root.active && hud.timeoutMs > 0 && hud.nextStep !== "enter"

                NumberAnimation on width {
                    id: drain
                    from: timeBar.fullWidth
                    to: 0
                    duration: Math.max(1, hud.timeoutMs)
                    running: false
                }
                Connections {
                    target: hud
                    function onSessionChanged() {
                        drain.stop()
                        timeBar.width = timeBar.fullWidth
                        if (hud.timeoutMs > 0) drain.restart()
                    }
                }
            }
        }

        ColumnLayout {
            id: body
            x: root.padSide
            y: root.padTop
            width: parent.width - 2 * root.padSide
            spacing: 6

            /* Status row: finished steps as small ticks, the next step large and labelled. */
            RowLayout {
                Layout.fillWidth: true
                spacing: 8

                Repeater {
                    model: hud.rowItems
                    delegate: RowLayout {
                        id: item
                        required property string modelData
                        required property int index
                        readonly property bool isActive: modelData === "@active"
                        readonly property bool done: hud.doneSteps.indexOf(modelData) >= 0
                        spacing: 6

                        Text {
                            visible: item.index > 0
                            text: "›"
                            color: root.cMuted
                            font.pixelSize: 16
                        }

                        /* Finished or upcoming step: small icon. */
                        StepIcon {
                            visible: !item.isActive
                            kind: item.isActive ? "face" : item.modelData
                            width: 18
                            height: 18
                            color: item.done ? root.cOk : root.cMuted
                        }

                        /* What we are waiting for now: one or more icons, stacked. */
                        ColumnLayout {
                            visible: item.isActive
                            spacing: 2
                            Repeater {
                                model: item.isActive ? hud.activeSteps : []
                                delegate: RowLayout {
                                    id: act
                                    required property string modelData
                                    spacing: 8
                                    StepIcon {
                                        kind: act.modelData
                                        width: 30
                                        height: 30
                                        color: root.cAccent
                                        SequentialAnimation on opacity {
                                            running: root.active
                                            loops: Animation.Infinite
                                            alwaysRunToEnd: true
                                            NumberAnimation { from: 1.0; to: 0.55; duration: 700; easing.type: Easing.InOutSine }
                                            NumberAnimation { from: 0.55; to: 1.0; duration: 700; easing.type: Easing.InOutSine }
                                        }
                                    }
                                    /* Face and fingerprint icons speak for themselves; only the
                                     * hand (where to put it) and Enter keep a label. */
                                    Text {
                                        visible: text.length > 0
                                        text: (act.modelData === "hand" || act.modelData === "enter")
                                              ? root.stepLabel(act.modelData) : ""
                                        color: root.cText
                                        font.pixelSize: 15
                                        font.weight: Font.DemiBold
                                    }
                                }
                            }
                        }
                    }
                }

                /* Outcome, replacing the "next step" once finished. */
                RowLayout {
                    visible: root.ok || root.failed
                    spacing: 6
                    Text { text: "›"; color: root.cMuted; font.pixelSize: 16 }
                    StepIcon {
                        kind: root.ok ? "check" : (root.cancelled ? "cross" : "key")
                        width: 30
                        height: 30
                        color: root.stateColor
                    }
                    ColumnLayout {
                        spacing: 0
                        Text {
                            text: root.ok ? qsTr("Allowed") : root.failTitle(hud.failReason)
                            color: root.cText
                            font.pixelSize: 15
                            font.weight: Font.DemiBold
                        }
                        Text {
                            visible: root.failed && !root.cancelled
                            text: qsTr("Use your password instead")
                            color: root.cMuted
                            font.pixelSize: 12
                        }
                    }
                }

                Item { Layout.fillWidth: true }
            }

            /* Who asked, only when unexpected (not an interactive shell). A hint only:
             * any process can call itself anything. */
            Text {
                Layout.fillWidth: true
                visible: hud.source.length > 0 && hud.command.length > 0
                text: qsTr("started by %1").arg(hud.source)
                color: root.cMuted
                font.pixelSize: 12
                elide: Text.ElideRight
            }

            /* The full command, wrapped rather than cut. */
            Text {
                Layout.fillWidth: true
                visible: hud.command.length > 0
                text: hud.command
                color: root.cText
                font.family: Kirigami.Theme.fixedWidthFont.family
                font.pixelSize: 13
                wrapMode: Text.WrapAnywhere
                textFormat: Text.PlainText
                maximumLineCount: 12
                elide: Text.ElideMiddle
            }


            Repeater {
                model: hud.warnings
                delegate: RowLayout {
                    required property string modelData
                    Layout.fillWidth: true
                    spacing: 6
                    Text { text: "⚠"; color: root.cWarn; font.pixelSize: 12 }
                    Text {
                        Layout.fillWidth: true
                        text: parent.modelData
                        color: root.cWarn
                        font.pixelSize: 12
                        wrapMode: Text.Wrap
                    }
                }
            }
        }
    }

    onVisibleChanged: if (visible) keyCatcher.forceActiveFocus()
    Connections {
        target: hud
        function onChanged() { if (root.visible) keyCatcher.forceActiveFocus() }
    }
}
