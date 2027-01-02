#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>
#include <memory>

class SheetQmlTest : public QObject
{
    Q_OBJECT
private slots:
    void nearbyRequest()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(
            "import QtQuick\n"
            "import org.mauikit.share\n"
            "Window {\n"
            "    visible: true\n"
            "    property bool selected: false\n"
            "    QtObject {\n"
            "        id: testDiscovery\n"
            "        property var devices: []\n"
            "        signal transferRequested(var request)\n"
            "    }\n"
            "    ShareSheet { id: sheet; discovery: testDiscovery; canReceiveNearby: () => selected }\n"
            "    function request() { testDiscovery.transferRequested({temporaryId: 'abcdef', deviceId: '',"
            " name: '', code: '', endpoint: '192.168.1.10:40824'}) }\n"
            "    readonly property bool visibleRequest: sheet.direct.visible && sheet.direct.receiving\n"
            "    readonly property bool pending: !!sheet.direct.incoming && !sheet.direct.session\n"
            "    function dismiss() { sheet.direct.close() }\n"
            "}", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "request"));
        QVERIFY(!window->property("visibleRequest").toBool());
        QVERIFY(window->setProperty("selected", true));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "request"));
        QTRY_VERIFY(window->property("visibleRequest").toBool());
        QVERIFY(window->property("pending").toBool());
        QVERIFY(QMetaObject::invokeMethod(window.get(), "dismiss"));
        QTRY_VERIFY(!window->property("pending").toBool());
    }

    void localPairingCode()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(
            "import QtQuick\n"
            "import org.mauikit.share\n"
            "Window {\n"
            "    visible: true\n"
            "    ShareSheet { id: sheet; localOnly: true }\n"
            "    readonly property string code: sheet.direct.session ? sheet.direct.session.code : ''\n"
            "    function send() { sheet.direct.send({files: ['file:///tmp/example.txt'], targetApp: ''}) }\n"
            "    function dismiss() { sheet.direct.close() }\n"
            "}", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "send"));
        QTRY_VERIFY(!window->property("code").toString().isEmpty());
        QVERIFY(QMetaObject::invokeMethod(window.get(), "dismiss"));
        QTRY_VERIFY(window->property("code").toString().isEmpty());
    }

    void requests()
    {
        QQmlEngine engine;
        QQmlComponent component(&engine);
        component.setData(
            "\n"
            "            import QtQuick\n"
            "            import org.mauikit.share\n"
            "\n"
            "            Window {\n"
            "                visible: true\n"
            "                property int watches: 0\n"
            "                property int releases: 0\n"
            "                Component { id: notice; Item {\n"
            "                    Component.onCompleted: ++watches\n"
            "                    Component.onDestruction: ++releases\n"
            "                } }\n"
            "                ShareSheet { id: sheet; Component.onCompleted: direct.localNetworkNotice = notice }\n"
            "                readonly property bool online: sheet.direct.internet\n"
            "                function internet() { sheet.direct.networkModes.actions[1].checked = true }\n"
            "                function local() { sheet.direct.networkModes.actions[0].checked = true }\n"
            "                readonly property bool canSend: sheet.canSend\n"
            "                readonly property bool hasLocalSend: sheet.quickActions.some(item => item.id === 'localsend')\n"
            "                readonly property bool installed: sheet.registry.localSendAvailable\n"
            "                readonly property bool ready: sheet.opened && sheet.edge === Qt.BottomEdge\n"
            "                readonly property bool receiving: !sheet.visible && sheet.direct.visible && sheet.direct.receiving\n"
            "                readonly property string previewName: sheet.selection.name || \"\"\n"
            "                function textRequest() { sheet.shareText(\"example\") }\n"
            "                function fileRequest() { sheet.shareFiles([\"file:///tmp/example.txt\"]) }\n"
            "                function receive() { sheet.receiveDirect() }\n"
            "                function dismiss() { sheet.direct.close() }\n"
            "            }\n"
            "        ", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "textRequest"));
        QTRY_VERIFY(window->property("ready").toBool());
        QVERIFY(!window->property("canSend").toBool());
        QVERIFY(!window->property("hasLocalSend").toBool());
        QCOMPARE(window->property("previewName").toString(), QStringLiteral("example"));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "fileRequest"));
        QVERIFY(window->property("canSend").toBool());
        QCOMPARE(window->property("hasLocalSend").toBool(), window->property("installed").toBool());
        QCOMPARE(window->property("previewName").toString(), QStringLiteral("example.txt"));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "receive"));
        QTRY_VERIFY(window->property("receiving").toBool());
        QTRY_COMPARE(window->property("watches").toInt(), 1);
        QVERIFY(QMetaObject::invokeMethod(window.get(), "internet"));
        QVERIFY(window->property("online").toBool());
        QVERIFY(QMetaObject::invokeMethod(window.get(), "local"));
        QVERIFY(!window->property("online").toBool());
        QCOMPARE(window->property("watches").toInt(), 1);
        QCOMPARE(window->property("releases").toInt(), 0);
        QVERIFY(QMetaObject::invokeMethod(window.get(), "dismiss"));
        QTRY_VERIFY(!window->property("receiving").toBool());
        QTRY_COMPARE(window->property("releases").toInt(), 1);
        QVERIFY(QMetaObject::invokeMethod(window.get(), "textRequest"));
        QTRY_VERIFY(window->property("ready").toBool());
        QVERIFY(!window->property("canSend").toBool());
        QVERIFY(!window->property("hasLocalSend").toBool());
    }
};

QTEST_MAIN(SheetQmlTest)
#include "sheetqmltest.moc"
