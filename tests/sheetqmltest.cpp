#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QtTest>
#include <memory>

class SheetQmlTest : public QObject
{
    Q_OBJECT
private slots:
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
            "                ShareSheet { id: sheet }\n"
            "                readonly property bool canSend: sheet.canSend\n"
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
        QCOMPARE(window->property("previewName").toString(), QStringLiteral("example"));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "fileRequest"));
        QVERIFY(window->property("canSend").toBool());
        QCOMPARE(window->property("previewName").toString(), QStringLiteral("example.txt"));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "receive"));
        QTRY_VERIFY(window->property("receiving").toBool());
        QVERIFY(QMetaObject::invokeMethod(window.get(), "dismiss"));
        QTRY_VERIFY(!window->property("receiving").toBool());
        QVERIFY(QMetaObject::invokeMethod(window.get(), "textRequest"));
        QTRY_VERIFY(window->property("ready").toBool());
        QVERIFY(!window->property("canSend").toBool());
    }
};

QTEST_MAIN(SheetQmlTest)
#include "sheetqmltest.moc"
