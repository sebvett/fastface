import QtQuick
import QtQuick.Controls as QQC2
import QtQuick.Effects
import QtQuick.Layouts

import org.kde.kirigami as Kirigami
import org.kde.kirigamiaddons.formcard as FormCard

Kirigami.ScrollablePage {
    id: root

    title: i18n("Face Authentication")

    actions: [
        Kirigami.Action {
            icon.name: "view-refresh"
            text: i18n("Refresh")
            enabled: !kcm.busy
            onTriggered: kcm.refreshStatus()
        },
        Kirigami.Action {
            icon.name: "process-stop"
            text: i18n("Cancel")
            visible: kcm.busy
            onTriggered: kcm.cancelOperation()
        }
    ]

    function resultMessageType(status) {
        switch (status) {
        case 0: /* FF_RESP_OK */
            return Kirigami.MessageType.Positive;
        case 1: /* FF_RESP_NO_MATCH */
        case 3: /* FF_RESP_NO_FACE */
        case 4: /* FF_RESP_NOT_ENROLLED */
        case 5: /* FF_RESP_TIMEOUT */
        case 6: /* FF_RESP_BUSY */
        case 9: /* FF_RESP_CANCELLED */
            return Kirigami.MessageType.Warning;
        case 2: /* FF_RESP_SPOOF */
        case 7: /* FF_RESP_DENIED */
        case 8: /* FF_RESP_ERROR */
        case 10: /* FF_RESP_LOCKED_OUT */
            return Kirigami.MessageType.Error;
        default:
            return Kirigami.MessageType.Information;
        }
    }

    function formattedStatusMessage() {
        if (!kcm.hasResult) {
            return kcm.lastMessage;
        }
        const extras = [];
        if (kcm.lastBlinkSeen) {
            extras.push(i18n("blink"));
        }
        if (kcm.lastUsedIrOnly) {
            extras.push(i18n("IR only"));
        }
        const suffix = extras.length > 0 ? " (" + extras.join(", ") + ")" : "";
        return i18n("%1 (%2 ms, match %3, liveness %4)%5",
                    kcm.lastMessage,
                    kcm.lastLatencyMs,
                    kcm.lastIdentityScore.toFixed(3),
                    kcm.lastLiveScore.toFixed(3),
                    suffix);
    }

    QtObject {
        id: factorsDraft
        property bool face: true
        property bool finger: false
        property bool hand: false
        property bool enter: true

        function load() {
            const list = (kcm.factors || "face,enter").split(",");
            hand = list.indexOf("hand") >= 0;
            face = list.indexOf("face") >= 0 || hand;
            finger = list.indexOf("finger") >= 0;
            enter = list.indexOf("enter") >= 0;
        }

        readonly property string value: {
            const out = [];
            if (face) {
                out.push("face");
            }
            if (finger) {
                out.push("finger");
            }
            if (face && hand) {
                out.push("hand");
            }
            if (enter) {
                out.push("enter");
            }
            return out.join(",");
        }

        readonly property bool valid: face || finger
        readonly property bool dirty: value !== kcm.factors

        Component.onCompleted: load()
    }

    /* Only resync the draft when the on-disk factors actually change, so a
     * cancelled or failed pkexec prompt keeps the pending selection and Retry. */
    Connections {
        target: kcm
        function onFactorsChanged() {
            factorsDraft.load();
        }
    }

    ColumnLayout {
        width: root.flickable.width
        spacing: 0

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 30
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Kirigami.Units.largeSpacing
            Layout.leftMargin: Kirigami.Units.largeSpacing
            Layout.rightMargin: Kirigami.Units.largeSpacing
            visible: !kcm.connected
            type: Kirigami.MessageType.Warning
            text: i18n("fastfaced is not running. Start it with: sudo systemctl start fastfaced")
            actions: [
                Kirigami.Action {
                    icon.name: "view-refresh"
                    text: i18n("Retry")
                    enabled: !kcm.busy
                    onTriggered: kcm.refreshStatus()
                }
            ]
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 30
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Kirigami.Units.largeSpacing
            Layout.leftMargin: Kirigami.Units.largeSpacing
            Layout.rightMargin: Kirigami.Units.largeSpacing
            visible: kcm.connected && kcm.lastMessage.length > 0
            type: root.resultMessageType(kcm.lastStatus)
            text: root.formattedStatusMessage()
        }

        /* Face enrollment and calibration */
        FormCard.FormHeader {
            title: i18n("Face")
        }

        FormCard.FormCard {
            FormCard.FormTextDelegate {
                id: templateRow
                text: kcm.currentUser
                description: {
                    if (!kcm.connected) {
                        return i18n("Daemon offline");
                    }
                    if (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0) {
                        return i18n("Set up (%1 IR, %2 RGB)", kcm.enrolledIr, kcm.enrolledRgb);
                    }
                    return i18n("Not set up");
                }
                icon.name: kcm.connected ? "user-identity" : "dialog-warning"
            }

            FormCard.FormDelegateSeparator { above: templateRow; below: calGuideDelegate; visible: kcm.calibrating }

            FormCard.AbstractFormDelegate {
                id: calGuideDelegate
                focusPolicy: Qt.NoFocus
                background: null
                visible: kcm.calibrating

                contentItem: ColumnLayout {
                    spacing: Kirigami.Units.smallSpacing

                    /* Live preview inside the face oval, a dot that circles it for the
                     * head sweep, and target rings for the lean back / lean in step. */
                    Item {
                        id: guide
                        Layout.alignment: Qt.AlignHCenter
                        Layout.preferredWidth: Kirigami.Units.gridUnit * 16
                        Layout.preferredHeight: Kirigami.Units.gridUnit * 15

                        readonly property real ovalH: height * 0.70
                        readonly property real ovalW: ovalH * 200 / 240
                        readonly property real orbitX: ovalW / 2 + Kirigami.Units.gridUnit * 1.4
                        readonly property real orbitY: ovalH / 2 + Kirigami.Units.gridUnit * 1.4
                        readonly property bool depthStep: kcm.calibrationPhase >= 2

                        Canvas {
                            id: ovalBack
                            anchors.centerIn: parent
                            width: guide.ovalW
                            height: guide.ovalH
                            visible: preview.status !== Image.Ready
                            onPaint: {
                                const ctx = getContext("2d");
                                ctx.clearRect(0, 0, width, height);
                                ctx.fillStyle = Kirigami.Theme.alternateBackgroundColor;
                                ctx.beginPath();
                                ctx.ellipse(0, 0, width, height);
                                ctx.fill();
                            }
                        }

                        Image {
                            id: preview
                            anchors.centerIn: parent
                            width: guide.ovalW
                            height: guide.ovalH
                            source: kcm.previewUrl
                            cache: false
                            asynchronous: false
                            smooth: true
                            fillMode: Image.PreserveAspectCrop
                            visible: false
                        }

                        Item {
                            id: ovalMask
                            anchors.centerIn: parent
                            width: guide.ovalW
                            height: guide.ovalH
                            layer.enabled: true
                            visible: false
                            Canvas {
                                anchors.fill: parent
                                onPaint: {
                                    const ctx = getContext("2d");
                                    ctx.clearRect(0, 0, width, height);
                                    ctx.fillStyle = "white";
                                    ctx.beginPath();
                                    ctx.ellipse(0, 0, width, height);
                                    ctx.fill();
                                }
                            }
                        }

                        MultiEffect {
                            anchors.centerIn: parent
                            width: guide.ovalW
                            height: guide.ovalH
                            source: preview
                            maskEnabled: true
                            maskSource: ovalMask
                            maskThresholdMin: 0.5
                            maskSpreadAtMin: 0.08
                            visible: preview.status === Image.Ready
                        }

                        Canvas {
                            id: overlay
                            anchors.fill: parent
                            onPaint: {
                                const ctx = getContext("2d");
                                ctx.clearRect(0, 0, width, height);
                                const cx = width / 2, cy = height / 2;
                                const rx = guide.ovalW / 2, ry = guide.ovalH / 2;

                                ctx.strokeStyle = Qt.alpha(Kirigami.Theme.textColor, 0.35);
                                ctx.lineWidth = 2;
                                ctx.beginPath();
                                ctx.ellipse(cx - rx, cy - ry, rx * 2, ry * 2);
                                ctx.stroke();

                                /* Overall progress around the oval. */
                                const p = Math.min(1, Math.max(0, kcm.calibrationProgress));
                                const pad = Kirigami.Units.smallSpacing + 2;
                                if (p > 0) {
                                    ctx.save();
                                    ctx.translate(cx, cy);
                                    ctx.scale(rx + pad, ry + pad);
                                    ctx.beginPath();
                                    ctx.arc(0, 0, 1, -Math.PI / 2, -Math.PI / 2 + 2 * Math.PI * p);
                                    ctx.restore();
                                    ctx.strokeStyle = Kirigami.Theme.highlightColor;
                                    ctx.lineWidth = 4;
                                    ctx.stroke();
                                }

                                /* Lean back / lean in: dashed ring the face should match.
                                 * The preview crop is fixed, so the face visibly shrinks/grows. */
                                if (guide.depthStep && kcm.depthTarget > 0) {
                                    const fw = rx * 2 * 0.38 * kcm.depthTarget;
                                    const fh = fw * 1.3;
                                    ctx.strokeStyle = kcm.depthProgress >= 1 ? Kirigami.Theme.positiveTextColor
                                                                            : Kirigami.Theme.neutralTextColor;
                                    ctx.lineWidth = 2.5;
                                    ctx.setLineDash([6, 4]);
                                    ctx.beginPath();
                                    ctx.ellipse(cx - fw / 2, cy - fh / 2, fw, fh);
                                    ctx.stroke();
                                    ctx.setLineDash([]);
                                }
                            }
                            Connections {
                                target: kcm
                                function onCalibrationChanged() { overlay.requestPaint(); }
                            }
                        }

                        /* Gaze target: centre first, then one smooth circle around the oval. */
                        Rectangle {
                            id: dot
                            width: Kirigami.Units.gridUnit * 0.9
                            height: width
                            radius: width / 2
                            color: Kirigami.Theme.positiveTextColor
                            border.color: Kirigami.Theme.backgroundColor
                            border.width: 2
                            visible: kcm.calibrating && !guide.depthStep
                            x: guide.width / 2 + kcm.targetX * guide.orbitX - width / 2
                            y: guide.height / 2 + kcm.targetY * guide.orbitY - height / 2
                            Behavior on x { NumberAnimation { duration: 90 } }
                            Behavior on y { NumberAnimation { duration: 90 } }
                        }
                    }

                    QQC2.Label {
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignHCenter
                        wrapMode: Text.WordWrap
                        text: kcm.calibrationHint.length > 0 ? kcm.calibrationHint : i18n("Look at the dot")
                    }
                }
            }

            FormCard.FormDelegateSeparator {
                above: kcm.calibrating ? calGuideDelegate : templateRow
                below: faceActionsRow
            }

            FormCard.AbstractFormDelegate {
                id: faceActionsRow
                focusPolicy: Qt.NoFocus
                background: null

                contentItem: RowLayout {
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.Button {
                        text: i18n("Test")
                        icon.name: "checkmark"
                        enabled: kcm.connected && !kcm.busy && !kcm.calibrating && (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
                        onClicked: kcm.testVerify()
                    }

                    QQC2.Button {
                        text: i18n("Delete")
                        icon.name: "edit-delete"
                        enabled: kcm.connected && !kcm.busy && !kcm.calibrating && (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
                        onClicked: deleteDialog.open()
                    }

                    Item {
                        Layout.fillWidth: true
                    }

                    QQC2.BusyIndicator {
                        running: kcm.busy
                        visible: kcm.busy
                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: Kirigami.Units.iconSizes.smallMedium
                    }

                    QQC2.Button {
                        text: kcm.calibrating ? i18n("Stop") : i18n("Set Up Face")
                        icon.name: kcm.calibrating ? "process-stop" : "camera-web"
                        enabled: kcm.connected && !kcm.busy
                        onClicked: kcm.calibrating ? kcm.stopCalibration() : kcm.startCalibration()
                    }
                }
            }
        }

        /* Per-target PAM integration */
        FormCard.FormHeader {
            title: i18n("Enabled For")
        }

        FormCard.FormCard {
            FormCard.FormTextDelegate {
                id: lockSwitch
                text: i18n("Lock screen")
                enabled: !kcm.calibrating && !kcm.pamBusy
                onClicked: kcm.setTargetEnabled("lock", !kcm.lockEnabled)
                trailing: QQC2.Switch {
                    checked: kcm.lockEnabled
                    enabled: lockSwitch.enabled
                    onClicked: {
                        checked = Qt.binding(() => kcm.lockEnabled);
                        kcm.setTargetEnabled("lock", !kcm.lockEnabled);
                    }
                }
            }

            FormCard.FormDelegateSeparator { above: lockSwitch; below: loginSwitch }

            FormCard.FormTextDelegate {
                id: loginSwitch
                text: i18n("Login")
                enabled: !kcm.calibrating && !kcm.pamBusy
                onClicked: kcm.setTargetEnabled("login", !kcm.loginEnabled)
                trailing: QQC2.Switch {
                    checked: kcm.loginEnabled
                    enabled: loginSwitch.enabled
                    onClicked: {
                        checked = Qt.binding(() => kcm.loginEnabled);
                        kcm.setTargetEnabled("login", !kcm.loginEnabled);
                    }
                }
            }

            FormCard.FormDelegateSeparator { above: loginSwitch; below: sudoSwitch }

            FormCard.FormTextDelegate {
                id: sudoSwitch
                text: i18n("sudo and admin prompts")
                description: i18n("sudo, PolicyKit")
                enabled: !kcm.calibrating && !kcm.pamBusy
                onClicked: kcm.setTargetEnabled("sudo", !kcm.sudoEnabled)
                trailing: QQC2.Switch {
                    checked: kcm.sudoEnabled
                    enabled: sudoSwitch.enabled
                    onClicked: {
                        checked = Qt.binding(() => kcm.sudoEnabled);
                        kcm.setTargetEnabled("sudo", !kcm.sudoEnabled);
                    }
                }
            }

            /* Verification steps nested directly under sudo */
            ColumnLayout {
                Layout.fillWidth: true
                Layout.bottomMargin: Kirigami.Units.smallSpacing
                visible: kcm.sudoEnabled
                spacing: 0

                FormCard.FormCheckDelegate {
                    id: faceCheck
                    Layout.leftMargin: Kirigami.Units.gridUnit
                    text: i18n("Face")
                    leading: StepIcon {
                        kind: "face"
                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: Kirigami.Units.iconSizes.smallMedium
                        color: factorsDraft.face ? Kirigami.Theme.highlightColor : Kirigami.Theme.disabledTextColor
                    }
                    checked: factorsDraft.face
                    enabled: !kcm.calibrating && !kcm.pamBusy
                    onToggled: {
                        factorsDraft.face = checked;
                        if (!checked) {
                            factorsDraft.hand = false;
                        }
                    }
                }

                FormCard.FormCheckDelegate {
                    id: handCheck
                    Layout.leftMargin: Kirigami.Units.gridUnit * 2
                    visible: factorsDraft.face
                    text: i18n("Raised hand")
                    leading: StepIcon {
                        kind: "hand"
                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: Kirigami.Units.iconSizes.smallMedium
                        color: factorsDraft.hand ? Kirigami.Theme.highlightColor : Kirigami.Theme.disabledTextColor
                    }
                    checked: factorsDraft.hand
                    enabled: !kcm.calibrating && !kcm.pamBusy
                    onToggled: factorsDraft.hand = checked
                }

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.gridUnit + Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    Layout.bottomMargin: Kirigami.Units.smallSpacing
                    visible: factorsDraft.face && !factorsDraft.hand && !factorsDraft.finger && !factorsDraft.enter
                    type: Kirigami.MessageType.Warning
                    text: i18n("Face alone can approve prompts without intent.")
                }

                FormCard.FormCheckDelegate {
                    id: fingerCheck
                    Layout.leftMargin: Kirigami.Units.gridUnit
                    text: i18n("Fingerprint")
                    leading: StepIcon {
                        kind: "finger"
                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: Kirigami.Units.iconSizes.smallMedium
                        color: factorsDraft.finger ? Kirigami.Theme.highlightColor : Kirigami.Theme.disabledTextColor
                    }
                    checked: factorsDraft.finger
                    enabled: !kcm.calibrating && !kcm.pamBusy
                    onToggled: factorsDraft.finger = checked
                }

                FormCard.FormCheckDelegate {
                    id: enterCheck
                    Layout.leftMargin: Kirigami.Units.gridUnit
                    text: i18n("Enter key")
                    leading: StepIcon {
                        kind: "enter"
                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: Kirigami.Units.iconSizes.smallMedium
                        color: factorsDraft.enter ? Kirigami.Theme.neutralTextColor : Kirigami.Theme.disabledTextColor
                    }
                    checked: factorsDraft.enter
                    enabled: !kcm.calibrating && !kcm.pamBusy
                    onToggled: factorsDraft.enter = checked
                }

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.gridUnit + Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    Layout.bottomMargin: Kirigami.Units.smallSpacing
                    visible: factorsDraft.enter
                    type: Kirigami.MessageType.Warning
                    text: i18n("Enter key can be sent by local apps.")
                }

                Kirigami.InlineMessage {
                    Layout.fillWidth: true
                    Layout.leftMargin: Kirigami.Units.gridUnit + Kirigami.Units.largeSpacing
                    Layout.rightMargin: Kirigami.Units.largeSpacing
                    Layout.bottomMargin: Kirigami.Units.smallSpacing
                    visible: !factorsDraft.valid
                    type: Kirigami.MessageType.Warning
                    text: i18n("Select Face or Fingerprint.")
                }

                FormCard.AbstractFormDelegate {
                    id: factorsActionsRow
                    visible: factorsDraft.dirty || kcm.pamBusy
                    Layout.leftMargin: Kirigami.Units.gridUnit
                    focusPolicy: Qt.NoFocus
                    background: null

                    contentItem: RowLayout {
                        spacing: Kirigami.Units.smallSpacing

                        QQC2.Button {
                            text: i18n("Apply")
                            highlighted: factorsDraft.valid
                            enabled: !kcm.calibrating && !kcm.pamBusy && factorsDraft.valid
                            onClicked: kcm.setFactors(factorsDraft.value)
                        }

                        QQC2.Button {
                            text: i18n("Reset")
                            enabled: !kcm.pamBusy
                            onClicked: factorsDraft.load()
                        }

                        Item {
                            Layout.fillWidth: true
                        }

                        QQC2.BusyIndicator {
                            running: kcm.pamBusy
                            visible: kcm.pamBusy
                            implicitWidth: Kirigami.Units.iconSizes.smallMedium
                            implicitHeight: Kirigami.Units.iconSizes.smallMedium
                        }
                    }
                }
            }
        }

        /* Daemon options */
        FormCard.FormHeader {
            title: i18n("Options")
        }

        FormCard.FormCard {
            FormCard.FormTextDelegate {
                id: enhancedSwitch
                text: i18n("Require head turn")
                description: i18n("Slower; resists flat photos. Untested on real prints or masks.")
                enabled: !kcm.calibrating && !kcm.pamBusy
                onClicked: kcm.setEnhancedCheck(!kcm.enhancedCheck)
                trailing: QQC2.Switch {
                    checked: kcm.enhancedCheck
                    enabled: enhancedSwitch.enabled
                    onClicked: {
                        checked = Qt.binding(() => kcm.enhancedCheck);
                        kcm.setEnhancedCheck(!kcm.enhancedCheck);
                    }
                }
            }

            FormCard.FormDelegateSeparator { above: enhancedSwitch; below: darkIrSwitch }

            FormCard.FormSwitchDelegate {
                id: darkIrSwitch
                text: i18n("Dark IR fallback")
                description: i18n("Use IR only in low light")
                checked: kcm.allowDarkIr
                enabled: kcm.connected && !kcm.busy
                onToggled: {
                    kcm.setOption(kcm.flagAllowDarkIr, checked);
                    checked = Qt.binding(() => kcm.allowDarkIr);
                }
            }

            FormCard.FormDelegateSeparator { above: darkIrSwitch; below: sshBypassSwitch }

            FormCard.FormSwitchDelegate {
                id: sshBypassSwitch
                text: i18n("Skip on SSH")
                checked: kcm.sshBypass
                enabled: kcm.connected && !kcm.busy
                onToggled: {
                    kcm.setOption(kcm.flagSshBypass, checked);
                    checked = Qt.binding(() => kcm.sshBypass);
                }
            }

            FormCard.FormDelegateSeparator { above: sshBypassSwitch; below: lockSpoofSwitch }

            FormCard.FormSwitchDelegate {
                id: lockSpoofSwitch
                text: i18n("Lock on spoof")
                description: i18n("Alpha · untested on prints or masks")
                checked: kcm.lockOnSpoof
                enabled: kcm.connected && !kcm.busy
                onToggled: {
                    kcm.setOption(kcm.flagLockOnSpoof, checked);
                    checked = Qt.binding(() => kcm.lockOnSpoof);
                }
            }

            FormCard.FormDelegateSeparator { above: lockSpoofSwitch; below: lockImpostorSwitch }

            FormCard.FormSwitchDelegate {
                id: lockImpostorSwitch
                text: i18n("Lock on unknown face")
                description: i18n("Experimental · locks after repeated mismatches")
                checked: kcm.lockOnImpostor
                enabled: kcm.connected && !kcm.busy
                onToggled: {
                    kcm.setOption(kcm.flagLockOnImpostor, checked);
                    checked = Qt.binding(() => kcm.lockOnImpostor);
                }
            }
        }

        /* Hardware and daemon info */
        FormCard.FormHeader {
            title: i18n("System")
        }

        FormCard.FormCard {
            FormCard.FormTextDelegate {
                id: daemonRow
                text: i18n("Daemon")
                description: kcm.connected ? i18n("Connected") : i18n("Offline (%1)", kcm.socketPath)
                icon.name: kcm.connected ? "network-connect" : "network-disconnect"
                icon.color: kcm.connected
                    ? Kirigami.Theme.positiveTextColor
                    : Kirigami.Theme.negativeTextColor
            }

            FormCard.FormDelegateSeparator { above: daemonRow; below: irRow }

            FormCard.FormTextDelegate {
                id: irRow
                text: i18n("IR camera")
                description: kcm.irPath.length > 0 ? kcm.irPath : i18n("Not detected")
                icon.name: "camera-web"
            }

            FormCard.FormDelegateSeparator { above: irRow; below: rgbRow }

            FormCard.FormTextDelegate {
                id: rgbRow
                text: i18n("RGB camera")
                description: kcm.rgbPath.length > 0 ? kcm.rgbPath : i18n("Not detected")
                icon.name: "camera-video"
            }

            FormCard.FormDelegateSeparator { above: rgbRow; below: modelRow }

            FormCard.FormTextDelegate {
                id: modelRow
                text: i18n("Model")
                description: kcm.modelName.length > 0 ? kcm.modelName : i18n("Unavailable")
                icon.name: "cpu"
            }
        }

        Item {
            Layout.preferredHeight: Kirigami.Units.largeSpacing * 2
        }
    }

    Kirigami.PromptDialog {
        id: deleteDialog
        title: i18n("Delete Face Templates?")
        subtitle: i18n("Removes all enrolled templates for %1.", kcm.currentUser)
        standardButtons: Kirigami.Dialog.Ok | Kirigami.Dialog.Cancel
        onAccepted: kcm.deleteTemplates()
    }
}
