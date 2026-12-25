import QtQuick
import QtQuick.Controls
import QtQuick.Effects
import QtQuick.Layouts
import org.mauikit.controls as Maui
import org.mauikit.share

Drawer {
    id: sheet

    property bool localOnly: false
    property string title: qsTr("Share")
    property var storageSession: null
    property var uploadFile: null
    property var openFolder: folder => Qt.openUrlExternally(folder)
    property string peerId: ""
    property int folderRequest: 0
    property var writableFolders: []
    readonly property var nearby: storageSession && storageSession.enabled && uploadFile && selection.uploadUrl
        ? storageSession.devices.filter(device => device.connected || device.discovered) : []
    readonly property var peer: nearby.find(device => device.id === peerId)
    readonly property var applications: registry.destinations.filter(app => app.id !== "email")
    readonly property var mail: registry.destinations.find(app => app.id === "email")
    readonly property var fling: registry.providers.find(provider => provider.id === "direct-send")
    readonly property var quickActions: {
        const actions = []
        if (canSend)
            actions.push({id: "direct-send", icon: "fling", title: fling.title})
        if (mail)
            actions.push({id: "email", icon: "mail-send", title: qsTr("Email"), hint: mail.title})
        return actions
    }
    property var pendingTransfer: null
    readonly property var selection: registry.preview
    readonly property bool canSend: !!fling

    parent: Overlay.overlay
    edge: Qt.BottomEdge
    modal: true
    interactive: visible
    width: parent ? Math.min(parent.width, Maui.Style.units.gridUnit * 32) : implicitWidth
    x: parent ? (parent.width - width) / 2 : 0
    height: Math.min(parent ? parent.height * 0.9 : implicitHeight, implicitHeight)
    implicitHeight: body.implicitHeight + topPadding + bottomPadding

    readonly property ShareRegistry registry: ShareRegistry {
        onCompleted: sheet.close()
        onFailed: reason => message.text = reason
        onDirectRequested: request => {
            sheet.pendingTransfer = request
            sheet.close()
        }
    }
    readonly property DirectSendView direct: DirectSendView {
        parent: sheet.parent
        localOnly: sheet.localOnly
        registry: sheet.registry
        openFolder: sheet.openFolder
    }

    function clearDevice() {
        peerId = ""
        folderRequest = 0
        writableFolders = []
    }

    function chooseDevice(device) {
        clearDevice()
        message.text = ""
        peerId = device.id
        if (device.connected)
            listFolders()
        else if (!device.connecting && !storageSession.connectDevice(device.id, "", 0))
            deviceError()
    }

    function deviceError() {
        clearDevice()
        message.text = qsTr("Could not access this device.")
    }

    function listFolders() {
        folderRequest = storageSession.list(peerId, "", "", 0)
        if (!folderRequest)
            deviceError()
    }

    readonly property Connections deviceEvents: Connections {
        target: sheet.storageSession
        function onDevicesChanged() {
            if (!sheet.peerId)
                return
            const device = sheet.storageSession.devices.find(item => item.id === sheet.peerId)
            if (!device || (!device.connected && !device.connecting))
                sheet.deviceError()
            else if (device.connected && !sheet.folderRequest && !sheet.writableFolders.length)
                sheet.listFolders()
        }
        function onConnectionFailed(id) {
            if (id === sheet.peerId)
                sheet.deviceError()
        }
        function onRequestFinished(id, result) {
            if (!sheet.folderRequest || sheet.folderRequest !== id)
                return
            sheet.folderRequest = 0
            if (result.error) {
                sheet.deviceError()
                return
            }
            sheet.writableFolders = result.items.filter(folder => folder.writable)
            if (!sheet.writableFolders.length) {
                sheet.clearDevice()
                message.text = qsTr("This device has no writable shared folders.")
            }
        }
    }

    function shareFiles(urls, targetApp = "") {
        clearDevice()
        message.text = ""
        registry.shareFiles(urls, targetApp)
        registry.refreshMailApplication()
        open()
    }

    function shareText(text, title = "") {
        clearDevice()
        message.text = ""
        registry.shareText(text, title)
        registry.refreshMailApplication()
        open()
    }

    function receiveDirect() {
        if (!visible) {
            direct.receive()
            return
        }
        pendingTransfer = { receive: true }
        close()
    }

    onClosed: {
        clearDevice()
        const request = pendingTransfer
        pendingTransfer = null
        if (request) {
            if (request.receive)
                direct.receive()
            else
                direct.send(request)
        }
    }

    // A bottom drawer sizes its dimmer to the drawer width, even on wide windows.
    Overlay.modal: Item {
        id: shade
        transform: Scale {
            origin.x: shade.width / 2
            xScale: shade.width > 0 && sheet.parent ? sheet.parent.width / shade.width : 1
        }
        Rectangle {
            anchors.fill: parent
            color: Maui.Theme.backgroundColor
            opacity: 0.8
            radius: Maui.Style.radiusV
            Behavior on color { Maui.ColorTransition {} }
        }
    }

    background: Maui.ShadowedRectangle {
        color: Maui.Theme.backgroundColor
        corners.topLeftRadius: Maui.Style.radiusV
        corners.topRightRadius: Maui.Style.radiusV
        layer.enabled: GraphicsInfo.api !== GraphicsInfo.Software && !sheet.Maui.Controls.flat
        layer.effect: MultiEffect {
            autoPaddingEnabled: true
            shadowEnabled: true
            shadowColor: "#80000000"
        }
    }

    contentItem: ColumnLayout {
        id: body
        spacing: Maui.Style.space.small

        Rectangle {
            Layout.alignment: Qt.AlignHCenter
            Layout.topMargin: Maui.Style.space.small
            implicitWidth: Maui.Style.iconSizes.big
            implicitHeight: Maui.Style.space.tiny
            radius: height / 2
            color: sheet.palette.disabled.text
        }

        Maui.SectionHeader {
            Layout.fillWidth: true
            text1: sheet.title
            text2: !sheet.selection.count ? "" : sheet.selection.size !== undefined
                ? qsTr("%n file(s)", "", sheet.selection.count)
                : qsTr("%n item(s)", "", sheet.selection.count)
        }

        Maui.ScrollColumn {
            Layout.fillWidth: true
            Layout.fillHeight: true
            spacing: Maui.Style.space.medium

            Maui.FlexSectionItem {
                flat: false
                padding: Maui.Style.contentMargins
                Layout.fillWidth: true
                iconSource: sheet.selection.icon
                imageSource: sheet.selection.thumbnail || ""
                iconSizeHint: Maui.Style.iconSizes.big
                template.imageSizeHint: Maui.Style.iconSizes.big
                label1.textFormat: Text.PlainText
                label1.text: sheet.selection.name || ""
                label1.font.bold: true
                label2.textFormat: Text.PlainText
                label2.text: {
                    const parts = []
                    if (sheet.selection.type)
                        parts.push(sheet.selection.type)
                    if (sheet.selection.size !== undefined)
                        parts.push(Qt.locale().formattedDataSize(sheet.selection.size))
                    return parts.join(" · ")
                }
            }

            GridLayout {
                Layout.alignment: Qt.AlignHCenter
                visible: actions.count > 0
                columns: actions.count === 2 && actions.itemAt(0) && actions.itemAt(1)
                    && actions.itemAt(0).implicitWidth + actions.itemAt(1).implicitWidth + columnSpacing <= parent.width ? 2 : 1
                columnSpacing: Maui.Style.space.small
                rowSpacing: Maui.Style.space.small
                Repeater {
                    id: actions
                    model: sheet.quickActions
                    Button {
                        required property var modelData
                        Layout.alignment: Qt.AlignHCenter
                        text: modelData.title
                        icon.name: modelData.icon
                        icon.width: Maui.Style.iconSizes.small
                        icon.height: Maui.Style.iconSizes.small
                        display: AbstractButton.TextBesideIcon
                        ToolTip.text: modelData.hint || text
                        ToolTip.visible: hovered || visualFocus
                        onClicked: sheet.registry.execute(modelData.id)
                    }
                }
            }

            Repeater {
                model: [
                    { title: qsTr("Nearby devices"), devices: true, entries: sheet.nearby },
                    { title: qsTr("Share with"), devices: false, entries: sheet.applications }
                ]
                ColumnLayout {
                    id: section
                    required property var modelData
                    Layout.fillWidth: true
                    visible: modelData.entries.length > 0
                    spacing: Maui.Style.space.medium

                    Maui.Separator { Layout.fillWidth: true }

                    Maui.SectionHeader {
                        Layout.fillWidth: true
                        text1: section.modelData.title
                    }

                    GridLayout {
                        id: grid
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignLeft
                        Layout.maximumWidth: tiles.count * cellWidth + Math.max(0, tiles.count - 1) * columnSpacing
                        readonly property real cellWidth: Maui.Style.units.gridUnit * 6
                        columns: Math.max(1, Math.floor((width + columnSpacing) / (cellWidth + columnSpacing)))
                        columnSpacing: Maui.Style.space.small
                        rowSpacing: Maui.Style.space.small

                        Repeater {
                            id: tiles
                            model: section.modelData.entries
                            Maui.GridBrowserDelegate {
                                id: tile
                                required property var modelData
                                Layout.fillWidth: true
                                Layout.preferredWidth: grid.cellWidth
                                Layout.preferredHeight: Maui.Style.iconSizes.huge + label1.implicitHeight + Maui.Style.contentMargins * 2
                                flat: true
                                label1.text: section.modelData.devices ? modelData.name : modelData.title
                                label1.textFormat: Text.PlainText
                                template.iconComponent: Item {
                                    Rectangle {
                                        anchors.centerIn: parent
                                        width: Math.min(parent.width, parent.height, Maui.Style.iconSizes.huge)
                                        height: width
                                        radius: width / 2
                                        color: Maui.Theme.alternateBackgroundColor
                                        Maui.IconItem {
                                            anchors.centerIn: parent
                                            iconSource: section.modelData.devices ? "computer" : tile.modelData.iconName
                                            iconSizeHint: Maui.Style.iconSizes.big
                                        }
                                    }
                                }
                                onClicked: {
                                    message.text = ""
                                    if (section.modelData.devices)
                                        sheet.chooseDevice(modelData)
                                    else
                                        sheet.registry.execute(modelData.id)
                                }
                            }
                        }
                    }

                    Label {
                        Layout.fillWidth: true
                        visible: section.modelData.devices && !!sheet.peer
                        textFormat: Text.PlainText
                        text: !sheet.peer ? "" : sheet.writableFolders.length
                            ? qsTr("Send to %1").arg(sheet.peer.name) : qsTr("Connecting…")
                    }

                    Repeater {
                        model: section.modelData.devices ? sheet.writableFolders : []
                        Maui.FlexSectionItem {
                            id: folder
                            required property var modelData
                            Layout.fillWidth: true
                            iconSource: "folder"
                            label1.text: modelData.name
                            label1.textFormat: Text.PlainText
                            Button {
                                text: qsTr("Send")
                                onClicked: {
                                    if (sheet.peer && sheet.peer.connected && sheet.uploadFile(sheet.peerId, folder.modelData.name, sheet.selection.uploadUrl))
                                        sheet.close()
                                    else
                                        sheet.deviceError()
                                }
                            }
                        }
                    }
                }
            }

            Label {
                Layout.fillWidth: true
                visible: !sheet.quickActions.length && !sheet.nearby.length && !sheet.registry.queryingMail && !sheet.applications.length && !message.text
                text: qsTr("No compatible sharing apps found.")
                wrapMode: Text.WordWrap
                verticalAlignment: Text.AlignTop
            }

            Label {
                id: message
                Layout.fillWidth: true
                visible: text.length > 0
                textFormat: Text.PlainText
                wrapMode: Text.Wrap
                verticalAlignment: Text.AlignTop
            }
        }
    }
}
