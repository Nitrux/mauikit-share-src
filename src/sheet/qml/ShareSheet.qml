import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import org.mauikit.controls as Maui
import org.mauikit.share

Maui.PopupPage {
    id: sheet

    property url relayUrl
    property bool localOnly: false
    readonly property ShareRegistry registry: ShareRegistry {
        onCompleted: sheet.close()
        onFailed: reason => message.text = reason
        onDirectRequested: request => {
            sheet.close()
            direct.send(request)
        }
    }
    readonly property DirectSendView direct: DirectSendView {
        parent: sheet.parent
        relayUrl: sheet.relayUrl
        localOnly: sheet.localOnly
        registry: sheet.registry
    }

    function shareFiles(urls, targetApp = "") {
        message.text = ""
        registry.shareFiles(urls, targetApp)
        open()
    }

    function shareText(text, title = "") {
        message.text = ""
        registry.shareText(text, title)
        open()
    }

    function receiveDirect() {
        close()
        direct.receive()
    }

    title: registry.applications.length ? qsTr("Open With") : qsTr("Share")

    Repeater {
        model: sheet.registry.applications.length ? [] : sheet.registry.providers

        Maui.ListBrowserDelegate {
            required property var modelData
            Layout.fillWidth: true
            label1.text: modelData.title
            iconSource: modelData.iconName
            onClicked: {
                message.text = ""
                sheet.registry.execute(modelData.id)
            }
        }
    }

    Repeater {
        model: sheet.registry.applications

        Maui.ListBrowserDelegate {
            required property int index
            required property var modelData
            Layout.fillWidth: true
            label1.text: modelData.title
            label1.textFormat: Text.PlainText
            iconSource: modelData.iconName
            onClicked: sheet.registry.openApplication(index)
        }
    }

    Label {
        id: message
        Layout.fillWidth: true
        visible: text.length > 0
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }
}
