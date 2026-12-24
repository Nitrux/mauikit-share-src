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
            "                ShareSheet { id: sheet }\n"
            "                readonly property int count: sheet.registry.providers.length\n"
            "                function textRequest() { sheet.shareText(\"example\") }\n"
            "                function fileRequest() { sheet.shareFiles([\"file:///tmp/example\"]) }\n"
            "                function receive() { sheet.receiveDirect() }\n"
            "            }\n"
            "        ", QUrl());
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        std::unique_ptr<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(window.get(), "textRequest"));
        QCOMPARE(window->property("count").toInt(), 2);
        QVERIFY(QMetaObject::invokeMethod(window.get(), "fileRequest"));
        QCOMPARE(window->property("count").toInt(), 4);
        QVERIFY(QMetaObject::invokeMethod(window.get(), "receive"));
    }
};

QTEST_MAIN(SheetQmlTest)
#include "sheetqmltest.moc"
