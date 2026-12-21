import QtQuick
import QtQuick.Layouts

Window {
    id: root
    width: 420
    height: 70
    color: "transparent"
    flags: Qt.FramelessWindowHint | Qt.WindowStaysOnTopHint
    visible: false
    title: "fastface-hud"

    property real phase: 0.0

    NumberAnimation on phase {
        from: 0.0
        to: Math.PI * 2.0
        duration: 1400
        loops: Animation.Infinite
        running: root.visible && hud.state !== "ok" && hud.state !== "fail" && hud.state !== "idle"
    }

    onPhaseChanged: iconCanvas.requestPaint()

    Connections {
        target: hud
        function onChanged() {
            iconCanvas.requestPaint()
            if (root.visible) {
                keyCatcher.forceActiveFocus()
            }
        }
    }

    onVisibleChanged: {
        if (visible) {
            keyCatcher.forceActiveFocus()
            iconCanvas.requestPaint()
        }
    }

    Item {
        id: keyCatcher
        anchors.fill: parent
        focus: true

        Keys.onReturnPressed: if (hud.confirmRequired) hud.confirm()
        Keys.onEnterPressed: if (hud.confirmRequired) hud.confirm()
        Keys.onEscapePressed: hud.cancel()

        Rectangle {
            id: pill
            anchors.fill: parent
            anchors.margins: 2
            radius: 18
            color: "#ec181c22"
            border.width: 1.5
            border.color: {
                if (hud.state === "ok") return "#d934d399"
                if (hud.state === "fail") return "#d9f87171"
                if (hud.state === "wait_enter" || hud.state === "confirmed_early") return "#b334d399"
                return "#733daee9"
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                spacing: 12

                Canvas {
                    id: iconCanvas
                    Layout.preferredWidth: 40
                    Layout.preferredHeight: 40
                    Layout.alignment: Qt.AlignVCenter

                    onPaint: {
                        const ctx = getContext("2d")
                        ctx.clearRect(0, 0, width, height)
                        const cx = width / 2
                        const cy = height / 2

                        if (hud.state === "ok") {
                            ctx.fillStyle = "rgba(16, 185, 129, 0.24)"
                            ctx.beginPath()
                            ctx.arc(cx, cy, 17, 0, Math.PI * 2)
                            ctx.fill()

                            ctx.strokeStyle = "#34d399"
                            ctx.lineWidth = 2.6
                            ctx.beginPath()
                            ctx.arc(cx, cy, 16, 0, Math.PI * 2)
                            ctx.stroke()

                            ctx.beginPath()
                            ctx.moveTo(cx - 7, cy + 0.5)
                            ctx.lineTo(cx - 1.5, cy + 6)
                            ctx.lineTo(cx + 8, cy - 5.5)
                            ctx.stroke()
                            return
                        }

                        if (hud.state === "fail") {
                            ctx.fillStyle = "rgba(248, 113, 113, 0.22)"
                            ctx.beginPath()
                            ctx.arc(cx, cy, 17, 0, Math.PI * 2)
                            ctx.fill()

                            ctx.strokeStyle = "#f87171"
                            ctx.lineWidth = 2.6
                            ctx.beginPath()
                            ctx.arc(cx, cy, 16, 0, Math.PI * 2)
                            ctx.stroke()

                            ctx.beginPath()
                            ctx.moveTo(cx - 6, cy - 6)
                            ctx.lineTo(cx + 6, cy + 6)
                            ctx.moveTo(cx + 6, cy - 6)
                            ctx.lineTo(cx - 6, cy + 6)
                            ctx.stroke()
                            return
                        }

                        const pulse = 0.5 + 0.5 * Math.sin(root.phase * 2.0)
                        const isGreen = (hud.state === "wait_enter" || hud.state === "confirmed_early")
                        const haloCol = isGreen
                            ? `rgba(52, 211, 153, ${0.14 + 0.14 * pulse})`
                            : `rgba(61, 174, 233, ${0.14 + 0.14 * pulse})`
                        const ringCol = isGreen ? "rgba(52, 211, 153, 0.28)" : "rgba(61, 174, 233, 0.28)"
                        const arcCol = isGreen ? "#34d399" : "#3daee9"

                        ctx.fillStyle = haloCol
                        ctx.beginPath()
                        ctx.arc(cx, cy, 15 + 3 * pulse, 0, Math.PI * 2)
                        ctx.fill()

                        ctx.strokeStyle = ringCol
                        ctx.lineWidth = 2.0
                        ctx.beginPath()
                        ctx.arc(cx, cy, 15, 0, Math.PI * 2)
                        ctx.stroke()

                        ctx.strokeStyle = arcCol
                        ctx.lineWidth = 2.6
                        ctx.beginPath()
                        ctx.arc(cx, cy, 15, root.phase, root.phase + Math.PI * 0.72)
                        ctx.stroke()

                        if (hud.state === "wait_enter") {
                            ctx.strokeStyle = "#34d399"
                            ctx.lineWidth = 2.2
                            ctx.beginPath()
                            ctx.moveTo(cx - 6, cy + 0.5)
                            ctx.lineTo(cx - 1.5, cy + 5)
                            ctx.lineTo(cx + 6.5, cy - 4.5)
                            ctx.stroke()
                        } else {
                            ctx.fillStyle = "rgba(245, 247, 250, 0.88)"
                            ctx.beginPath()
                            ctx.arc(cx - 4.2, cy - 2.0, 1.5, 0, Math.PI * 2)
                            ctx.fill()
                            ctx.beginPath()
                            ctx.arc(cx + 4.2, cy - 2.0, 1.5, 0, Math.PI * 2)
                            ctx.fill()
                            ctx.strokeStyle = "rgba(245, 247, 250, 0.88)"
                            ctx.lineWidth = 1.6
                            ctx.beginPath()
                            ctx.arc(cx, cy + 1.5, 4.8, Math.PI * 0.18, Math.PI * 0.82)
                            ctx.stroke()
                        }
                    }
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 1

                    Text {
                        Layout.fillWidth: true
                        color: "#f3f6fa"
                        font.pixelSize: 13
                        font.weight: Font.DemiBold
                        elide: Text.ElideRight
                        text: {
                            const methodStr = hud.raceFprintd ? "face or finger" : "face"
                            if (hud.state === "scanning")
                                return hud.confirmRequired ? `Approve ${hud.service}?` : `Verifying ${methodStr}…`
                            if (hud.state === "confirmed_early")
                                return `${hud.service} approved`
                            if (hud.state === "wait_enter")
                                return `Verified (${hud.bioMethod || methodStr})`
                            if (hud.state === "ok")
                                return `Unlocked (${hud.bioMethod || "biometric"})`
                            if (hud.state === "fail")
                                return "Not recognized"
                            return ""
                        }
                    }

                    Text {
                        Layout.fillWidth: true
                        color: "#a6b4c4"
                        font.pixelSize: 11
                        elide: Text.ElideRight
                        text: {
                            const methodStr = hud.raceFprintd ? "face or finger" : "face"
                            const hasDetail = hud.detail.length > 0
                            if (hud.state === "scanning") {
                                if (hud.confirmRequired)
                                    return hasDetail ? `${hud.detail} • Enter to allow` : `Scanning ${methodStr} • Press Enter to allow`
                                return hasDetail ? hud.detail : `Authentication for ${hud.service}`
                            }
                            if (hud.state === "confirmed_early")
                                return hasDetail ? `Finishing ${methodStr} • ${hud.detail}` : `Finishing ${methodStr} check…`
                            if (hud.state === "wait_enter")
                                return hasDetail ? `Enter to run: ${hud.detail}` : `Press Enter to run ${hud.service} • Esc to cancel`
                            if (hud.state === "ok")
                                return hasDetail ? hud.detail : hud.service
                            if (hud.state === "fail")
                                return `Falling back to password (${hud.service})`
                            return ""
                        }
                    }
                }

                Rectangle {
                    visible: hud.confirmRequired && (hud.state === "scanning" || hud.state === "confirmed_early" || hud.state === "wait_enter")
                    Layout.alignment: Qt.AlignVCenter
                    implicitWidth: badgeText.implicitWidth + 18
                    implicitHeight: 26
                    radius: 8
                    color: (hud.state === "wait_enter" || hud.state === "confirmed_early")
                        ? "#4510b981" : "#333daee9"
                    border.width: 1
                    border.color: (hud.state === "wait_enter" || hud.state === "confirmed_early")
                        ? "#cc34d399" : "#8c3daee9"

                    Text {
                        id: badgeText
                        anchors.centerIn: parent
                        color: "#eef7fc"
                        font.pixelSize: 11
                        font.weight: Font.DemiBold
                        text: hud.state === "confirmed_early" ? "✓" : (hud.state === "wait_enter" ? "Enter ↵" : "Enter")
                    }

                    MouseArea {
                        anchors.fill: parent
                        cursorShape: Qt.PointingHandCursor
                        onClicked: hud.confirm()
                    }
                }
            }
        }
    }
}
