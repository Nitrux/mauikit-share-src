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
    property var discovery: null
    property var recipient: null
    property var incoming: null
    readonly property bool nearby: !!recipient || !!incoming
    readonly property bool pairedSend: !!recipient && !!recipient.deviceId
    property var transferOperations: null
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
    property url defaultDestination
    property int uploadLimit: 0
    property int downloadLimit: 0
    property bool stunEnabled: true
    property string stunServer: ""
    readonly property list<string> discoveryServers: !stunEnabled || localOnly ? []
        : stunServer.trim() ? [stunServer.trim()] : ["stun.cloudflare.com:3478", "stun.l.google.com:19302"]
    readonly property bool needsReturn: internet && !receiving && !!session
        && session.invitationStatus === "unavailable"
    readonly property bool acceptsReturn: needsReturn || (internet && !receiving && !!session
        && ["copied", "shown"].includes(session.invitationStatus))
    readonly property bool useInvitation: internet && !needsReturn
    property bool replyExpected: false
    property string connectionDiagnostic: ""
    onPhaseChanged: {
        if (!internet || nearby)
            return
        if (phase === "confirm_send" || phase === "awaiting_offer" || phase === "offered")
            connectionDiagnostic = qsTr("Connected")
        else if (phase === "failed") {
            if (session.error === "return_no_endpoint")
                connectionDiagnostic = qsTr("No public address found. Enable STUN in Advanced settings to try UDP.")
            else if (session.error === "return_stun_failed")
                connectionDiagnostic = qsTr("STUN could not find a public address. Try another network.")
            else
                connectionDiagnostic = networkError(session.error) || qsTr("Transfer failed.")
        } else if (phase === "return_wait")
            connectionDiagnostic = qsTr("Preparing invitation…")
        else if (phase === "connecting")
            connectionDiagnostic = qsTr("Connecting…")
        else if (phase === "expired" || phase === "cancelled")
            connectionDiagnostic = ""
    }
    onInternetChanged: {
        listener = null
        manual.checked = false
        returnInput.clear()
        view.alert("", 0)
        if (internet && senderPanel.activeCode)
            session.prepareInvitation()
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
        function onReplyExpected(expected) {
            view.replyExpected = expected
        }
        function onReturnReady(invitation) {
            view.connectionDiagnostic = view.receiving ? qsTr("Return invitation") : qsTr("Connection reply")
            view.returnLink = invitation
            view.alert("", 0)
        }
        function onReturnUnreachable() {
            returnInput.clear()
            view.connectionDiagnostic = qsTr("Direct connection failed. Try another network.")
            view.alert(view.connectionDiagnostic, 2)
        }
        function onReturnFailed() {
            view.alert(qsTr("Check the invitation and pairing code."), 2)
        }
    }

    // The session remains parented to this persistent view, independently of
    // the foreground request. Capture everything a later request could replace.
    function backgroundTransfer(transfer) {
        const operations = transferOperations
        if (!operations || session !== transfer || !visible)
            return

        const incoming = receiving
        const folder = destination.folder
        const host = view.contentItem.Window.window
        const heading = view.title
        const count = incoming ? transfer.manifest.items.length : transfer.files.length
        const source = count === 1
            ? (incoming ? transfer.manifest.items[0].path : decodeURIComponent(transfer.files[0].toString().split("/").pop()))
            : qsTranslate("ShareSheet", "%n item(s)", "", count) + " · " + Maui.Handy.formatSize(transfer.totalBytes)
        const id = operations.trackTransfer(transfer, heading, source, count, transfer.totalBytes)
        if (!id)
            return

        function progress(bytes, total) {
            operations.updateTransfer(id, bytes, total)
        }
        function complete() {
            operations.finishTransfer(id, true, "")
            if (host && typeof host.notify === "function") {
                const actions = incoming ? [view.openFolderAction.createObject(null, { folder })] : []
                host.notify("emblem-default", heading, qsTr("Transfer complete."), actions)
            }
            transfer.destroy()
        }
        function stateChanged() {
            if (!["failed", "cancelled", "rejected"].includes(transfer.state))
                return
            const error = transfer.state === "failed" ? qsTr("Transfer failed.")
                : transfer.state === "rejected" ? qsTr("Transfer declined.") : ""
            operations.finishTransfer(id, false, error)
            transfer.destroy()
        }
        transfer.progress.connect(progress)
        transfer.finished.connect(complete)
        transfer.stateChanged.connect(stateChanged)
        progress(incoming ? transfer.bytesReceived : transfer.bytesSent, transfer.totalBytes)
        session = null
        close()
    }

    function resetSession() {
        recipient = null
        incoming = null
        returnLink = ""
        replyExpected = false
        returnInput.clear()
        replyInput.clear()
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
        recipient = request.recipient || null
        session = sender.createObject(view, { files: request.files, targetApp: request.targetApp })
        open()
        session.start()
    }

    function receive() {
        resetSession()
        receiving = true
        if (defaultDestination.toString().startsWith("file:///") && FB.FM.isDir(defaultDestination))
            destination.folder = defaultDestination
        open()
    }

    function receiveNearby(request) {
        // Reuse an idle local receiver without interrupting manual entry.
        if (session || incoming || (visible && (!opened || !receiving || internet
                || manual.checked || pairing.text.length || invitationInput.text.length)))
            return
        if (!visible)
            receive()
        incoming = request
        if (request.deviceId) {
            session = receiver.createObject(view, {code: request.code, manualPeerAddress: request.endpoint})
            session.start()
        }
    }

    readonly property Component sender: Component {
        Direct.SendSession {
            bandwidthLimit: view.uploadLimit
            requireConfirmation: true
            id: sending
            stunServers: view.discoveryServers
            pairingTimeout: 300
            property bool preparing: false
            property string invitationStatus: "checking"
            property string invitation: ""
            function prepareInvitation() {
                if (preparing)
                    return
                invitation = ""
                invitationStatus = "checking"
                preparing = true
                view.connectionDiagnostic = qsTr("Preparing invitation…")
                requestInvitation()
            }

            onStateChanged: {
                if (state === "sending" || state === "awaiting_done")
                    view.backgroundTransfer(sending)
                if (state === "waiting" && view.internet && invitationStatus === "checking")
                    prepareInvitation()
            }
            onCodeReady: value => {
                if (view.session !== sending || !view.recipient)
                    return
                if (!view.discovery || !view.discovery.requestTransfer(view.recipient.temporaryId,
                        view.recipient.deviceId, value, localEndpoints)) {
                    view.recipient = null
                    view.alert(qsTr("Device unavailable. Share the code instead."), 2)
                }
            }
            onInvitationReady: link => {
                preparing = false
                if (view.session !== sending || state !== "waiting" || !view.visible || !view.internet)
                    return
                if (!link) {
                    invitationStatus = "unavailable"
                    view.connectionDiagnostic = qsTr("Share the code, then paste the recipient’s return invitation.")
                    return
                }
                view.connectionDiagnostic = qsTr("Invitation ready")
                invitation = link
                invitationStatus = "shown"
            }
            localOnly: view.localOnly || view.nearby
            onFinished: if (view.session === sending) view.registry.completed()
            onFailed: reason => {
                if (view.session === sending)
                    view.registry.failed(reason)
            }
        }
    }

    function networkError(reason) {
        switch (reason) {
        case "return_no_endpoint":
        case "return_stun_failed":
        case "return_failed": return qsTr("Direct connection failed. Try another network.")
        case "listen_failed": return qsTr("No Fling port is available. Close another transfer and try again.")
        case "discovery_unavailable": return qsTr("Discovery is unavailable. Enter the address and port manually.")
        case "discovery_timeout": return qsTr("Sender not found. Check the code or enter the address and port.")
        case "connection_unreachable": return qsTr("Direct connection failed. Try another network.")
        case "connection_refused": return qsTr("Connection refused. Check the address and port.")
        case "connection_timeout": return qsTr("Connection timed out. Check the network and firewall.")
        default: return ""
        }
    }

    readonly property Component receiver: Component {
        Direct.ReceiveSession {
            bandwidthLimit: view.downloadLimit
            id: attempt
            onStateChanged: if (state === "receiving") view.backgroundTransfer(attempt)
            stunServers: view.discoveryServers
            localOnly: view.localOnly || view.nearby
            onFailed: reason => {
                if (view.session !== attempt)
                    return
                view.incoming = null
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
                if (reason === "lan_failed" && view.returnLink) {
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
                if (invalid && view.internet) {
                    view.alert(qsTr("Check the invitation and pairing code."), 2)
                    return
                }
                if (unavailable && view.useInvitation) {
                    view.alert(qsTr("Could not connect directly. A firewall or carrier NAT may be blocking the connection."), 2)
                    return
                }
                if (unavailable && !view.internet)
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
        apply.Maui.Controls.status = Maui.Controls.Positive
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
        case "connecting": return receiving || returnLink || internet ? "" : qsTr("Connecting…")
        case "accepting": return qsTr("Preparing destination…")
        case "sending": return qsTr("Sending…")
        case "receiving": return qsTr("Receiving…")
        case "awaiting_done": return qsTr("Verifying files…")
        case "finished": return qsTr("Transfer complete.")
        case "rejected": return qsTr("Transfer declined.")
        case "cancelled": return qsTr("Transfer cancelled.")
        case "failed": return view.networkError(view.session.error) || qsTr("Transfer failed.")
        default: return ""
        }
    }
    onClosed: resetSession()

    Maui.ToolActions {
        Layout.alignment: Qt.AlignHCenter
        visible: !view.nearby && !view.localOnly && (senderPanel.visible || pairingRow.visible)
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
        // Destroying the notice releases Index's temporary LAN firewall rule.
        active: view.visible
        visible: !view.internet && !!item && item.enabled && (senderPanel.activeCode || pairingRow.visible)
    }

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        visible: !!view.incoming && !view.terminal
        flat: false
        iconSource: "computer"
        label1.textFormat: Text.PlainText
        label1.text: view.incoming ? (view.incoming.name || "Fling " + view.incoming.temporaryId.slice(0, 6)) : ""
        label2.text: view.phase === "offered" && view.session
            ? (view.session.manifest.items.length === 1 && !view.session.manifest.items[0].is_dir
                ? qsTr("Wants to send you a file.") : qsTr("Wants to share with you."))
            : view.incoming && !view.incoming.deviceId && !view.session ? qsTr("Enter the sender’s code.") : ""
        label2.wrapMode: Text.Wrap
    }

    GridLayout {
        id: pairingRow
        columns: view.useInvitation ? 2 : 1
        rowSpacing: Maui.Style.space.medium
        columnSpacing: Maui.Style.space.small
        Layout.fillWidth: true
        visible: view.receiving && !(view.incoming && view.incoming.deviceId)
            && (!view.session || (view.phase === "connecting" && !view.returnLink))

        Maui.TextField {
            id: pairing
            Layout.fillWidth: true
            Layout.columnSpan: pairingRow.columns
            visible: !view.internet || !invitationInput.legacy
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
            onAccepted: {
                if (connectButton.createInvitation)
                    invitationInput.forceActiveFocus()
                else if (connectButton.visible && connectButton.enabled)
                    connectButton.click()
            }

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

        Maui.TextField {
            id: invitationInput
            Layout.fillWidth: true
            visible: view.useInvitation
            readOnly: !!view.session
            placeholderText: qsTr("Paste the invitation if provided")
            inputMethodHints: Qt.ImhNoPredictiveText | Qt.ImhSensitiveData
            readonly property string value: text.trim()
            readonly property bool invitation: value.startsWith("fling://")
            readonly property bool legacy: invitation && !value.startsWith("fling://v2/")
            onAccepted: if (connectButton.enabled) connectButton.click()
            Accessible.name: placeholderText
        }

        Button {
            id: connectButton
            Layout.fillWidth: !view.useInvitation
            readonly property bool createInvitation: view.internet && !invitationInput.value
            enabled: !view.session && (view.internet
                ? invitationInput.legacy || (pairing.complete && (invitationInput.invitation || createInvitation))
                : pairing.complete && (!manual.checked || endpoint.text.trim().length > 0))
            text: createInvitation ? qsTr("Create invitation") : qsTr("Connect")
            Maui.Controls.status: Maui.Controls.Positive
            contentItem: ActionOperationLabel {
                text: connectButton.text
                textFont: connectButton.font
                textColor: connectButton.icon.color
                busy: pairingRow.visible && view.exchanging
            }
            onClicked: {
                view.alert("", 0)
                if (createInvitation) {
                    view.returnLink = ""
                    replyInput.clear()
                    view.session = view.receiver.createObject(view, {code: pairing.code})
                    view.session.startReturn()
                    return
                }
                view.session = view.receiver.createObject(view, {
                    code: view.internet && invitationInput.legacy ? invitationInput.value : pairing.code,
                    manualPeerAddress: view.internet ? (invitationInput.legacy ? "" : invitationInput.value)
                                                     : view.incoming ? view.incoming.endpoint : (manual.checked ? endpoint.text.trim() : "")
                })
                if (view.internet && !invitationInput.legacy)
                    view.session.startInternet()
                else
                    view.session.start()
            }
        }
    }

    ActionOperationLabel {
        Layout.fillWidth: true
        visible: view.internet && !view.returnLink && (view.phase === "return_wait"
            || (view.phase === "connecting" && !view.receiving))
        busy: visible
        text: view.phase === "return_wait" ? qsTr("Preparing invitation…") : qsTr("Connecting…")
    }

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        visible: view.exchanging && view.returnLink.length > 0
        flat: false
        iconSource: "view-links"
        label1.text: view.receiving ? qsTr("Return invitation") : qsTr("Connection reply")
        label2.text: view.receiving ? qsTr("Send this invitation back privately. It includes your public IP.")
                                    : qsTr("Send this reply privately. It includes your public IP.")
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
        visible: view.exchanging && view.replyExpected && view.returnLink.length > 0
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

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        visible: senderPanel.expired
        flat: false
        iconSource: "emblem-warning"
        label1.text: qsTr("Pairing code expired")
        label2.text: qsTr("Generate a new code to continue sharing.")
        label2.wrapMode: Text.Wrap
        label2.verticalAlignment: Text.AlignTop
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
        visible: (activeCode && !view.pairedSend) || expired
        onCodeChanged: manual.checked = false

        Frame {
            Layout.fillWidth: true
            padding: Maui.Style.contentMargins
            verticalPadding: Maui.Style.units.gridUnit
            background: Rectangle {
                radius: Maui.Style.radiusV
                color: Maui.ColorUtils.linearInterpolation(Maui.Theme.backgroundColor, Maui.Theme.highlightColor, 0.12)
                border.color: Maui.Theme.highlightColor
            }

            contentItem: RowLayout {
                id: codeRow
                // Centering the dialog can place the copy icon between physical pixel rows.
                transform: Translate {
                    y: {
                        const scale = codeRow.Screen.devicePixelRatio
                        let top = 0
                        for (let item = codeRow; item; item = item.parent)
                            top += item.y
                        return Math.round(top * scale) / scale - top
                    }
                }
                spacing: Maui.Style.space.small

                Item { Layout.preferredWidth: copyCode.implicitWidth }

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

    Button {
        Layout.alignment: Qt.AlignHCenter
        visible: senderPanel.activeCode && !view.nearby && view.useInvitation
        enabled: visible && !!view.session && !!view.session.invitation
        icon.name: "view-links"
        text: enabled ? qsTr("Copy Fling invitation") : qsTr("Preparing invitation…")
        onClicked: {
            Maui.Handy.copyToClipboard({"text": view.session.invitation}, false)
            view.session.invitationStatus = "copied"
        }
    }

    RowLayout {
        Layout.alignment: Qt.AlignHCenter
        Layout.fillWidth: false
        Layout.maximumWidth: view.availableWidth - Maui.Style.contentMargins * 2
        visible: (senderPanel.visible && !senderPanel.expired) || (pairingRow.visible && !view.incoming)
        Maui.Icon {
            Layout.preferredWidth: Maui.Style.iconSizes.small
            Layout.preferredHeight: Layout.preferredWidth
            source: "object-locked"
            color: privacy.color
        }
        Label {
            id: privacy
            Layout.fillWidth: true
            color: Qt.alpha(Maui.Theme.textColor, 0.7)
            font.pointSize: Maui.Style.fontSizes.small
            verticalAlignment: Text.AlignVCenter
            wrapMode: Text.Wrap
            text: view.receiving ? (view.internet ? qsTr("Only accept codes or invitations from someone you trust.")
                                                  : qsTr("Only enter a code from someone you trust."))
                : view.useInvitation ? qsTr("Share the code separately. The invitation includes your public IP.")
                                     : qsTr("Only share this code with someone you trust.")
        }
    }

    Maui.FlexSectionItem {
        id: invitationFeedback
        readonly property string status: senderPanel.activeCode && view.useInvitation && view.session ? view.session.invitationStatus : ""
        Layout.fillWidth: true
        Layout.topMargin: senderPanel.spacing - view.spacing
        visible: status === "copied"
        flat: false
        iconSource: "emblem-default"
        label1.text: qsTr("Invitation copied.")
        label1.wrapMode: Text.Wrap
    }

    Button {
        Layout.alignment: Qt.AlignHCenter
        visible: senderPanel.expired
        text: qsTr("Generate new code")
        onClicked: view.send({ files: view.session.files, targetApp: view.session.targetApp })
    }

    Item {
        Layout.fillWidth: true
        Layout.topMargin: senderPanel.visible && !invitationFeedback.visible ? senderPanel.spacing - view.spacing : 0
        visible: view.nearby ? false : view.internet ? (view.acceptsReturn && senderPanel.activeCode)
            : view.receiving ? pairingRow.visible
            : senderPanel.expired || (senderPanel.activeCode && (!view.localOnly || senderPanel.endpoints.length > 0))
        enabled: view.receiving ? !view.session : !senderPanel.expired && !(view.session && view.session.preparing)
        implicitHeight: detailsSection.implicitHeight

        ColumnLayout {
            id: detailsSection
            anchors.fill: parent
            spacing: Maui.Style.space.small

            Maui.FlexSectionItem {
                Layout.fillWidth: true
                flat: true
                id: manualHeader
                leftPadding: 0
                rightPadding: 0
                label1.text: view.internet ? qsTr("Return invitation") : qsTr("Manual connection")
                label1.wrapMode: Text.Wrap
                label2.text: view.needsReturn ? qsTr("Share the code, then paste the recipient’s return invitation.")
                    : view.internet ? qsTr("If the connection fails, paste the recipient’s invitation.")
                    : (view.receiving ? qsTr("Enter the sender’s address and port.")
                                      : qsTr("Share an address along with the code."))
                label2.wrapMode: Text.Wrap
                label2.verticalAlignment: Text.AlignTop
                template.content: Switch {
                    id: manual
                    visible: !view.needsReturn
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
                visible: view.acceptsReturn && (view.needsReturn || manual.checked)
                spacing: detailsSection.spacing

                Maui.TextField {
                    id: returnInput
                    Layout.fillWidth: true
                    placeholderText: qsTr("Paste a return invitation")
                    readonly property string value: text.trim()
                    readonly property bool udp: value.startsWith("fling-udp://")
                    onAccepted: if (returnButton.enabled) returnButton.click()
                }

                Button {
                    id: returnButton
                    text: qsTr("Connect")
                    enabled: returnInput.value.startsWith("fling-return://") || returnInput.udp
                    onClicked: {
                        view.alert("", 0)
                        if (returnInput.udp && !view.stunEnabled) {
                            view.alert(qsTr("Enable STUN in Advanced settings to use this invitation."), 2)
                            return
                        }
                        view.session.connectReturn(returnInput.value)
                    }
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
        label2.textFormat: Text.PlainText
        label2.text: view.pairedSend ? qsTr("Send to %1").arg(view.recipient.name)
                                   : qsTr("Someone connected with your code. Check with the recipient before sending.")
        label2.wrapMode: Text.Wrap
        label2.verticalAlignment: Text.AlignTop
    }

    ActionOperationLabel {
        Layout.fillWidth: true
        visible: (view.pairedSend && view.phase === "waiting")
            || (!!view.incoming && !!view.incoming.deviceId && view.exchanging)
            || view.phase === "preparing" || view.phase === "awaiting_offer" || view.phase === "awaiting_decision"
        busy: visible
        text: view.phase === "preparing" ? qsTr("Preparing files…")
            : view.phase === "awaiting_decision" || view.phase === "waiting" ? qsTr("Waiting for the recipient…") : qsTr("Waiting for files…")
    }

    Maui.FlexSectionItem {
        Layout.fillWidth: true
        visible: view.phase === "offered"
        flat: false
        readonly property var entries: visible && view.session ? view.session.manifest.items : []
        iconSource: entries.length === 1 ? (entries[0].is_dir ? "folder" : "text-x-generic") : "folder-documents"
        label1.textFormat: Text.PlainText
        label1.wrapMode: Text.Wrap
        label1.text: entries.length === 1 ? entries[0].path : qsTranslate("ShareSheet", "%n item(s)", "", entries.length)
        label2.textFormat: Text.PlainText
        label2.wrapMode: Text.Wrap
        label2.text: !view.session || !entries.length ? "" : Maui.Handy.formatSize(view.session.totalBytes)
            + (entries.length > 1 ? "\n" + entries.map(item => item.path).join("\n") : "")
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

    Label {
        Layout.alignment: Qt.AlignHCenter
        readonly property real rate: view.session ? view.session.bytesPerSecond : 0
        visible: transferProgress.visible && rate > 0
        text: rate > 0 ? qsTr("%1/s · %2 left").arg(Maui.Handy.formatSize(rate))
            .arg(Maui.Handy.formatTime(Math.ceil((transferProgress.to - transferProgress.value) / rate))) : ""
    }
}
