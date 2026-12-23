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
        duration: 1500
        loops: Animation.Infinite
        running: root.visible && hud.state !== "idle" && hud.state !== "fail"
    }

    onPhaseChanged: {
        topBarCanvas.requestPaint()
        faceCanvas.requestPaint()
        fingerCanvas.requestPaint()
    }

    Connections {
        target: hud
        function onChanged() {
            topBarCanvas.requestPaint()
            faceCanvas.requestPaint()
            fingerCanvas.requestPaint()
            if (root.visible) {
                keyCatcher.forceActiveFocus()
            }
        }
    }

    onVisibleChanged: {
        if (visible) {
            keyCatcher.forceActiveFocus()
            topBarCanvas.requestPaint()
            faceCanvas.requestPaint()
            fingerCanvas.requestPaint()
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
            clip: true
            color: "#ec181c22"
            border.width: 1.5
            border.color: {
                if (hud.state === "ok" || hud.state === "wait_enter") return "#cc34d399"
                if (hud.state === "fail") return "#ccf87171"
                if (hud.state === "confirmed_early") return "#9934d399"
                return "#663daee9"
            }

            /* Top-edge camera-side light bar */
            Canvas {
                id: topBarCanvas
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                height: 5

                onPaint: {
                    const ctx = getContext("2d")
                    ctx.clearRect(0, 0, width, height)

                    if (hud.state === "fail") {
                        ctx.fillStyle = "#f87171"
                        ctx.fillRect(0, 0, width, 3)
                        return
                    }

                    if (hud.state === "wait_enter" || hud.state === "ok") {
                        const breathe = hud.state === "ok"
                            ? 1.0
                            : (0.65 + 0.35 * (0.5 + 0.5 * Math.sin(root.phase * 1.5)))
                        ctx.fillStyle = `rgba(52, 211, 153, ${breathe})`
                        ctx.fillRect(0, 0, width, 3)
                        const glow = ctx.createLinearGradient(0, 0, 0, height)
                        glow.addColorStop(0.0, `rgba(52, 211, 153, ${0.45 * breathe})`)
                        glow.addColorStop(1.0, "rgba(52, 211, 153, 0.0)")
                        ctx.fillStyle = glow
                        ctx.fillRect(0, 0, width, height)
                        return
                    }

                    /* Scanning / confirmed_early: sweeping glowing light beam under the camera */
                    const isGreen = (hud.state === "confirmed_early")
                    const rgb = isGreen ? "52, 211, 153" : "61, 174, 233"
                    ctx.fillStyle = `rgba(${rgb}, 0.16)`
                    ctx.fillRect(0, 0, width, 3)

                    const sweep = 0.5 + 0.5 * Math.sin(root.phase)
                    const beamW = Math.max(96, width * 0.32)
                    const bx = (width - beamW) * sweep
                    const grad = ctx.createLinearGradient(bx, 0, bx + beamW, 0)
                    grad.addColorStop(0.0, `rgba(${rgb}, 0.0)`)
                    grad.addColorStop(0.5, `rgba(${rgb}, 0.98)`)
                    grad.addColorStop(1.0, `rgba(${rgb}, 0.0)`)
                    ctx.fillStyle = grad
                    ctx.fillRect(bx, 0, beamW, 3.5)
                }
            }

            RowLayout {
                anchors.fill: parent
                anchors.leftMargin: 16
                anchors.rightMargin: 16
                anchors.topMargin: 3
                spacing: 12

                /* Biometric indicator icons (face + optional fingerprint) */
                Row {
                    Layout.alignment: Qt.AlignVCenter
                    spacing: 6

                    Canvas {
                        id: faceCanvas
                        width: 26
                        height: 26

                        onPaint: {
                            const ctx = getContext("2d")
                            ctx.clearRect(0, 0, width, height)

                            const authed = (hud.state === "wait_enter" || hud.state === "ok")
                            const isFaceWin = authed && (hud.bioMethod === "face" || hud.bioMethod === "")
                            const isOtherWin = authed && hud.bioMethod === "finger"
                            const isFail = (hud.state === "fail")

                            let col = "rgba(226, 238, 248, 0.92)"
                            if (isFaceWin) col = "#34d399"
                            else if (isOtherWin) col = "rgba(160, 176, 192, 0.28)"
                            else if (isFail) col = "#f87171"
                            else if (hud.state === "confirmed_early") col = "#7ee6bc"

                            ctx.strokeStyle = col
                            ctx.fillStyle = col
                            ctx.lineWidth = 1.9
                            ctx.lineCap = "round"
                            ctx.lineJoin = "round"

                            const m = 3, l = 5.5, w = width, h = height
                            /* Corner brackets */
                            ctx.beginPath()
                            ctx.moveTo(m, m + l); ctx.lineTo(m, m); ctx.lineTo(m + l, m)
                            ctx.moveTo(w - m - l, m); ctx.lineTo(w - m, m); ctx.lineTo(w - m, m + l)
                            ctx.moveTo(m, h - m - l); ctx.lineTo(m, h - m); ctx.lineTo(m + l, h - m)
                            ctx.moveTo(w - m - l, h - m); ctx.lineTo(w - m, h - m); ctx.lineTo(w - m, h - m - l)
                            ctx.stroke()

                            /* Eyes */
                            ctx.beginPath()
                            ctx.arc(w * 0.36, h * 0.42, 1.35, 0, Math.PI * 2)
                            ctx.fill()
                            ctx.beginPath()
                            ctx.arc(w * 0.64, h * 0.42, 1.35, 0, Math.PI * 2)
                            ctx.fill()

                            /* Nose bridge + subtle smile */
                            ctx.lineWidth = 1.5
                            ctx.beginPath()
                            ctx.moveTo(w * 0.50, h * 0.40)
                            ctx.lineTo(w * 0.50, h * 0.56)
                            ctx.stroke()

                            ctx.beginPath()
                            ctx.arc(w * 0.50, h * 0.53, 4.4, Math.PI * 0.22, Math.PI * 0.78)
                            ctx.stroke()
                        }
                    }

                    Canvas {
                        id: fingerCanvas
                        width: 26
                        height: 26
                        visible: hud.raceFprintd

                        onPaint: {
                            const ctx = getContext("2d")
                            ctx.clearRect(0, 0, width, height)

                            const authed = (hud.state === "wait_enter" || hud.state === "ok")
                            const isFingerWin = authed && hud.bioMethod === "finger"
                            const isOtherWin = authed && (hud.bioMethod === "face" || hud.bioMethod === "")
                            const isFail = (hud.state === "fail")

                            let col = "rgba(226, 238, 248, 0.92)"
                            if (isFingerWin) col = "#34d399"
                            else if (isOtherWin) col = "rgba(160, 176, 192, 0.28)"
                            else if (isFail) col = "#f87171"
                            else if (hud.state === "confirmed_early") col = "#7ee6bc"

                            ctx.strokeStyle = col
                            ctx.lineWidth = 1.7
                            ctx.lineCap = "round"

                            const cx = width / 2
                            const cy = height / 2 + 1.5

                            /* Concentric fingerprint ridge arcs */
                            const radii = [3.2, 6.2, 9.2]
                            const spans = [
                                [Math.PI * 1.15, Math.PI * 1.95],
                                [Math.PI * 0.98, Math.PI * 2.12],
                                [Math.PI * 1.05, Math.PI * 1.95]
                            ]
                            for (let i = 0; i < radii.length; i++) {
                                ctx.beginPath()
                                ctx.arc(cx, cy - 0.5, radii[i], spans[i][0], spans[i][1])
                                ctx.stroke()
                            }
                            /* Lower ridge tails */
                            ctx.beginPath()
                            ctx.moveTo(cx - 3.0, cy + 1.2)
                            ctx.quadraticCurveTo(cx - 2.6, cy + 6.5, cx + 0.5, cy + 8.6)
                            ctx.moveTo(cx, cy - 0.8)
                            ctx.quadraticCurveTo(cx + 0.4, cy + 4.8, cx + 3.4, cy + 7.2)
                            ctx.moveTo(cx + 3.2, cy + 1.2)
                            ctx.quadraticCurveTo(cx + 3.8, cy + 4.6, cx + 6.0, cy + 6.0)
                            ctx.moveTo(cx - 6.0, cy + 0.6)
                            ctx.quadraticCurveTo(cx - 6.0, cy + 5.2, cx - 3.0, cy + 8.0)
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
                            if (hud.state === "scanning")
                                return (hud.confirmRequired || hud.gestureRequired) ? `Approve ${hud.service}?` : "Authenticating…"
                            if (hud.state === "confirmed_early")
                                return "Approved — verifying…"
                            if (hud.state === "wait_enter")
                                return "Verified — press Enter"
                            if (hud.state === "ok")
                                return "Unlocked"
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
                            const hasDetail = hud.detail.length > 0
                            if (hud.state === "scanning")
                                return hud.gestureRequired
                                    ? (hasDetail ? `Raise your hand to allow • ${hud.detail}` : "Raise your hand to allow • Esc to cancel")
                                    : (hasDetail ? hud.detail : (hud.confirmRequired ? "Press Enter to allow" : hud.service))
                            if (hud.state === "confirmed_early")
                                return hasDetail ? hud.detail : hud.service
                            if (hud.state === "wait_enter")
                                return hasDetail ? hud.detail : `Enter to run ${hud.service} • Esc to cancel`
                            if (hud.state === "ok")
                                return hasDetail ? hud.detail : hud.service
                            if (hud.state === "fail")
                                return `Password fallback (${hud.service})`
                            return ""
                        }
                    }
                }

                /* Raised-hand mode: a hand badge replaces the Enter key. It is not clickable;
                 * only the camera can approve. */
                Rectangle {
                    visible: hud.gestureRequired && hud.state === "scanning"
                    Layout.alignment: Qt.AlignVCenter
                    implicitWidth: 34
                    implicitHeight: 26
                    radius: 8
                    color: "#333daee9"
                    border.width: 1
                    border.color: "#8c3daee9"

                    Text {
                        id: handGlyph
                        anchors.horizontalCenter: parent.horizontalCenter
                        y: 3
                        font.pixelSize: 15
                        text: "\u270B"
                        SequentialAnimation on y {
                            running: hud.gestureRequired && hud.state === "scanning"
                            loops: Animation.Infinite
                            NumberAnimation { from: 5; to: 1; duration: 520; easing.type: Easing.OutQuad }
                            NumberAnimation { from: 1; to: 5; duration: 520; easing.type: Easing.InQuad }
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
