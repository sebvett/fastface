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

        /* Section 3: Authentication Options */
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

            FormCard.FormDelegateSeparator { above: darkIrSwitch; below: raceFprintdSwitch }

            FormCard.FormSwitchDelegate {
                id: raceFprintdSwitch
                text: i18n("Parallel Fingerprint Racing (fprintd)")
                description: i18n("Allow fingerprint authentication to race concurrently with face recognition so whichever succeeds first unlocks.")
                checked: kcm.raceFprintd
                enabled: kcm.connected && !kcm.busy
                onToggled: {
                    kcm.setOption(kcm.flagRaceFprintd, checked);
                    checked = Qt.binding(() => kcm.raceFprintd);
                }
            }

            FormCard.FormDelegateSeparator { above: raceFprintdSwitch; below: sshBypassSwitch }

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
