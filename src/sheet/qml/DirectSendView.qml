import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import org.mauikit.controls as Maui
import org.mauikit.share.direct as Direct

Maui.PopupPage {
    id: view

    required property var registry
    property url relayUrl
    property bool localOnly: false
    property bool receiving: false
    property var session: null
    readonly property string phase: session ? session.state : "idle"

    function reset() {
        if (session) {
            session.cancel()
            session.destroy()
            session = null
        }
        pairing.clear()
        endpoint.clear()
        destination.clear()
    }

    function send(request) {
        reset()
        receiving = false
        session = sender.createObject(view, { files: request.files, targetApp: request.targetApp })
        open()
        session.start()
    }

    function receive() {
        reset()
        receiving = true
        open()
    }

    readonly property Component sender: Component {
        Direct.SendSession {
            relayUrl: view.relayUrl
            localOnly: view.localOnly
            onFinished: view.registry.completed()
            onFailed: reason => view.registry.failed(reason)
        }
    }

    readonly property Component receiver: Component {
        Direct.ReceiveSession {
            relayUrl: view.relayUrl
            localOnly: view.localOnly
        }
    }

    title: receiving ? qsTr("Receive Files") : qsTr("Direct Send")
    onClosed: reset()

    Maui.TextField {
        id: pairing
        Layout.fillWidth: true
        visible: view.receiving && !view.session
        placeholderText: qsTr("Pairing code")
    }

    Maui.TextField {
        id: endpoint
        Layout.fillWidth: true
        visible: pairing.visible
        placeholderText: qsTr("Optional IP address and port")
    }

    Button {
        Layout.fillWidth: true
        visible: pairing.visible
        enabled: pairing.text.trim().length > 0
        text: qsTr("Connect")
        onClicked: {
            view.session = view.receiver.createObject(view, {
                code: pairing.text, manualPeerAddress: endpoint.text.trim()
            })
            view.session.start()
        }
    }

    Maui.TextField {
        Layout.fillWidth: true
        visible: !view.receiving && text.length > 0
        readOnly: true
        selectByMouse: true
        text: !view.receiving && view.session ? view.session.code : ""
    }

    Label {
        Layout.fillWidth: true
        visible: text.length > 0
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        text: !view.receiving && view.session ? view.session.localEndpoints.join("\n") : ""
    }

    Label {
        Layout.fillWidth: true
        visible: !!view.session
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        text: {
            switch (view.phase) {
            case "connecting": return qsTr("Connecting…")
            case "waiting": return qsTr("Give this code to the recipient.")
            case "awaiting_offer": return qsTr("Waiting for files…")
            case "awaiting_decision": return qsTr("Waiting for the recipient…")
            case "offered": return qsTr("%n items · %1 bytes", "", view.session.manifest.items.length).arg(view.session.totalBytes)
            case "accepting": return qsTr("Preparing destination…")
            case "sending": return qsTr("Sending…")
            case "receiving": return qsTr("Receiving…")
            case "awaiting_done": return qsTr("Verifying files…")
            case "finished": return qsTr("Transfer complete")
            case "rejected": return qsTr("Transfer declined")
            case "cancelled": return qsTr("Transfer cancelled")
            case "failed": return qsTr("Transfer failed (%1)").arg(view.session.error)
            default: return ""
            }
        }
    }

    Label {
        Layout.fillWidth: true
        visible: view.phase === "offered"
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
        text: visible ? view.session.manifest.items.map(item => item.path).join("\n") : ""
    }

    Maui.TextField {
        id: destination
        Layout.fillWidth: true
        visible: view.phase === "offered"
        placeholderText: qsTr("Destination folder (absolute path)")
    }

    RowLayout {
        Layout.fillWidth: true
        visible: view.phase === "offered"

        Button {
            Layout.fillWidth: true
            text: qsTr("Decline")
            onClicked: view.session.reject()
        }

        Button {
            Layout.fillWidth: true
            text: qsTr("Accept")
            enabled: view.registry.localUrl(destination.text).toString().length > 0
            onClicked: view.session.accept(view.registry.localUrl(destination.text))
        }
    }

    ProgressBar {
        Layout.fillWidth: true
        visible: view.phase === "sending" || view.phase === "receiving"
        to: view.session ? view.session.totalBytes : 0
        value: view.session ? (view.receiving ? view.session.bytesReceived : view.session.bytesSent) : 0
    }
}
