#include <linuxproviders_p.h>
#include <QtTest>

using namespace MauiKit::Share;
using namespace Qt::StringLiterals;

namespace {
class CustomProvider final : public ShareProvider
{
public:
    CustomProvider() : ShareProvider(u"custom"_s, u"Custom"_s, u"edit-copy"_s, 200) {}
    bool supports(const ShareRequest &request) const override { return !request.text.isEmpty(); }
    void execute(const ShareRequest &request) override
    {
        received = request.text;
        Q_EMIT completed();
    }
    QString received;
};

QStringList ids(const ShareRegistry &registry)
{
    QStringList result;
    const auto providers = registry.providers();
    for (auto *provider : providers)
        result.append(provider->id());
    return result;
}
}

class ProviderTest : public QObject
{
    Q_OBJECT
private:
    const QUrl first = QUrl::fromLocalFile(u"/tmp/a file;$(example).txt"_s);
    const QUrl second = QUrl::fromLocalFile(u"/tmp/another #file.txt"_s);

private slots:
    void filtering()
    {
        ShareRegistry registry;
        QVERIFY(registry.providers().isEmpty());
        registry.shareText(u"text"_s);
        QCOMPARE(ids(registry), QStringList({u"copy-text"_s, u"email"_s}));
        registry.shareFiles({first});
        QCOMPARE(ids(registry), QStringList({u"direct-send"_s, u"copy-path"_s, u"email"_s, u"open-with"_s}));
        registry.shareFiles({QUrl(u"https://example.org/file"_s)});
        QCOMPARE(ids(registry), QStringList({u"copy-path"_s, u"email"_s}));
        QSignalSpy failed(&registry, &ShareRegistry::failed);
        registry.execute(u"direct-send"_s);
        QCOMPARE(failed.count(), 1);
    }

    void direct()
    {
        ShareRegistry registry;
        QSignalSpy request(&registry, &ShareRegistry::directRequested);
        registry.shareFiles({first}, u"app"_s);
        registry.execute(u"direct-send"_s);
        QCOMPARE(request.size(), 1);
        const auto values = request.first().first().toMap();
        QCOMPARE(values.value(u"files"_s).value<QList<QUrl>>(), QList<QUrl>{first});
        QCOMPARE(values.value(u"targetApp"_s).toString(), u"app"_s);
    }

    void registration()
    {
        ShareRegistry registry;
        registry.shareText(u"sample"_s);
        {
            CustomProvider custom, duplicate;
            QVERIFY(registry.registerProvider(&custom));
            QVERIFY(!registry.registerProvider(&duplicate));
            QCOMPARE(ids(registry).first(), u"custom"_s);
            QSignalSpy complete(&registry, &ShareRegistry::completed);
            registry.execute(u"custom"_s);
            QCOMPARE(complete.size(), 1);
            QCOMPARE(custom.received, u"sample"_s);
        }
        QVERIFY(!ids(registry).contains(u"custom"_s));
    }

    void email()
    {
        ShareRequest request;
        request.files = {first, second};
        request.title = u"subject 'one' & two"_s;
        request.text = u"line one\n--attach $(example)"_s;
        const QStringList expected{u"--attach"_s, first.toLocalFile(), u"--attach"_s, second.toLocalFile(),
                                   u"--subject"_s, request.title, u"--body"_s, request.text};
        QCOMPARE(emailArguments(request), expected);
    }

    void exec()
    {
        ShareRequest request;
        request.files = {first, second};
        const auto commands = [&](const QString &line) {
            return desktopCommands(line, request, u"Viewer"_s, u"image"_s, u"/tmp/view.desktop"_s);
        };
        const auto batch = commands(uR"("/opt/My App" --label "hello world" %F %% %c %i %k)"_s);
        QCOMPARE(batch.size(), 1);
        const QStringList expected{u"/opt/My App"_s, u"--label"_s, u"hello world"_s, first.toLocalFile(),
                                   second.toLocalFile(), u"%"_s, u"Viewer"_s, u"--icon"_s, u"image"_s,
                                   u"/tmp/view.desktop"_s};
        QCOMPARE(batch.first(), expected);
        const auto single = commands(u"app %f"_s);
        QCOMPARE(single.size(), 2);
        QCOMPARE(single.last().last(), second.toLocalFile());
        const auto urls = commands(u"app %U"_s);
        QCOMPARE(urls.size(), 1);
        QCOMPARE(urls.first().last(), second.toString(QUrl::FullyEncoded));
        const auto url = commands(u"app %u"_s);
        QCOMPARE(url.size(), 2);
        QCOMPARE(url.first().last(), first.toString(QUrl::FullyEncoded));
        QVERIFY(commands(u"app %F %u"_s).isEmpty());
        QVERIFY(commands(u"app %x"_s).isEmpty());
        QVERIFY(commands(u"app \"unfinished %f"_s).isEmpty());
        QVERIFY(commands(u"/bin/sh -c %f"_s).isEmpty());
    }
};

QTEST_GUILESS_MAIN(ProviderTest)
#include "providertest.moc"
