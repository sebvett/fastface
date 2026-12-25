import QtQuick

/* Line-drawn step glyphs in one stroke style: face, finger, hand, enter, check, cross. */
Canvas {
    id: icon
    property string kind: "face"
    property color color: "white"
    property real stroke: Math.max(1.4, Math.min(width, height) / 14)

    /* Face (B3 Horizon Split-Prism) animation state: "idle", "searching", "found", "fail". */
    property string faceState: "idle"
    property real faceShear: 2.0
    property real faceExpandY: 0.0
    property real faceArcScale: 1.0
    property real faceDotScale: 1.0
    property real faceClose: 0.0
    property real faceShakeX: 0.0

    implicitWidth: 24
    implicitHeight: 24
    antialiasing: true

    onKindChanged: requestPaint()
    onColorChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()
    onFaceShearChanged: requestPaint()
    onFaceExpandYChanged: requestPaint()
    onFaceArcScaleChanged: requestPaint()
    onFaceDotScaleChanged: requestPaint()
    onFaceCloseChanged: requestPaint()
    onFaceShakeXChanged: requestPaint()

    onFaceStateChanged: {
        if (kind !== "face") return
        if (faceState === "searching") {
            faceExpandY = 0.0
            faceArcScale = 1.0
            faceDotScale = 1.0
            faceClose = 0.0
            faceShakeX = 0.0
            failShake.stop()
            searchAnim.restart()
        } else {
            searchAnim.stop()
            if (faceState === "found") {
                faceShear = 0.0
                faceExpandY = 2.0
                faceArcScale = 1.15
                faceDotScale = 1.5
                faceClose = 0.0
                faceShakeX = 0.0
                failShake.stop()
            } else if (faceState === "fail") {
                faceShear = 0.0
                faceExpandY = 0.0
                faceArcScale = 1.0
                faceDotScale = 0.95
                faceClose = 1.0
                failShake.restart()
            } else {
                faceShear = 2.0
                faceExpandY = 0.0
                faceArcScale = 1.0
                faceDotScale = 1.0
                faceClose = 0.0
                faceShakeX = 0.0
                failShake.stop()
            }
        }
    }

    Behavior on faceShear { enabled: icon.faceState !== "searching"; NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
    Behavior on faceExpandY { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
    Behavior on faceArcScale { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
    Behavior on faceDotScale { NumberAnimation { duration: 240; easing.type: Easing.OutCubic } }
    Behavior on faceClose { NumberAnimation { duration: 180; easing.type: Easing.OutCubic } }

    SequentialAnimation {
        id: searchAnim
        running: icon.kind === "face" && icon.faceState === "searching"
        loops: Animation.Infinite
        NumberAnimation { target: icon; property: "faceShear"; from: -2.5; to: 2.5; duration: 575; easing.type: Easing.InOutSine }
        NumberAnimation { target: icon; property: "faceShear"; from: 2.5; to: -2.5; duration: 575; easing.type: Easing.InOutSine }
    }

    SequentialAnimation {
        id: failShake
        running: false
        NumberAnimation { target: icon; property: "faceShakeX"; to: -2.0; duration: 70 }
        NumberAnimation { target: icon; property: "faceShakeX"; to: 2.0; duration: 70 }
        NumberAnimation { target: icon; property: "faceShakeX"; to: -1.2; duration: 70 }
        NumberAnimation { target: icon; property: "faceShakeX"; to: 1.2; duration: 70 }
        NumberAnimation { target: icon; property: "faceShakeX"; to: 0.0; duration: 70 }
    }

    onPaint: {
        const ctx = getContext("2d")
        let w = width
        const h = height
        ctx.reset()
        ctx.clearRect(0, 0, w, h)
        ctx.strokeStyle = icon.color
        ctx.fillStyle = icon.color
        ctx.lineWidth = icon.stroke
        ctx.lineCap = "round"
        ctx.lineJoin = "round"

        if (kind === "face") {
            /* B3 Horizon Split-Prism in a 24x24 design grid. */
            const s = Math.min(w, h) / 24
            const cx = w / 2 + icon.faceShakeX * s
            const cy = h / 2
            ctx.lineWidth = Math.max(2.0, 1.9 * s)

            /* Outer split arcs (fade and flatten vertically as faceClose -> 1). */
            const arcAlpha = Math.max(0, 1 - icon.faceClose)
            if (arcAlpha > 0.01) {
                const r = 6.9 * icon.faceArcScale * s
                const ang = 0.3831 // asin(2.58 / 6.9) matching M5.6 10.1 A6.9 6.9
                const flatY = 1 - 0.85 * icon.faceClose
                const collapse = 3.2 * icon.faceClose

                ctx.save()
                ctx.globalAlpha = arcAlpha
                ctx.translate(cx + icon.faceShear * s, cy + (0.68 - icon.faceExpandY + collapse) * s)
                ctx.scale(1, flatY)
                ctx.beginPath()
                ctx.arc(0, 0, r, Math.PI + ang, Math.PI * 2 - ang, false)
                ctx.stroke()
                ctx.restore()

                ctx.save()
                ctx.globalAlpha = arcAlpha
                ctx.translate(cx - icon.faceShear * s, cy + (-0.68 + icon.faceExpandY - collapse) * s)
                ctx.scale(1, flatY)
                ctx.beginPath()
                ctx.arc(0, 0, r, ang, Math.PI - ang, false)
                ctx.stroke()
                ctx.restore()
            }

            /* Closed-eye fail state: _ . _ */
            if (icon.faceClose > 0.01) {
                const scaleX = 0.7 + 0.3 * icon.faceClose
                ctx.save()
                ctx.globalAlpha = icon.faceClose
                ctx.beginPath()
                ctx.moveTo(cx - 7.8 * scaleX * s, cy)
                ctx.lineTo(cx - 3.7 * scaleX * s, cy)
                ctx.moveTo(cx + 3.7 * scaleX * s, cy)
                ctx.lineTo(cx + 7.8 * scaleX * s, cy)
                ctx.stroke()
                ctx.restore()
            }

            /* Centre iris dot. */
            ctx.beginPath()
            ctx.arc(cx, cy, 1.9 * icon.faceDotScale * s, 0, Math.PI * 2)
            ctx.fill()
        } else if (kind === "finger") {
            const cx = w / 2, cy = h * 0.56
            const radii = [w * 0.12, w * 0.24, w * 0.36]
            for (let i = 0; i < radii.length; i++) {
                ctx.beginPath()
                ctx.arc(cx, cy, radii[i], Math.PI * 1.05, Math.PI * 1.95 + (i === 1 ? 0.15 : 0))
                ctx.stroke()
            }
            ctx.beginPath()
            ctx.moveTo(cx - radii[0], cy); ctx.quadraticCurveTo(cx - radii[0], cy + h * 0.22, cx, cy + h * 0.32)
            ctx.moveTo(cx + radii[0], cy); ctx.quadraticCurveTo(cx + radii[0] + w * 0.02, cy + h * 0.2, cx + w * 0.16, cy + h * 0.28)
            ctx.moveTo(cx - radii[1], cy); ctx.quadraticCurveTo(cx - radii[1], cy + h * 0.18, cx - w * 0.12, cy + h * 0.3)
            ctx.moveTo(cx + radii[1], cy - h * 0.02); ctx.lineTo(cx + radii[1], cy + h * 0.1)
            ctx.stroke()
        } else if (kind === "hand" || kind === "lowerhand") {
            if (kind === "lowerhand") {
                /* An arrow from the fingertips round the left to the base of the palm. The
                 * icon is wider than high to make room for it. */
                ctx.beginPath()
                ctx.moveTo(h * 0.52, h * 0.11)
                ctx.bezierCurveTo(h * 0.24, h * 0.18, h * 0.16, h * 0.46, h * 0.18, h * 0.90)
                ctx.moveTo(h * 0.05, h * 0.76)
                ctx.lineTo(h * 0.18, h * 0.91)
                ctx.lineTo(h * 0.31, h * 0.75)
                ctx.stroke()
                ctx.translate(w - h * 0.88, 0)
                w = h
            }
            /* Open palm, fingers up: four fingers, thumb out to the side, palm base. */
            const fw = w * 0.11
            const tops = [0.30, 0.14, 0.10, 0.18]
            const xs = [0.30, 0.43, 0.56, 0.69]
            ctx.beginPath()
            for (let i = 0; i < 4; i++) {
                const x = w * xs[i]
                ctx.moveTo(x - fw / 2, h * 0.56)
                ctx.lineTo(x - fw / 2, h * tops[i] + fw / 2)
                ctx.arc(x, h * tops[i] + fw / 2, fw / 2, Math.PI, 0)
                ctx.lineTo(x + fw / 2, h * 0.56)
            }
            ctx.moveTo(w * 0.245, h * 0.56)
            ctx.lineTo(w * 0.15, h * 0.48)
            ctx.quadraticCurveTo(w * 0.08, h * 0.46, w * 0.10, h * 0.55)
            ctx.lineTo(w * 0.27, h * 0.82)
            ctx.quadraticCurveTo(w * 0.36, h * 0.92, w * 0.52, h * 0.92)
            ctx.quadraticCurveTo(w * 0.70, h * 0.92, w * 0.745, h * 0.74)
            ctx.lineTo(w * 0.745, h * 0.56)
            ctx.stroke()
        } else if (kind === "enter") {
            ctx.beginPath()
            ctx.moveTo(w * 0.80, h * 0.20)
            ctx.lineTo(w * 0.80, h * 0.58)
            ctx.lineTo(w * 0.22, h * 0.58)
            ctx.moveTo(w * 0.38, h * 0.42)
            ctx.lineTo(w * 0.22, h * 0.58)
            ctx.lineTo(w * 0.38, h * 0.74)
            ctx.stroke()
        } else if (kind === "check") {
            ctx.beginPath()
            ctx.moveTo(w * 0.20, h * 0.54)
            ctx.lineTo(w * 0.42, h * 0.74)
            ctx.lineTo(w * 0.82, h * 0.28)
            ctx.stroke()
        } else if (kind === "cross") {
            ctx.beginPath()
            ctx.moveTo(w * 0.26, h * 0.26); ctx.lineTo(w * 0.74, h * 0.74)
            ctx.moveTo(w * 0.74, h * 0.26); ctx.lineTo(w * 0.26, h * 0.74)
            ctx.stroke()
        } else if (kind === "key") {
            ctx.beginPath(); ctx.arc(w * 0.34, h * 0.5, w * 0.16, 0, Math.PI * 2); ctx.stroke()
            ctx.beginPath()
            ctx.moveTo(w * 0.50, h * 0.5); ctx.lineTo(w * 0.86, h * 0.5)
            ctx.moveTo(w * 0.74, h * 0.5); ctx.lineTo(w * 0.74, h * 0.64)
            ctx.moveTo(w * 0.84, h * 0.5); ctx.lineTo(w * 0.84, h * 0.62)
            ctx.stroke()
        }
    }
}
