#include <linuxproviders_p.h>
#include <QtTest>
#include <QTranslator>
#include <QScopeGuard>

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
    void embeddedCatalogs()
    {
        for (const auto &locale : {"de", "en", "es", "fr", "it", "pt_BR", "zh_CN"}) {
            QTranslator catalog;
            QVERIFY2(catalog.load(u":/tolktolk/8938e62ed3154597/messages_%1.qm"_s.arg(QString::fromLatin1(locale))), locale);
            QVERIFY2(!catalog.translate("ShareSheet", "Nearby devices").isEmpty(), locale);
            QVERIFY2(!catalog.translate("DirectSendView", "Invitation ready").isEmpty(), locale);
            QVERIFY2(!catalog.translate("DirectSendView", "Destination folder").isEmpty(), locale);
            QVERIFY2(!catalog.translate("DirectSendView", "Direct sharing may be available. Connection unverified.").isEmpty(), locale);
            const auto stats = catalog.translate("DirectSendView", "%1/s · %2 left");
            QVERIFY2(stats.contains(u"%1") && stats.contains(u"%2"), locale);
        }
    }

    void filtering()
    {
        ShareRegistry registry;
        QVERIFY(registry.providers().isEmpty());
        registry.shareText(u"text"_s);
        QCOMPARE(ids(registry), QStringList({u"copy-text"_s, u"email"_s}));
        registry.shareFiles({first});
        QCOMPARE(ids(registry), QStringList({u"direct-send"_s, u"copy-path"_s, u"email"_s, u"open-with"_s}));
        registry.shareFiles({QUrl(u"https://example.org/file"_s)});
        auto linkProviders = ids(registry);
        linkProviders.removeAll(u"telegram-desktop"_s);
        QCOMPARE(linkProviders, QStringList({u"copy-path"_s, u"email"_s}));
        QSignalSpy failed(&registry, &ShareRegistry::failed);
        registry.execute(u"direct-send"_s);
        QCOMPARE(failed.count(), 1);
    }

    void destinations()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QFile file(dir.filePath(u"a #file.png"_s));
        QVERIFY(file.open(QIODevice::WriteOnly));
        QCOMPARE(file.write("test"), 4);
        file.close();
        const auto url = QUrl::fromLocalFile(file.fileName());
        const auto folder = QUrl::fromLocalFile(dir.path());
        ShareRegistry registry;
        registry.shareFiles({url});
        QCOMPARE(registry.preview().value(u"thumbnail"_s).toString(), url.toString(QUrl::FullyEncoded));
        QCOMPARE(registry.preview().value(u"size"_s).toLongLong(), 4);
        ShareRequest request;
        request.files = {url, url};
        registry.setRequest(request);
        QCOMPARE(registry.preview().value(u"count"_s).toInt(), 2);
        QCOMPARE(registry.preview().value(u"size"_s).toLongLong(), 8);
        QCOMPARE(telegramArguments(request), QStringList({u"-sendpath"_s, file.fileName(), file.fileName()}));
        request.files.append(folder);
        registry.setRequest(request);
        QVERIFY(!canAttach(request));
        QVERIFY(telegramArguments(request).isEmpty());
        QVERIFY(registry.destinations().isEmpty());
        QVERIFY(!registry.preview().contains(u"size"_s));
        request.files.clear();
        request.text = u"https://example.org/?x=1&y=2"_s;
        QCOMPARE(telegramArguments(request).last(), u"tg://msg_url?url=https%3A%2F%2Fexample.org%2F%3Fx%3D1%26y%3D2"_s);
        registry.shareText(u"plain text"_s);
        CustomProvider custom;
        QVERIFY(registry.registerProvider(&custom));
        QCOMPARE(registry.destinations().size(), 1);
        QCOMPARE(registry.destinations().first().toMap().value(u"id"_s).toString(), custom.id());
        QVERIFY(!registry.preview().contains(u"thumbnail"_s));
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

    void mailHandlers()
    {
        QTemporaryDir data;
        QVERIFY(data.isValid());
        const auto original = qgetenv("XDG_DATA_HOME");
        const auto restore = qScopeGuard([original] {
            if (original.isNull())
                qunsetenv("XDG_DATA_HOME");
            else
                qputenv("XDG_DATA_HOME", original);
        });
        qputenv("XDG_DATA_HOME", data.path().toUtf8());
        QVERIFY(QDir(data.path()).mkdir(u"applications"_s));
        const auto id = u"mauikit-test-mail.desktop"_s;
        QFile file(data.filePath(u"applications/"_s + id));
        const auto handler = [&](const QByteArray &categories) {
            if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
                return QVariantMap{};
            file.write("[Desktop Entry]\nType=Application\nName=Example\nExec=true %u\n"
                       "MimeType=x-scheme-handler/mailto;\nCategories=" + categories + "\n");
            file.close();
            return mailApplication(id);
        };
        QVERIFY(handler("Network;WebBrowser;").isEmpty());
        QVERIFY(handler("Network;WebBrowser;Email;").isEmpty());
        QCOMPARE(handler("Network;Email;").value(u"title"_s).toString(), u"Example"_s);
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
