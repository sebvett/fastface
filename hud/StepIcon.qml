import QtQuick

/* Line-drawn step glyphs in one stroke style: face, finger, hand, enter, check, cross. */
Canvas {
    id: icon
    property string kind: "face"
    property color color: "white"
    property real stroke: Math.max(1.4, Math.min(width, height) / 14)

    implicitWidth: 24
    implicitHeight: 24
    antialiasing: true

    onKindChanged: requestPaint()
    onColorChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()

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
            /* A head lit from one side. The same drawing is in kcm/fastface.svg. */
            const u = w / 24, eye = 1.7 * u
            const left = () => {   /* from the chin up to the crown */
                ctx.bezierCurveTo(8 * u, 21 * u, 4.6 * u, 16.4 * u, 4.6 * u, 10.4 * u)
                ctx.bezierCurveTo(4.6 * u, 6 * u, 7.4 * u, 3 * u, 12 * u, 3 * u)
            }
            ctx.beginPath()
            ctx.moveTo(12 * u, 3 * u)
            ctx.bezierCurveTo(16.6 * u, 3 * u, 19.4 * u, 6 * u, 19.4 * u, 10.4 * u)
            ctx.bezierCurveTo(19.4 * u, 16.4 * u, 16 * u, 21 * u, 12 * u, 21 * u)
            left()
            ctx.closePath()
            ctx.stroke()
            ctx.fillRule = Qt.OddEvenFill
            ctx.beginPath()
            ctx.moveTo(12 * u, 21 * u)
            left()
            ctx.closePath()
            ctx.moveTo(8.5 * u + eye, 10.7 * u)
            ctx.arc(8.5 * u, 10.7 * u, eye, 0, Math.PI * 2)
            ctx.fill()
            ctx.beginPath(); ctx.arc(15.5 * u, 10.7 * u, eye, 0, Math.PI * 2); ctx.fill()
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
