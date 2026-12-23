import QtQuick
import QtQuick.Controls as QQC2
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
            return Kirigami.MessageType.Error;
        default:
            return Kirigami.MessageType.Information;
        }
    }

    ColumnLayout {
        width: root.flickable.width
        spacing: 0

        /* Offline daemon banner */
        Kirigami.InlineMessage {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 30
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Kirigami.Units.largeSpacing
            Layout.leftMargin: Kirigami.Units.largeSpacing
            Layout.rightMargin: Kirigami.Units.largeSpacing
            visible: !kcm.connected
            type: Kirigami.MessageType.Warning
            text: kcm.lastMessage.length > 0
                ? i18n("<b>fastfaced is offline.</b> %1 Start the daemon with <code>sudo systemctl start fastfaced</code> or inspect logs with <code>journalctl -u fastfaced</code>.", kcm.lastMessage)
                : i18n("<b>fastfaced is offline.</b> Cannot connect to <code>%1</code>. Start the daemon with <code>sudo systemctl start fastfaced</code> or inspect logs with <code>journalctl -u fastfaced</code>.", kcm.socketPath)
            actions: [
                Kirigami.Action {
                    icon.name: "view-refresh"
                    text: i18n("Retry")
                    enabled: !kcm.busy
                    onTriggered: kcm.refreshStatus()
                }
            ]
        }

        /* Section 1: Hardware & Daemon Status */
        FormCard.FormHeader {
            title: i18n("Hardware & Daemon Status")
        }

        FormCard.FormCard {
            FormCard.FormTextDelegate {
                id: daemonRow
                text: i18n("Daemon Status")
                description: kcm.connected
                    ? i18n("Connected (%1)", kcm.socketPath)
                    : i18n("Offline (%1)", kcm.socketPath)
                icon.name: kcm.connected ? "network-connect" : "network-disconnect"
                icon.color: kcm.connected
                    ? Kirigami.Theme.positiveTextColor
                    : Kirigami.Theme.negativeTextColor
                trailing: QQC2.ToolButton {
                    icon.name: "view-refresh"
                    enabled: !kcm.busy
                    QQC2.ToolTip.visible: hovered
                    QQC2.ToolTip.text: i18n("Refresh daemon status")
                    onClicked: kcm.refreshStatus()
                }
            }

            FormCard.FormDelegateSeparator { above: daemonRow; below: irRow }

            FormCard.FormTextDelegate {
                id: irRow
                text: i18n("IR Camera")
                description: kcm.irPath.length > 0
                    ? kcm.irPath
                    : i18n("Not reported")
                icon.name: "camera-web"
            }

            FormCard.FormDelegateSeparator { above: irRow; below: rgbRow }

            FormCard.FormTextDelegate {
                id: rgbRow
                text: i18n("RGB Camera")
                description: kcm.rgbPath.length > 0
                    ? kcm.rgbPath
                    : i18n("Not reported")
                icon.name: "camera-video"
            }

            FormCard.FormDelegateSeparator { above: rgbRow; below: modelRow }

            FormCard.FormTextDelegate {
                id: modelRow
                text: i18n("Recognition Model")
                description: kcm.modelName.length > 0
                    ? kcm.modelName
                    : i18n("Unavailable")
                icon.name: "cpu"
            }
        }

        /* Section 2: Enrolled Face */
        FormCard.FormHeader {
            title: i18n("Enrolled Face")
        }

        FormCard.FormCard {
            FormCard.FormTextDelegate {
                id: templateRow
                text: i18n("Templates for %1", kcm.currentUser)
                description: kcm.connected
                    ? i18n("IR templates: %1  •  RGB templates: %2", kcm.enrolledIr, kcm.enrolledRgb)
                    : i18n("Connect to fastfaced to view enrolled templates.")
                icon.name: (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
                    ? "user-identity"
                    : "dialog-warning"
            }

            FormCard.FormDelegateSeparator {
                above: templateRow
                below: resultBannerDelegate
                visible: kcm.lastMessage.length > 0 && kcm.connected
            }

            FormCard.AbstractFormDelegate {
                id: resultBannerDelegate
                visible: kcm.lastMessage.length > 0 && kcm.connected
                focusPolicy: Qt.NoFocus
                background: null

                contentItem: Kirigami.InlineMessage {
                    visible: true
                    type: root.resultMessageType(kcm.lastStatus)
                    text: {
                        if (!kcm.hasResult) {
                            return kcm.lastMessage;
                        }
                        const extras = [];
                        if (kcm.lastBlinkSeen) {
                            extras.push(i18n("blink confirmed"));
                        }
                        if (kcm.lastUsedIrOnly) {
                            extras.push(i18n("dark IR-only"));
                        }
                        const suffix = extras.length > 0 ? " (" + extras.join(", ") + ")" : "";
                        return i18n("%1 — %2 ms • similarity %3 • liveness %4%5",
                            kcm.lastMessage,
                            kcm.lastLatencyMs,
                            kcm.lastIdentityScore.toFixed(3),
                            kcm.lastLiveScore.toFixed(3),
                            suffix);
                    }
                }
            }

            FormCard.FormDelegateSeparator {
                above: (kcm.lastMessage.length > 0 && kcm.connected) ? resultBannerDelegate : templateRow
                below: actionsRow
            }

            FormCard.AbstractFormDelegate {
                id: actionsRow
                focusPolicy: Qt.NoFocus
                background: null

                contentItem: RowLayout {
                    spacing: Kirigami.Units.smallSpacing

                    QQC2.Button {
                        text: i18n("Enroll")
                        icon.name: "list-add-user"
                        enabled: kcm.connected && !kcm.busy
                        onClicked: kcm.enroll()
                    }

                    QQC2.Button {
                        text: i18n("Test Verify")
                        icon.name: "checkmark"
                        enabled: kcm.connected && !kcm.busy && (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
                        onClicked: kcm.testVerify()
                    }

                    QQC2.Button {
                        text: i18n("Delete")
                        icon.name: "edit-delete"
                        enabled: kcm.connected && !kcm.busy && (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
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
                        text: i18n("Cancel")
                        icon.name: "process-stop"
                        visible: kcm.busy
                        onClicked: kcm.cancelOperation()
                    }
                }
            }
        }

        /* Section 3: One-Click Face Setup (Enroll + 360° Calibration) */
        FormCard.FormHeader {
            title: i18n("One-Click Face Setup")
        }

        FormCard.FormCard {
            FormCard.AbstractFormDelegate {
                id: calHudDelegate
                focusPolicy: Qt.NoFocus
                background: null
                visible: kcm.calibrating

                contentItem: ColumnLayout {
                    spacing: Kirigami.Units.smallSpacing

                    Rectangle {
                        Layout.alignment: Qt.AlignHCenter
                        width: 280
                        height: 210
                        radius: 12
                        color: "#11161d"
                        border.color: Kirigami.Theme.highlightColor
                        border.width: 1

                        Canvas {
                            id: hudCanvas
                            anchors.fill: parent
                            onPaint: {
                                const ctx = getContext("2d");
                                ctx.clearRect(0, 0, width, height);
                                const cx = width / 2;
                                const cy = height / 2;
                                const rx = 64;
                                const ry = 80;

                                /* Face guide oval */
                                ctx.strokeStyle = "rgba(255,255,255,0.45)";
                                ctx.lineWidth = 2;
                                ctx.beginPath();
                                ctx.ellipse(cx - rx, cy - ry, rx * 2, ry * 2);
                                ctx.stroke();

                                /* Progress ring */
                                ctx.strokeStyle = "#3daee9";
                                ctx.lineWidth = 4;
                                ctx.beginPath();
                                ctx.arc(cx, cy, 88, -Math.PI / 2,
                                        -Math.PI / 2 + Math.PI * 2 * Math.min(1, Math.max(0, kcm.calibrationProgress)));
                                ctx.stroke();

                                /* Directional target dot (0=center,1=up,2=right,3=down,4=left,5=far/near zoom ring) */
                                let tx = cx, ty = cy;
                                if (kcm.calibrationPhase === 1) ty = cy - 68;
                                else if (kcm.calibrationPhase === 2) tx = cx + 68;
                                else if (kcm.calibrationPhase === 3) ty = cy + 68;
                                else if (kcm.calibrationPhase === 4) tx = cx - 68;

                                if (kcm.calibrationPhase === 5) {
                                    ctx.strokeStyle = "#27ae60";
                                    ctx.lineWidth = 3;
                                    ctx.setLineDash([6, 4]);
                                    ctx.beginPath();
                                    ctx.arc(cx, cy, 42, 0, Math.PI * 2);
                                    ctx.stroke();
                                    ctx.beginPath();
                                    ctx.arc(cx, cy, 78, 0, Math.PI * 2);
                                    ctx.stroke();
                                    ctx.setLineDash([]);
                                } else {
                                    ctx.fillStyle = "#27ae60";
                                    ctx.beginPath();
                                    ctx.arc(tx, ty, 9, 0, Math.PI * 2);
                                    ctx.fill();
                                }
                            }
                            Connections {
                                target: kcm
                                function onCalibrationChanged() { hudCanvas.requestPaint(); }
                            }
                        }
                    }

                    QQC2.Label {
                        Layout.fillWidth: true
                        horizontalAlignment: Text.AlignHCenter
                        font.bold: true
                        text: kcm.calibrationHint.length > 0 ? kcm.calibrationHint : i18n("Follow the green marker...")
                    }

                    QQC2.ProgressBar {
                        Layout.fillWidth: true
                        from: 0
                        to: 1
                        value: kcm.calibrationProgress
                    }
                }
            }

            FormCard.FormDelegateSeparator { above: calHudDelegate; below: devVideoSwitch; visible: kcm.calibrating }

            FormCard.FormSwitchDelegate {
                id: devVideoSwitch
                text: i18n("Record calibration video (dev)")
                description: i18n("Save aligned IR + RGB pairs to data/calibration/ for custom model training.")
                checked: kcm.saveDevVideo
                enabled: !kcm.calibrating
                onToggled: kcm.saveDevVideo = checked
            }

            FormCard.FormDelegateSeparator { above: devVideoSwitch; below: calBtnRow }

            FormCard.AbstractFormDelegate {
                id: calBtnRow
                focusPolicy: Qt.NoFocus
                background: null

                contentItem: RowLayout {
                    QQC2.Button {
                        text: kcm.calibrating ? i18n("Stop Setup") : i18n("Set Up Face Authentication")
                        icon.name: kcm.calibrating ? "process-stop" : "camera-web"
                        highlighted: !kcm.calibrating
                        enabled: !kcm.busy
                        onClicked: kcm.calibrating ? kcm.stopCalibration() : kcm.startCalibration()
                    }
                    Item { Layout.fillWidth: true }
                }
            }

            FormCard.FormDelegateSeparator { above: calBtnRow; below: pamSwitch }

            FormCard.FormSwitchDelegate {
                id: pamSwitch
                text: i18n("Enable for Login, Lock Screen & sudo")
                description: i18n("Wires pam_fastface.so into sudo, polkit, KDE lock screen, and plasmalogin with password fallback.")
                checked: kcm.pamEnabled
                enabled: !kcm.calibrating
                onToggled: {
                    kcm.setPamEnabled(checked);
                    checked = Qt.binding(() => kcm.pamEnabled);
                }
            }

            FormCard.FormDelegateSeparator { above: pamSwitch; below: factorsHeader }

            /* Steps sudo and admin prompts require. Every ticked step is required, in any
             * order. Edited locally, applied with one polkit prompt. */
            FormCard.FormTextDelegate {
                id: factorsHeader
                text: i18n("sudo and admin prompts require")
                description: i18n("All ticked steps are needed, in any order. Face, fingerprint and raised hand are checked by the system from hardware. Enter only shows you're there: other software running as you could fake it.")
            }

            QtObject {
                id: factorsDraft
                property bool face: true
                property bool finger: false
                property bool hand: false
                property bool enter: true
                function load() {
                    const f = (kcm.factors || "face,enter").split(",");
                    face = f.indexOf("face") >= 0;
                    finger = f.indexOf("finger") >= 0;
                    hand = f.indexOf("hand") >= 0;
                    enter = f.indexOf("enter") >= 0;
                }
                readonly property string value: {
                    const out = [];
                    if (face || hand) out.push("face");
                    if (finger) out.push("finger");
                    if (hand) out.push("hand");
                    if (enter) out.push("enter");
                    return out.join(",");
                }
                readonly property bool valid: face || finger || hand
                Component.onCompleted: load()
            }
            Connections {
                target: kcm
                function onPamChanged() { factorsDraft.load() }
            }

            FormCard.FormCheckDelegate {
                text: i18n("Face")
                checked: factorsDraft.face || factorsDraft.hand
                enabled: kcm.pamEnabled && !kcm.calibrating && !factorsDraft.hand
                onToggled: factorsDraft.face = checked
            }
            FormCard.FormCheckDelegate {
                text: i18n("Fingerprint")
                checked: factorsDraft.finger
                enabled: kcm.pamEnabled && !kcm.calibrating
                onToggled: factorsDraft.finger = checked
            }
            FormCard.FormCheckDelegate {
                text: i18n("Raised hand")
                description: i18n("Beside your face; needs Face")
                checked: factorsDraft.hand
                enabled: kcm.pamEnabled && !kcm.calibrating
                onToggled: factorsDraft.hand = checked
            }
            FormCard.FormCheckDelegate {
                text: i18n("Enter key")
                checked: factorsDraft.enter
                enabled: kcm.pamEnabled && !kcm.calibrating
                onToggled: factorsDraft.enter = checked
            }
            FormCard.FormButtonDelegate {
                text: factorsDraft.valid ? i18n("Apply") : i18n("Tick Face or Fingerprint")
                enabled: kcm.pamEnabled && !kcm.calibrating && factorsDraft.valid &&
                         factorsDraft.value !== kcm.factors
                onClicked: kcm.setFactors(factorsDraft.value)
            }
        }

        /* Section 4: Authentication Options */
        FormCard.FormHeader {
            title: i18n("Authentication Options")
        }

        FormCard.FormCard {
            FormCard.FormSwitchDelegate {
                id: darkIrSwitch
                text: i18n("Dark IR-Only Fallback")
                description: i18n("Fall back to IR-only recognition and temporal liveness when ambient light is too low for RGB.")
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
                text: i18n("Automatic SSH / Remote Session Bypass")
                description: i18n("Skip face authentication automatically when invoked from SSH or non-local sessions.")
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
                text: i18n("Lock Session on Spoof (Alpha · Untested)")
                description: i18n("Locks to password screen via loginctl after sustained high-confidence spoof cues (screen/parallax mismatch). Off by default; not yet live-tested on prints or 3D masks.")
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
                text: i18n("Lock Session on Unrecognised Face (Experimental)")
                description: i18n("Locks to password screen after 2 failed attempts with sustained unknown face (< 0.25 similarity). Dead-zone protects bad lighting days; password login always works.")
                checked: kcm.lockOnImpostor
                enabled: kcm.connected && !kcm.busy
                onToggled: {
                    kcm.setOption(kcm.flagLockOnImpostor, checked);
                    checked = Qt.binding(() => kcm.lockOnImpostor);
                }
            }
        }

        Item {
            Layout.preferredHeight: Kirigami.Units.largeSpacing * 2
        }
    }

    Kirigami.PromptDialog {
        id: deleteDialog
        title: i18n("Delete Face Templates?")
        subtitle: i18n("This removes all enrolled IR and RGB face templates for %1 from fastfaced. You will need to enroll again to use face authentication.", kcm.currentUser)
        standardButtons: Kirigami.Dialog.Ok | Kirigami.Dialog.Cancel
        onAccepted: kcm.deleteTemplates()
    }
}
