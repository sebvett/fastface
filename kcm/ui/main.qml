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

    /* Steps for sudo and admin prompts on top of the face, which is always required. */
    readonly property var steps: (kcm.factors || "face,hand").split(",")

    readonly property bool idle: !kcm.calibrating && !kcm.pamBusy && !kcm.setupChoice

    property bool advancedOpen: false

    /* Picked in the last step of a first face setup, not saved yet. */
    property string setupFactors: kcm.factors

    function hasStep(name) {
        return steps.indexOf(name) >= 0;
    }

    function toggleStep(name) {
        const next = steps.filter(s => s !== name && s !== "face");
        if (!hasStep(name)) {
            next.push(name);
        }
        kcm.setFactors(["face"].concat(next).join(","));
    }

    component OptionIcon: Kirigami.Icon {
        isMask: true
        implicitWidth: Kirigami.Units.iconSizes.smallMedium
        implicitHeight: Kirigami.Units.iconSizes.smallMedium
    }

    /* The switch follows `on`, the configured state, so a dismissed password prompt leaves
     * it where it was. Not a FormSwitchDelegate: its knob sticks on such toggles. */
    component SwitchRow: FormCard.FormTextDelegate {
        id: switchRow
        required property bool on
        property alias iconSource: rowIcon.source
        signal switched()
        leading: OptionIcon { id: rowIcon }
        leadingPadding: Kirigami.Units.largeSpacing
        onClicked: switched()
        trailing: QQC2.Switch {
            checked: switchRow.on
            enabled: switchRow.enabled
            onClicked: {
                checked = Qt.binding(() => switchRow.on);
                switchRow.switched();
            }
        }
    }

    component AdvancedRow: SwitchRow {
        required property int flag
        visible: root.advancedOpen
        on: (kcm.activeFlags & flag) !== 0
        enabled: kcm.connected && !kcm.busy && root.idle
        onSwitched: kcm.setOption(flag, !on)
    }

    component SecondsRow: FormCard.AbstractFormDelegate {
        id: secondsRow
        required property int index   /* into kcm.awayTimes */
        property int from: 1
        property string description
        focusPolicy: Qt.NoFocus
        background: null
        visible: kcm.lockWhenAway
        contentItem: RowLayout {
            spacing: Kirigami.Units.smallSpacing
            ColumnLayout {
                Layout.fillWidth: true
                /* Under the text of the switch these belong to. */
                Layout.leftMargin: Kirigami.Units.iconSizes.smallMedium + Kirigami.Units.largeSpacing
                spacing: 0
                QQC2.Label {
                    Layout.fillWidth: true
                    text: secondsRow.text
                    wrapMode: Text.WordWrap
                    Accessible.ignored: true
                }
                QQC2.Label {
                    Layout.fillWidth: true
                    text: secondsRow.description
                    visible: text.length > 0
                    color: Kirigami.Theme.disabledTextColor
                    font: Kirigami.Theme.smallFont
                    wrapMode: Text.WordWrap
                }
            }
            QQC2.SpinBox {
                editable: true
                wheelEnabled: false /* scrolling the page must not change it */
                from: secondsRow.from
                to: 3600
                value: kcm.awayTimes[secondsRow.index]
                Accessible.name: secondsRow.text
                onValueModified: {
                    const typed = value;
                    value = Qt.binding(() => kcm.awayTimes[secondsRow.index]);
                    kcm.setAwayTime(secondsRow.index, typed);
                }
            }
            QQC2.Label {
                text: i18n("seconds")
            }
        }
    }

    /* Not a FormRadioDelegate: it puts the description under the button, not the text. */
    component ChoiceRow: FormCard.FormTextDelegate {
        id: choiceRow
        required property string value
        visible: kcm.setupChoice
        enabled: !kcm.pamBusy
        Accessible.role: Accessible.RadioButton
        Accessible.checkable: true
        Accessible.checked: root.setupFactors === value
        leading: QQC2.RadioButton {
            checked: root.setupFactors === choiceRow.value
            focusPolicy: Qt.NoFocus
            Accessible.ignored: true
            onClicked: {
                checked = Qt.binding(() => root.setupFactors === choiceRow.value);
                choiceRow.clicked();
            }
        }
        leadingPadding: Kirigami.Units.largeSpacing
        onClicked: root.setupFactors = value
    }

    component StepDelegate: SwitchRow {
        required property string step
        on: root.hasStep(step)
        enabled: kcm.sudoEnabled && root.idle
        onSwitched: root.toggleStep(step)
    }

    Connections {
        target: kcm
        function onSetupChoiceChanged() { root.setupFactors = kcm.factors; }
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
            /* "Ready to use" waits for the last step of setup; errors do not. */
            visible: kcm.connected && kcm.lastMessage.length > 0 && !(kcm.setupChoice && kcm.lastStatus === 0)
            type: root.resultMessageType(kcm.lastStatus)
            text: root.formattedStatusMessage()
        }

        /* Face enrollment and calibration */
        FormCard.FormHeader {
            title: i18n("Your Face")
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

            /* First setup only: how much sudo and admin prompts should ask for. */
            FormCard.FormDelegateSeparator { above: templateRow; below: choiceTitle; visible: kcm.setupChoice }

            FormCard.FormTextDelegate {
                id: choiceTitle
                visible: kcm.setupChoice
                textItem.font.bold: true
                text: i18n("Approve sudo and admin prompts with")
                description: kcm.sudoEnabled ? "" : i18n("Applies once you turn them on below")
            }

            ChoiceRow {
                value: "face"
                text: i18n("Face only")
                description: i18n("Approves any prompt while you look at the screen")
            }

            ChoiceRow {
                value: "face,hand"
                text: i18n("Face and raised hand (recommended)")
                description: i18n("Requires an open hand beside your face, which programs can't fake")
            }

            ChoiceRow {
                id: strictChoice
                value: "face,hand,turn"
                text: i18n("Face, raised hand and head turn")
                description: i18n("Adds a head turn against flat photos (untested on real prints or masks)")
            }

            FormCard.FormDelegateSeparator {
                above: kcm.calibrating ? calGuideDelegate : kcm.setupChoice ? strictChoice : templateRow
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
                        enabled: kcm.connected && !kcm.busy && !kcm.calibrating && !kcm.setupChoice && (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
                        onClicked: kcm.testVerify()
                    }

                    QQC2.Button {
                        text: i18n("Delete")
                        icon.name: "edit-delete"
                        enabled: kcm.connected && !kcm.busy && !kcm.calibrating && !kcm.setupChoice && (kcm.enrolledIr > 0 || kcm.enrolledRgb > 0)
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
                        readonly property bool changed: root.setupFactors !== kcm.factors
                        visible: kcm.setupChoice
                        highlighted: true
                        text: changed ? i18n("Apply") : i18n("Done")
                        icon.name: changed ? "dialog-password" : "dialog-ok"
                        enabled: !kcm.busy && !kcm.pamBusy
                        onClicked: kcm.finishSetupChoice(root.setupFactors)
                    }

                    QQC2.Button {
                        visible: !kcm.setupChoice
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
                enabled: root.idle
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
                enabled: root.idle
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
                enabled: root.idle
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
        }

        /* Extra steps for sudo and admin prompts */
        FormCard.FormHeader {
            id: stepsHeader
            title: i18n("Supplementary Authentication")
        }

        QQC2.Label {
            Layout.fillWidth: true
            Layout.maximumWidth: Kirigami.Units.gridUnit * 30
            Layout.alignment: Qt.AlignHCenter
            Layout.bottomMargin: Kirigami.Units.smallSpacing
            /* Lines up with the section title, whose inset depends on the page width. */
            leftPadding: stepsHeader.leftPadding
            rightPadding: stepsHeader.rightPadding
            text: i18n("Required in addition to your face, for sudo and admin prompts only")
            color: Kirigami.Theme.disabledTextColor
            wrapMode: Text.WordWrap
        }

        FormCard.FormCard {
            StepDelegate {
                id: handStep
                step: "hand"
                iconSource: Qt.resolvedUrl("icons/hand.svg")
                text: i18n("Raised hand")
                description: i18n("Hold an open hand beside your face")
            }

            FormCard.FormDelegateSeparator { above: handStep; below: turnStep }

            StepDelegate {
                id: turnStep
                step: "turn"
                iconSource: Qt.resolvedUrl("icons/turn.svg")
                text: i18n("Head turn")
                description: i18n("Resists flat photos (untested on real prints or masks)")
            }

            Kirigami.InlineMessage {
                Layout.fillWidth: true
                Layout.leftMargin: Kirigami.Units.largeSpacing
                Layout.rightMargin: Kirigami.Units.largeSpacing
                Layout.topMargin: Kirigami.Units.smallSpacing
                Layout.bottomMargin: Kirigami.Units.largeSpacing
                visible: kcm.sudoEnabled && root.hasStep("turn") && !root.hasStep("hand")
                         && !root.hasStep("finger") && !root.hasStep("enter")
                type: Kirigami.MessageType.Information
                text: i18n("Turning your head also approves the prompt. To confirm separately, add another step.")
            }

            FormCard.FormDelegateSeparator { above: turnStep; below: fingerStep }

            StepDelegate {
                id: fingerStep
                step: "finger"
                iconSource: "fingerprint"
                text: i18n("Fingerprint")
            }

            FormCard.FormDelegateSeparator { above: fingerStep; below: enterStep }

            StepDelegate {
                id: enterStep
                step: "enter"
                iconSource: "key-enter"
                text: i18n("Enter key")
                description: i18n("Other programs can fake this key press")
            }

            Kirigami.InlineMessage {
                Layout.fillWidth: true
                Layout.leftMargin: Kirigami.Units.largeSpacing
                Layout.rightMargin: Kirigami.Units.largeSpacing
                Layout.topMargin: Kirigami.Units.smallSpacing
                Layout.bottomMargin: Kirigami.Units.largeSpacing
                visible: kcm.sudoEnabled && root.steps.every(s => s === "face")
                type: Kirigami.MessageType.Warning
                text: i18n("A glance at the camera could approve a prompt by accident. Turn on at least one step.")
            }
        }

        /* Daemon options */
        FormCard.FormHeader {
            title: i18n("Face Detection Options")
        }

        FormCard.FormCard {
            SwitchRow {
                id: darkIrSwitch
                iconSource: Qt.resolvedUrl("icons/dark.svg")
                text: i18n("Dark IR fallback")
                description: i18n("Uses only the IR camera when it is too dark for color")
                on: kcm.allowDarkIr
                enabled: kcm.connected && !kcm.busy && root.idle
                onSwitched: kcm.setOption(kcm.flagAllowDarkIr, !on)
            }

            FormCard.FormDelegateSeparator { above: darkIrSwitch; below: sshBypassSwitch }

            SwitchRow {
                id: sshBypassSwitch
                iconSource: Qt.resolvedUrl("icons/ssh.svg")
                text: i18n("Skip on SSH")
                description: i18n("Remote sessions go straight to the password")
                on: kcm.sshBypass
                enabled: kcm.connected && !kcm.busy
                onSwitched: kcm.setOption(kcm.flagSshBypass, !on)
            }

            FormCard.FormDelegateSeparator { above: sshBypassSwitch; below: lockSpoofSwitch }

            SwitchRow {
                id: lockSpoofSwitch
                iconSource: Qt.resolvedUrl("icons/photolock.svg")
                text: i18n("Lock on spoof")
                description: i18n("Locks the screen on a suspected fake (untested on real ones)")
                on: kcm.lockOnSpoof
                enabled: kcm.connected && !kcm.busy && root.idle
                onSwitched: kcm.setOption(kcm.flagLockOnSpoof, !on)
            }

            FormCard.FormDelegateSeparator { above: lockSpoofSwitch; below: lockImpostorSwitch }

            SwitchRow {
                id: lockImpostorSwitch
                iconSource: Qt.resolvedUrl("icons/unknownlock.svg")
                text: i18n("Lock on unknown face")
                description: i18n("Locks the screen after repeated mismatches (experimental)")
                on: kcm.lockOnImpostor
                enabled: kcm.connected && !kcm.busy && root.idle
                onSwitched: kcm.setOption(kcm.flagLockOnImpostor, !on)
            }
        }

        FormCard.FormHeader {
            title: i18n("Presence Monitoring")
        }

        FormCard.FormCard {
            SwitchRow {
                id: lockAwaySwitch
                iconSource: Qt.resolvedUrl("icons/awaylock.svg")
                text: i18n("Lock when away")
                description: i18n("Regularly checks for your face (the camera light comes on) and locks if you're away or someone else is there (experimental)")
                on: kcm.lockWhenAway
                enabled: on || (kcm.connected && kcm.enrolledIr > 0)
                onSwitched: kcm.setLockWhenAway(!on)
            }

            FormCard.FormDelegateSeparator { above: lockAwaySwitch; below: checkRow; visible: kcm.lockWhenAway }

            SecondsRow {
                id: checkRow
                index: 0
                from: 5
                text: i18n("Check interval")
            }

            FormCard.FormDelegateSeparator { above: checkRow; below: nobodyRow; visible: kcm.lockWhenAway }

            SecondsRow {
                id: nobodyRow
                index: 1
                text: i18n("Recheck delay when nobody is seen")
                description: i18n("Locks after 3 missed checks, or immediately if someone else is seen")
            }
        }

        /* For cameras that do not get on with them. */
        FormCard.FormCard {
            Layout.topMargin: Kirigami.Units.largeSpacing * 2

            FormCard.FormTextDelegate {
                id: advancedRow
                text: i18n("Advanced camera options")
                description: i18n("IR flash, early start and USB sleep. Change these if your camera has problems.")
                onClicked: root.advancedOpen = !root.advancedOpen
                Accessible.role: Accessible.Button
                Accessible.description: root.advancedOpen ? i18n("Expanded") : i18n("Collapsed")
                trailing: Kirigami.Icon {
                    source: root.advancedOpen ? "arrow-up" : "arrow-down"
                    implicitWidth: Kirigami.Units.iconSizes.small
                    implicitHeight: Kirigami.Units.iconSizes.small
                }
            }

            FormCard.FormDelegateSeparator { above: advancedRow; below: flashSwitch; visible: root.advancedOpen }

            AdvancedRow {
                id: flashSwitch
                flag: kcm.flagFlash
                iconSource: Qt.resolvedUrl("icons/flash.svg")
                text: i18n("IR flash")
                description: i18n("Lights every other IR picture to tell a real face from a screen. Unlocks faster when off, but without this check.")
            }

            FormCard.FormDelegateSeparator { above: flashSwitch; below: earlySwitch; visible: root.advancedOpen }

            AdvancedRow {
                id: earlySwitch
                flag: kcm.flagStartEarly
                iconSource: "chronometer"
                text: i18n("Start camera early")
                description: i18n("While locked, starts it when the screen wakes, the lid opens or the mouse moves, before the lock screen asks.")
            }

            FormCard.FormDelegateSeparator { above: earlySwitch; below: awakeSwitch; visible: root.advancedOpen }

            AdvancedRow {
                id: awakeSwitch
                flag: kcm.flagKeepAwake
                iconSource: "battery-full-charging"
                text: i18n("Keep camera awake on mains power")
                description: i18n("Stops the USB camera from sleeping when on mains power, so it starts about 0.1 s faster. No pictures are taken.")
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
        /* System Settings has no applicationWindow(), so it would centre on the scrolled page. */
        parent: root.QQC2.Overlay.overlay
        title: i18n("Delete Face Templates?")
        subtitle: i18n("Removes all enrolled templates for %1.", kcm.currentUser)
        standardButtons: Kirigami.Dialog.Ok | Kirigami.Dialog.Cancel
        onAccepted: kcm.deleteTemplates()
    }
}
