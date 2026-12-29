import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import org.mauikit.controls as Maui
import org.mauikit.filebrowsing as FB
import org.mauikit.share.direct as Direct

Maui.InfoDialog {
    id: view

    required property var registry
    required property var openFolder
    property bool localOnly: false
    property Component localNetworkNotice
    property Component internetNetworkNotice
    property var listener: null
    onSessionChanged: listener = null
    onUseInvitationChanged: listener = null
    property bool receiving: false
    property var session: null
    readonly property string phase: session ? session.state : "idle"

    readonly property bool internet: !localOnly && internetAction.checked
    readonly property bool useInvitation: internet && !manual.checked
    onInternetChanged: {
        listener = null
        manual.checked = false
        view.alert("", 0)
        if (internet && senderPanel.activeCode)
            session.checkInternet()
    }

    property string returnLink: ""
    readonly property bool exchanging: phase === "return_wait" || phase === "connecting"

    readonly property Connections returnEvents: Connections {
        target: view.session
        function onInternetListener(port, protocol, family, seconds) {
            if (!view.internet || !view.visible || seconds <= 0
                    || (protocol === "tcp" && !view.receiving && !view.useInvitation))
                return
            if (view.listener && view.listener.port === port && view.listener.protocol === protocol
                    && view.listener.family === family)
                return
            view.listener = null
            view.listener = { port, protocol, family, seconds }
        }
        function onReturnReady(invitation) {
            view.returnLink = invitation
            view.alert("", 0)
        }
        function onReturnFailed() {
            view.alert(qsTr("Check the invitation and pairing code."), 2)
        }
    }

    function resetSession() {
        returnLink = ""
        returnInput.clear()
        replyInput.clear()
        stunServer.clear()
        useStun.checked = false
        if (session) {
            session.cancel()
            session.destroy()
            session = null
        }
        manual.checked = false
        view.alert("", 0)
        localAction.checked = true
        invitationInput.clear()
        pairing.clear()
        endpoint.clear()
        destination.folder = ""
    }

    function send(request) {
        resetSession()
        receiving = false
        session = sender.createObject(view, { files: request.files, targetApp: request.targetApp })
        open()
        session.start()
    }

    function receive() {
        resetSession()
        receiving = true
        open()
    }

    readonly property Component sender: Component {
        Direct.SendSession {
            requireConfirmation: true
            id: sending
            pairingTimeout: 300
            property bool preparing: false
            property string invitationStatus: "checking"
            onStateChanged: {
                if (state === "waiting" && view.internet)
                    checkInternet()
            }
            onInternetChecked: available => invitationStatus = available ? "available" : "unavailable"
            onInvitationReady: invitation => {
                preparing = false
                if (view.session !== sending || state !== "waiting" || !view.opened)
                    return
                if (invitation && view.internet)
                    Maui.Handy.copyToClipboard({"text": invitation}, false)
                invitationStatus = invitation ? "copied" : "unavailable"
            }
            localOnly: view.localOnly
            onFinished: view.registry.completed()
            onFailed: reason => view.registry.failed(reason)
        }
    }

    function networkError(reason) {
        switch (reason) {
        case "listen_failed": return qsTr("No Fling port is available. Close another transfer and try again.")
        case "discovery_unavailable": return qsTr("Discovery is unavailable. Enter the address and port manually.")
        case "discovery_timeout": return qsTr("Sender not found. Check the code or enter the address and port.")
        case "connection_refused": return qsTr("Connection refused. Check the address and port.")
        case "connection_timeout": return qsTr("Connection timed out. Check the network and firewall.")
        default: return ""
        }
    }

    readonly property Component receiver: Component {
        Direct.ReceiveSession {
            id: attempt
            property bool returning: false
            localOnly: view.localOnly
            onFailed: reason => {
                if (view.session !== attempt)
                    return
                const message = view.networkError(reason)
                if (message) {
                    view.returnLink = ""
                    view.session = null
                    attempt.destroy()
                    if (!view.internet)
                        manual.checked = true
                    view.alert(message, 2)
                    return
                }
                if (reason === "return_failed" || (reason === "lan_failed" && view.returnLink)) {
                    view.returnLink = ""
                    view.session = null
                    attempt.destroy()
                    view.alert(qsTr("Could not establish a return connection. Check the network and try again."), 2)
                    return
                }
                const invalid = reason === "invalid_lan_request"
                const unavailable = reason === "lan_failed"
                if (!invalid && !unavailable)
                    return
                view.session = null
                attempt.destroy()
                if (unavailable && view.useInvitation) {
                    view.alert(qsTr("Could not connect directly. A firewall or carrier NAT may be blocking the connection."), 2)
                    return
                }
                if (unavailable)
                    manual.checked = true
                view.alert(qsTr("Could not connect. Check the pairing code and connection details, then try again."), 2)
            }
        }
    }

    title: receiving ? qsTr("Receive with Fling") : qsTr("Send with Fling")
    modal: true
    closePolicy: Popup.CloseOnEscape
    readonly property bool terminal: ["finished", "rejected", "cancelled", "failed"].includes(phase)
    readonly property Component openFolderAction: Component {
        Action {
            required property url folder
            text: qsTr("Open Folder")
            onTriggered: view.openFolder(folder)
        }
    }

    onTerminalChanged: {
        if (!terminal)
            return

        // A recoverable connection failure detaches its session in onFailed.
        const attempt = session
        Qt.callLater(() => {
            if (!view.visible || !attempt || view.session !== attempt || !view.terminal)
                return
            const host = view.contentItem.Window.window
            if (!host || typeof host.notify !== "function")
                return

            const actions = []
            if (view.receiving && view.phase === "finished" && destination.folder.toString().length)
                actions.push(view.openFolderAction.createObject(null, { folder: destination.folder }))

            host.notify(view.template.iconSource, view.title, view.message, actions)
            view.close()
        })
    }

    padding: 0
    spacing: Maui.Style.space.small
    width: parent ? Math.min(implicitWidth, parent.width - leftMargin - rightMargin) : implicitWidth
    height: parent ? Math.min(implicitHeight, parent.height - topMargin - bottomMargin) : implicitHeight

    Binding {
        target: view.contentItem
        property: "rightPadding"
        value: Maui.Style.contentMargins + view.contentItem.effectiveScrollBarWidth
    }

    Binding {
        target: view.footer
        property: "padding"
        value: Maui.Style.contentMargins
    }

    standardButtons: phase === "confirm_send" || phase === "offered"
        ? Dialog.Cancel | Dialog.Apply : terminal ? Dialog.Close : Dialog.NoButton

    onStandardButtonsChanged: {
        if (!(standardButtons & Dialog.Apply))
            return

        const apply = standardButton(Dialog.Apply)
        apply.text = receiving ? qsTr("Accept") : qsTr("Send")
        apply.enabled = Qt.binding(() => view.phase === "confirm_send"
            || (view.phase === "offered" && destination.folder.toString().length > 0))

        // Let the session finish cancelling or declining before closing the dialog.
        const cancel = standardButton(Dialog.Cancel)
        cancel.DialogButtonBox.buttonRole = DialogButtonBox.ActionRole
        cancel.text = receiving ? qsTr("Decline") : qsTr("Cancel")
        cancel.clicked.connect(view.cancelTransfer)
    }

    function cancelTransfer() {
        if (phase === "offered")
            session.reject()
        else if (phase === "confirm_send")
            session.cancel()
    }

    onApplied: {
        if (phase === "confirm_send")
            session.confirmSend()
        else if (phase === "offered" && destination.folder.toString().length)
            session.accept(destination.folder)
    }

    template.iconSource: {
        switch (view.phase) {
        case "finished": return "emblem-default"
        case "cancelled":
        case "rejected": return "dialog-information"
        case "failed": return "dialog-error"
        default: return ""
        }
    }
    template.iconSizeHint: 32
    template.iconVisible: view.template.iconSource.length > 0
    template.label2.textFormat: Text.PlainText
    template.label2.verticalAlignment: Text.AlignTop
    message: {
        switch (view.phase) {
        case "return_wait":
        case "connecting": return receiving || returnLink ? "" : qsTr("Connecting…")
        case "offered": return qsTr("%n items · %1 bytes", "", view.session.manifest.items.length).arg(view.session.totalBytes)
        case "accepting": return qsTr("Preparing destination…")
        case "sending": return qsTr("Sending…")
        case "receiving": return qsTr("Receiving…")
        case "awaiting_done": return qsTr("Verifying files…")
        case "finished": return qsTr("Transfer complete.")
        case "rejected": return qsTr("Transfer declined.")
        case "cancelled": return qsTr("Transfer cancelled.")
        case "failed": return view.session.error === "return_failed"
            ? qsTr("Could not establish a return connection. Check the network and try again.")
            : view.networkError(view.session.error) || qsTr("Transfer failed.")
        default: return ""
        }
    }
    onClosed: resetSession()

    Maui.ToolActions {
        Layout.alignment: Qt.AlignHCenter
        visible: !view.localOnly && (senderPanel.visible || pairingRow.visible)
        enabled: !view.exchanging && !senderPanel.expired && !(senderPanel.activeCode && view.session.preparing)
        display: AbstractButton.TextOnly
        checkable: true
        autoExclusive: true

        Action {
            id: localAction
            text: qsTr("Local Network")
            checkable: true
            checked: true
            ActionGroup.group: view.networkModes
        }
        Action {
            id: internetAction
            text: qsTr("Internet")
            checkable: true
            ActionGroup.group: view.networkModes
        }
    }

    readonly property ActionGroup networkModes: ActionGroup {}

    Loader {
        Layout.fillWidth: true
        sourceComponent: view.internetNetworkNotice
        active: view.visible && view.internet && !!view.listener
            && (senderPanel.activeCode || view.phase === "return_wait"
                || (view.phase === "connecting" && view.listener.protocol === "udp"))
        visible: !!item && item.enabled
    }

    Loader {
        Layout.fillWidth: true
        sourceComponent: view.localNetworkNotice
        active: view.visible && !view.internet
        visible: !!item && item.enabled && (senderPanel.activeCode || pairingRow.visible)
    }

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        Layout.bottomMargin: senderPanel.spacing - view.spacing
        visible: pairingRow.visible
        flat: false
        iconSource: "emblem-warning"
        label1.text: qsTr("Receive safely")
        label2.text: view.useInvitation ? qsTr("Only accept invitations from someone you trust.")
                                        : qsTr("Only enter a code from someone you trust.")
        label2.wrapMode: Text.Wrap
        label2.verticalAlignment: Text.AlignTop
    }

    GridLayout {
        id: pairingRow
        columns: view.useInvitation ? 2 : 1
        rowSpacing: Maui.Style.space.medium
        columnSpacing: Maui.Style.space.small
        Layout.fillWidth: true
        visible: view.receiving && (!view.session || (view.exchanging && !view.returnLink))

        Maui.TextField {
            id: invitationInput
            Layout.fillWidth: true
            visible: view.useInvitation
            readOnly: !!view.session
            placeholderText: qsTr("Paste a Fling invitation")
            onAccepted: if (connectButton.enabled) connectButton.click()
            Accessible.name: placeholderText
        }

        Maui.TextField {
            id: pairing
            Layout.fillWidth: true
            visible: !view.useInvitation
            readOnly: !!view.session
            Accessible.name: qsTr("Pairing code")
            inputMethodHints: Qt.ImhPreferLowercase | Qt.ImhNoPredictiveText | Qt.ImhSensitiveData
            font.family: Maui.Style.monospacedFont.family
            font.pointSize: Maui.Style.fontSizes.big
            font.weight: Font.DemiBold
            // Keep one editable value for typing, selection and paste.
            maximumLength: 28
            background: null
            readonly property bool legacy: /^[1-9][0-9]{3}-[a-z]{3,11}-[a-z]{3,11}$/i.test(text)
            readonly property bool complete: legacy || /^[1-9][0-9]{3}[a-z]{8}$/i.test(text)
            readonly property string code: legacy ? text : text.slice(0, 4) + "-" + text.slice(4, 8) + "-" + text.slice(8)
            color: legacy ? Maui.Theme.textColor : "transparent"
            selectionColor: legacy ? Maui.Theme.highlightColor : "transparent"
            selectedTextColor: legacy ? Maui.Theme.highlightedTextColor : "transparent"
            cursorDelegate: Item {}
            Layout.preferredHeight: Maui.Style.rowHeight
            Layout.topMargin: Maui.Style.space.small
            Layout.bottomMargin: Maui.Style.space.small
            validator: RegularExpressionValidator {
                regularExpression: /[0-9]{0,4}[a-z]{0,8}|\s*[0-9]{4}[- ]?[a-z]{0,4}[- ]?[a-z]{0,4}\s*|\s*[0-9]{4}[- ][a-z]{3,11}[- ][a-z]{3,11}\s*/i
            }
            onTextEdited: {
                const input = text.trim().toLowerCase().replace(/\s+/g, "-")
                const keepSeparators = /^\d{4}-[a-z]{3,11}-[a-z]{3,11}$/.test(input)
                    && !/^\d{4}-[a-z]{4}-[a-z]{4}$/.test(input)
                const normalized = keepSeparators ? input : input.replace(/-/g, "")
                if (normalized !== text) {
                    const position = cursorPosition + normalized.length - length
                    text = normalized
                    cursorPosition = Math.max(0, position)
                }
            }
            onAccepted: if (connectButton.visible && connectButton.enabled) connectButton.click()

            Row {
                id: cells
                visible: !pairing.legacy
                anchors.centerIn: parent
                spacing: Maui.Style.space.tiny
                readonly property real room: pairing.width - 2 * (Maui.Style.rowHeight + Maui.Style.space.medium)
                readonly property real size: Math.min(Maui.Style.rowHeight, (room - 13 * spacing) / 13)

                Repeater {
                    model: 14
                    delegate: Rectangle {
                        required property int index
                        readonly property bool separator: index === 4 || index === 9
                        readonly property int position: index - Math.floor(index / 5)
                        readonly property bool selected: position >= pairing.selectionStart && position < pairing.selectionEnd
                        width: separator ? cells.size / 2 : cells.size
                        height: Maui.Style.rowHeight
                        radius: Maui.Style.space.small
                        color: selected && !separator ? Maui.Theme.highlightColor : "transparent"
                        border.color: separator ? "transparent"
                            : pairing.activeFocus && position === Math.min(11, pairing.cursorPosition) ? Maui.Theme.highlightColor
                            : Qt.alpha(Maui.Theme.textColor, 0.45)

                        Label {
                            anchors.centerIn: parent
                            font: pairing.font
                            text: parent.separator ? "-" : pairing.text.charAt(parent.position)
                            color: parent.selected && !parent.separator ? Maui.Theme.highlightedTextColor : Maui.Theme.textColor
                        }

                        TapHandler {
                            onTapped: {
                                pairing.forceActiveFocus()
                                pairing.cursorPosition = Math.min(parent.position, pairing.length)
                            }
                        }
                    }
                }
            }
        }

        Button {
            id: connectButton
            Layout.fillWidth: !view.useInvitation
            visible: !view.internet || !manual.checked
            enabled: !view.session && (view.useInvitation ? invitationInput.text.trim().startsWith("fling://")
                : pairing.complete && (!manual.checked || endpoint.text.trim().length > 0))
            text: qsTr("Connect")
            Maui.Controls.status: Maui.Controls.Positive
            contentItem: ActionOperationLabel {
                text: connectButton.text
                textFont: connectButton.font
                textColor: connectButton.icon.color
                busy: pairingRow.visible && view.exchanging && !view.session.returning
            }
            onClicked: {
                view.alert("", 0)
                view.session = view.receiver.createObject(view, {
                    code: view.useInvitation ? invitationInput.text.trim() : pairing.code,
                    manualPeerAddress: manual.checked && !view.internet ? endpoint.text.trim() : ""
                })
                view.session.start()
            }
        }
    }

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        visible: view.exchanging && view.returnLink.length > 0
        flat: false
        iconSource: "view-links"
        label1.text: view.receiving ? qsTr("Return invitation") : qsTr("Connection reply")
        label2.text: view.receiving ? qsTr("Send this invitation privately to the sender. Keep this dialog open.")
                                    : qsTr("Send this reply privately to the recipient. Keep this dialog open.")
        label2.wrapMode: Text.Wrap
        ToolButton {
            text: qsTr("Copy")
            icon.name: "edit-copy"
            display: AbstractButton.IconOnly
            Accessible.name: text
            ToolTip.text: text
            ToolTip.visible: hovered || visualFocus
            onClicked: Maui.Handy.copyToClipboard({"text": view.returnLink}, false)
        }
    }

    RowLayout {
        Layout.fillWidth: true
        visible: view.exchanging && view.returnLink.startsWith("fling-udp://")
        Maui.TextField {
            id: replyInput
            readOnly: view.phase === "connecting"
            Layout.fillWidth: true
            placeholderText: qsTr("Paste the sender’s reply")
        }
        Button {
            text: qsTr("Connect")
            id: replyButton
            enabled: view.phase === "return_wait" && replyInput.text.trim().length > 0
            contentItem: ActionOperationLabel {
                text: replyButton.text
                textFont: replyButton.font
                textColor: replyButton.icon.color
                busy: replyButton.visible && view.phase === "connecting"
            }
            Maui.Controls.status: Maui.Controls.Positive
            onClicked: view.session.connectReturn(replyInput.text.trim(), "")
        }
    }

    ColumnLayout {
        id: senderPanel
        Layout.fillWidth: true
        spacing: view.topPadding + view.spacing + view.contentItem.topPadding
        readonly property string code: !view.receiving && view.session ? view.session.code : ""
        function isLinkLocal(address) {
            return /^\[fe[89ab][0-9a-f]:/i.test(address)
        }

        readonly property var endpoints: !view.receiving && view.session
            ? Array.from(view.session.localEndpoints) : []
        readonly property var localAddresses: {
            const ipv4 = endpoints.filter(address => /^(10\.|172\.(1[6-9]|2[0-9]|3[01])\.|192\.168\.)/.test(address))
            const ipv6 = endpoints.filter(address => /^\[f[cd][0-9a-f]{2}:/i.test(address))
            return ipv4.concat(ipv6, endpoints.filter(address => isLinkLocal(address)))
        }
        readonly property var otherAddresses: endpoints.filter(address => !localAddresses.includes(address))
        readonly property var addresses: moreAddresses.checked ? localAddresses.concat(otherAddresses) : localAddresses
        readonly property bool activeCode: view.phase === "waiting" && code.length > 0
        readonly property bool expired: !view.receiving && view.phase === "expired"
        visible: activeCode || expired
        onCodeChanged: manual.checked = false

        Maui.FlexSectionItem {
            Layout.fillWidth: true
            flat: false
            iconSource: "emblem-warning"
            label1.text: senderPanel.expired ? qsTr("Pairing code expired") : qsTr("Share privately")
            label2.text: senderPanel.expired ? qsTr("Generate a new code to continue sharing.")
                : view.useInvitation ? qsTr("Only share this invitation with someone you trust.")
                : qsTr("Only share this code with someone you trust.")
            label2.wrapMode: Text.Wrap
            label2.verticalAlignment: Text.AlignTop
        }

        Button {
            Layout.alignment: Qt.AlignHCenter
            visible: view.useInvitation && !senderPanel.expired
            enabled: senderPanel.activeCode && !view.session.preparing
                && ["available", "copied"].includes(invitationFeedback.status)
            icon.name: "view-links"
            text: invitationFeedback.status === "checking" ? qsTr("Checking Internet sharing…") : qsTr("Copy Fling invitation")
            onClicked: {
                view.session.invitationStatus = "checking"
                view.session.preparing = true
                view.session.requestInvitation()
            }
        }

        Frame {
            Layout.fillWidth: true
            visible: !view.useInvitation || senderPanel.expired
            padding: Maui.Style.contentMargins
            verticalPadding: Maui.Style.units.gridUnit
            background: Rectangle {
                radius: Maui.Style.radiusV
                color: Maui.ColorUtils.linearInterpolation(Maui.Theme.backgroundColor, Maui.Theme.highlightColor, 0.12)
                border.color: Maui.Theme.highlightColor
            }

            contentItem: RowLayout {
                spacing: Maui.Style.space.small

                Item {
                    implicitWidth: copyCode.implicitWidth
                    implicitHeight: copyCode.implicitHeight
                }

                Label {
                    Layout.fillWidth: true
                    horizontalAlignment: Text.AlignHCenter
                    verticalAlignment: Text.AlignVCenter
                    textFormat: Text.PlainText
                    text: senderPanel.expired ? "--------------" : senderPanel.code
                    font.family: Maui.Style.monospacedFont.family
                    font.pointSize: Maui.Style.fontSizes.enormous
                    font.weight: Font.Bold
                    fontSizeMode: Text.HorizontalFit
                    minimumPointSize: Maui.Style.fontSizes.medium
                    wrapMode: Text.Wrap
                }

                ToolButton {
                    id: copyCode
                    enabled: senderPanel.activeCode
                    icon.name: "edit-copy"
                    display: AbstractButton.IconOnly
                    text: qsTr("Copy")
                    Accessible.name: text
                    ToolTip.text: text
                    ToolTip.visible: hovered || visualFocus
                    onClicked: Maui.Handy.copyToClipboard({"text": senderPanel.code}, false)
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: Maui.Style.space.small

            FontMetrics {
                id: timerMetrics
                font: timerBadge.font
                readonly property real digitWidth: Math.max(...Array.from("0123456789", digit => advanceWidth(digit)))
            }

            Maui.Badge {
                id: timerBadge
                Layout.preferredWidth: Math.max(implicitHeight, Math.ceil(3 * timerMetrics.digitWidth + timerMetrics.advanceWidth(":")) + leftPadding + rightPadding)
                readonly property int seconds: countdown.value
                text: Math.floor(seconds / 60) + ":" + String(seconds % 60).padStart(2, "0")
                padding: Maui.Style.space.tiny
                font.pointSize: Maui.Style.fontSizes.tiny
                Maui.Controls.status: Maui.Controls.Negative
                focusPolicy: Qt.NoFocus
            }

            ProgressBar {
                id: countdown
                Layout.fillWidth: true
                to: view.session && senderPanel.code ? view.session.pairingTimeout : 1
                value: view.session && senderPanel.code ? view.session.secondsRemaining : 0
            }
        }
    }

    Maui.FlexSectionItem {
        id: invitationFeedback
        readonly property string status: senderPanel.activeCode && view.useInvitation && view.session ? view.session.invitationStatus : ""
        Layout.fillWidth: true
        Layout.topMargin: senderPanel.spacing - view.spacing
        visible: status === "copied" || status === "unavailable"
        flat: false
        iconSource: status === "copied" ? "emblem-default" : "emblem-warning"
        label1.text: status === "copied" ? qsTr("Invitation copied.") : qsTr("Internet sharing unavailable")
        label1.wrapMode: Text.Wrap
        label2.text: status === "unavailable" ? qsTr("No public address found. Try a reverse connection.") : ""
        label2.wrapMode: Text.Wrap
        label2.verticalAlignment: Text.AlignTop
    }

    Button {
        Layout.alignment: Qt.AlignHCenter
        visible: senderPanel.expired
        text: qsTr("Generate new code")
        onClicked: view.send({ files: view.session.files, targetApp: view.session.targetApp })
    }

    Rectangle {
        Layout.fillWidth: true
        Layout.topMargin: senderPanel.visible && !invitationFeedback.visible ? senderPanel.spacing - view.spacing : 0
        visible: view.receiving ? pairingRow.visible
            : senderPanel.expired || (senderPanel.activeCode && (!view.localOnly || senderPanel.endpoints.length > 0))
        enabled: view.receiving ? !view.session : !senderPanel.expired && !(view.session && view.session.preparing)
        color: Maui.Theme.alternateBackgroundColor
        radius: Maui.Style.radiusV
        border.color: Maui.Theme.backgroundColor
        implicitHeight: detailsSection.implicitHeight + Maui.Style.contentMargins * 2

        ColumnLayout {
            id: detailsSection
            anchors.fill: parent
            anchors.margins: Maui.Style.contentMargins
            spacing: Maui.Style.space.small

            Maui.FlexSectionItem {
                Layout.fillWidth: true
                flat: true
                id: manualHeader
                label1.text: view.internet ? qsTr("Reverse connection") : qsTr("Manual connection")
                label1.wrapMode: Text.Wrap
                label2.text: view.internet
                    ? (view.receiving ? qsTr("Enter the sender’s code above to create a return invitation.")
                                      : qsTr("Paste the recipient’s return invitation."))
                    : (view.receiving ? qsTr("Enter the sender’s address and port.")
                                      : qsTr("Share an address along with the code."))
                label2.wrapMode: Text.Wrap
                label2.verticalAlignment: Text.AlignTop
                template.content: Switch {
                    id: manual
                    onCheckedChanged: if (!checked) moreAddresses.checked = false
                    Accessible.name: manualHeader.label1.text
                    Accessible.description: manualHeader.label2.text
                }
            }

            Maui.TextField {
                id: endpoint
                Layout.fillWidth: true
                visible: !view.internet && view.receiving && manual.checked
                placeholderText: qsTr("IP address and port")
                Accessible.name: placeholderText
            }

            RowLayout {
                Layout.fillWidth: true
                visible: manual.checked && !view.receiving && view.internet
                spacing: detailsSection.spacing

                Maui.TextField {
                    id: returnInput
                    Layout.fillWidth: true
                    placeholderText: qsTr("Paste a return invitation")
                }

                Button {
                    text: qsTr("Connect")
                    enabled: returnInput.text.trim().length > 0
                        && (!stunServer.visible || stunServer.text.trim().length > 0)
                    onClicked: {
                        view.alert("", 0)
                        view.session.connectReturn(returnInput.text.trim(), stunServer.visible ? stunServer.text.trim() : "")
                    }
                }
            }

            CheckBox {
                id: useStun
                visible: manual.checked && view.receiving && view.internet
                text: qsTr("Use a STUN server")
            }

            Maui.TextField {
                id: stunServer
                Layout.fillWidth: true
                visible: manual.checked && view.internet
                    && (view.receiving ? useStun.checked : returnInput.text.trim().startsWith("fling-udp://"))
                placeholderText: qsTr("STUN server (host:port)")
            }

            Maui.FlexSectionItem {
                Layout.fillWidth: true
                visible: stunServer.visible
                flat: false
                iconSource: "emblem-warning"
                label1.text: qsTr("External address discovery")
                label2.text: qsTr("The STUN server sees your IP address. Files go directly to the other device.")
                label2.wrapMode: Text.Wrap
            }

            Button {
                Layout.alignment: Qt.AlignHCenter
                visible: manual.checked && view.receiving && view.internet
                id: returnButton
                text: qsTr("Create return invitation")
                contentItem: ActionOperationLabel {
                    text: returnButton.text
                    textFont: returnButton.font
                    textColor: returnButton.icon.color
                    busy: pairingRow.visible && view.exchanging && view.session.returning
                }
                enabled: pairing.complete && (!stunServer.visible || stunServer.text.trim().length > 0)
                onClicked: {
                    view.alert("", 0)
                    const server = stunServer.visible ? stunServer.text.trim() : ""
                    view.returnLink = ""
                    replyInput.clear()
                    view.session = view.receiver.createObject(view, {code: pairing.code, returning: true})
                    view.session.startReturn(server)
                }
            }

            CheckBox {
                id: moreAddresses
                visible: !view.internet && manual.checked && senderPanel.otherAddresses.length > 0
                text: qsTr("Show other addresses")
            }

            Repeater {
                model: !view.internet && manual.checked ? senderPanel.addresses : []
                ColumnLayout {
                    id: addressRow
                    required property int index
                    required property string modelData
                    Layout.fillWidth: true
                    spacing: detailsSection.spacing

                    Maui.FlexSectionItem {
                        Layout.fillWidth: true
                        visible: addressRow.index === senderPanel.addresses.findIndex(senderPanel.isLinkLocal)
                        flat: false
                        iconSource: "emblem-warning"
                        label1.text: qsTr("IPv6 network interface")
                        label2.text: qsTr("The recipient may need to change the interface name after % to match their device.")
                        label2.wrapMode: Text.Wrap
                    }

                    Maui.FlexSectionItem {
                        Layout.fillWidth: true
                        flat: true
                        label1.text: senderPanel.isLinkLocal(addressRow.modelData) ? qsTr("IPv6 link-local address")
                            : addressRow.modelData.startsWith("[") ? qsTr("IPv6 address") : qsTr("IPv4 address")
                        label2.text: addressRow.modelData
                        label2.textFormat: Text.PlainText
                        label2.verticalAlignment: Text.AlignTop
                        label2.font.family: Maui.Style.monospacedFont.family
                        label2.wrapMode: Text.WrapAnywhere
                        Button {
                            text: qsTr("Copy")
                            Accessible.name: qsTr("Copy address")
                            onClicked: Maui.Handy.copyToClipboard({"text": addressRow.modelData}, false)
                        }
                    }
                }
            }
        }
    }

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        visible: view.phase === "confirm_send"
        flat: false
        iconSource: "emblem-warning"
        label1.text: qsTr("Send files?")
        label2.text: qsTr("Someone connected with your code. Check with the recipient before sending.")
        label2.wrapMode: Text.Wrap
        label2.verticalAlignment: Text.AlignTop
    }

    ActionOperationLabel {
        Layout.fillWidth: true
        visible: view.phase === "preparing" || view.phase === "awaiting_offer" || view.phase === "awaiting_decision"
        busy: visible
        text: view.phase === "preparing" ? qsTr("Preparing files…")
            : view.phase === "awaiting_decision" ? qsTr("Waiting for the recipient…") : qsTr("Waiting for files…")
    }

    Label {
        Layout.fillWidth: true
        visible: view.phase === "offered"
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        text: visible ? view.session.manifest.items.map(item => item.path).join("\n") : ""
    }

    Maui.SectionItem {
        id: destination
        property url folder
        Layout.fillWidth: true
        Layout.topMargin: Maui.Style.space.medium
        padding: 0
        visible: view.phase === "offered"
        flat: true
        label1.text: qsTr("Destination folder")
        label1.elide: Text.ElideRight
        label2.textFormat: Text.PlainText
        label2.wrapMode: Text.Wrap
        label2.text: folder.toString().length
            ? decodeURIComponent(folder.toString().slice(Qt.platform.os === "windows" ? 8 : 7))
            : qsTr("No folder selected")

        template.content: Button {
            text: qsTr("Choose")
            onClicked: destination.folderPicker.createObject(view).open()
        }

        readonly property Component folderPicker: Component {
            FB.FileDialog {
                singleSelection: true
                searchBar: true
                mode: FB.FileDialog.Modes.Open
                browser.settings.onlyDirs: true
                currentPath: destination.folder.toString().length ? destination.folder : FB.FM.homePath()
                onUrlsSelected: urls => {
                    if (urls.length && urls[0].toString().startsWith("file:///") && FB.FM.isDir(urls[0]))
                        destination.folder = urls[0]
                }
                onClosed: destroy()
            }
        }
    }

    RowLayout {
        Layout.fillWidth: true
        visible: view.phase === "sending" || view.phase === "receiving"

        ProgressBar {
            id: transferProgress
            Layout.fillWidth: true
            to: view.session ? view.session.totalBytes : 0
            value: view.session ? (view.receiving ? view.session.bytesReceived : view.session.bytesSent) : 0
        }

        Label {
            text: Math.floor(transferProgress.position * 100) + "%"
        }
    }
}
