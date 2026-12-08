#include <QtTest>

#include <QJsonObject>
#include <QTemporaryDir>
#include <QUrl>

#include "mediascheme.h"
#include "renderhost.h"
#include "testrunner.h"

// Suite for src/mediascheme.h: the URL a local video is given to the renderer
// page under, and what the handler behind that URL agrees to serve.

class MediaSchemeTest : public QObject {
    Q_OBJECT

private:
    static QString touch(const QTemporaryDir &dir, const QString &name) {
        const QString path = dir.filePath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly))
            return {};
        file.write("not really a video");
        return path;
    }

private slots:
    void rewritesOnlyLocalVideoFiles() {
        QCOMPARE(MediaScheme::urlForFile(QStringLiteral("file:///tmp/clip.mp4")),
                 QStringLiteral("omapresent-media:///tmp/clip.mp4"));
        // Spaces and the other two suffixes of spec §4.8, any case.
        QCOMPARE(MediaScheme::urlForFile(
                     QStringLiteral("file:///Users/j/Lead%20Gen/Eric%20-%2021/a%20b.MOV")),
                 QStringLiteral("omapresent-media:///Users/j/Lead%20Gen/Eric%20-%2021/a%20b.MOV"));
        QCOMPARE(MediaScheme::urlForFile(QStringLiteral("file:///tmp/clip.webm")),
                 QStringLiteral("omapresent-media:///tmp/clip.webm"));

        for (const QString &untouched : {
                 QStringLiteral("file:///tmp/figure.png"),
                 QStringLiteral("https://cdn.example.com/clip.mp4"),
                 QStringLiteral("data:image/png;base64,AAAA"),
                 QString()}) {
            QCOMPARE(MediaScheme::urlForFile(untouched), untouched);
        }
    }

    void resolvesARequestBackToTheFile() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath(QStringLiteral("Lead Gen/Eric - 21")));
        const QString video = touch(dir, QStringLiteral("Lead Gen/Eric - 21/my clip.mp4"));
        QVERIFY(!video.isEmpty());

        const QString url = MediaScheme::urlForFile(QUrl::fromLocalFile(video).toString());
        QVERIFY(url.startsWith(QStringLiteral("omapresent-media:///")));
        QCOMPARE(MediaScheme::localPathFor(QUrl(url)), QFileInfo(video).absoluteFilePath());
    }

    void refusesWhatIsNotAnExistingVideo() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString notes = touch(dir, QStringLiteral("notes.txt"));
        const QString video = touch(dir, QStringLiteral("clip.mp4"));
        const QString base = QStringLiteral("omapresent-media://");

        // Not a video, not there, a directory, another scheme, a host.
        QVERIFY(MediaScheme::localPathFor(QUrl(base + notes)).isEmpty());
        QVERIFY(MediaScheme::localPathFor(QUrl(base + dir.filePath("gone.mp4"))).isEmpty());
        QVERIFY(QDir(dir.path()).mkdir(QStringLiteral("folder.mp4")));
        QVERIFY(MediaScheme::localPathFor(QUrl(base + dir.filePath("folder.mp4"))).isEmpty());
        QVERIFY(MediaScheme::localPathFor(QUrl::fromLocalFile(video)).isEmpty());
        QVERIFY(MediaScheme::localPathFor(
                    QUrl(QStringLiteral("omapresent-media://example.com") + video)).isEmpty());
        // A video-looking query on a non-video path does not count.
        QVERIFY(MediaScheme::localPathFor(QUrl(base + notes + QStringLiteral("?x=a.mp4"))).isEmpty());
        QVERIFY(!MediaScheme::localPathFor(QUrl(base + video)).isEmpty());
    }

    void namesTheContentType() {
        QCOMPARE(MediaScheme::contentTypeFor(QStringLiteral("/a/b.MP4")), QByteArray("video/mp4"));
        QCOMPARE(MediaScheme::contentTypeFor(QStringLiteral("/a/b.webm")), QByteArray("video/webm"));
        QCOMPARE(MediaScheme::contentTypeFor(QStringLiteral("/a/b.mov")),
                 QByteArray("video/quicktime"));
    }

    void theDeckForAWindowCarriesMediaUrlsNotFileUrls() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString video = touch(dir, QStringLiteral("clip.mp4"));
        const QString fileUrl = QUrl::fromLocalFile(video).toString();
        const QString mediaUrl = MediaScheme::urlForFile(fileUrl);

        const QJsonObject media{{QStringLiteral("clip.mp4"),
                                 QJsonObject{{QStringLiteral("cachedFile"), fileUrl},
                                             {QStringLiteral("status"), QStringLiteral("cached")}}}};
        // `![[clip.mp4]]` reaches the page through the asset map.
        const QJsonObject assets{{QStringLiteral("clip.mp4"), fileUrl}};

        for (const QString &mode : {QStringLiteral("preview"), QStringLiteral("audience")}) {
            const QJsonObject deck = RenderHost::composeDeck(mode, QJsonObject(), assets, media,
                                                             QJsonObject(), QString(), 1.0);
            QCOMPARE(deck.value("media").toObject().value("clip.mp4").toObject()
                         .value("cachedFile").toString(), mediaUrl);
            QCOMPARE(deck.value("assets").toObject().value("clip.mp4").toString(), mediaUrl);
        }

        // A published bundle is not this app's page; it keeps what it was given.
        const QJsonObject web = RenderHost::composeDeck(QStringLiteral("web"), QJsonObject(),
                                                        assets, media, QJsonObject(), QString(),
                                                        1.0);
        QCOMPARE(web.value("media").toObject().value("clip.mp4").toObject()
                     .value("cachedFile").toString(), fileUrl);
    }
};

OMAPRESENT_TEST_SUITE(MediaSchemeTest)
#include "tst_mediascheme.moc"
