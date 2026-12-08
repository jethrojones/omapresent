#include <QtTest>

#include "testrunner.h"
#include <QClipboard>
#include <QFont>
#include <QGuiApplication>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QPageLayout>
#include <QProcess>
#include <QProcessEnvironment>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QQuickStyle>
#include <QScreen>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>

#include <csignal>

#include "backend.h"
#include "markdownhighlighter.h"
#include "mediascheme.h"
#include "renderhost.h"

namespace {

class ScopedConfigHome {
public:
    explicit ScopedConfigHome(const QString &path)
        : wasSet(qEnvironmentVariableIsSet("XDG_CONFIG_HOME")),
          previous(qgetenv("XDG_CONFIG_HOME")) {
        qputenv("XDG_CONFIG_HOME", path.toUtf8());
    }

    ~ScopedConfigHome() {
        if (wasSet)
            qputenv("XDG_CONFIG_HOME", previous);
        else
            qunsetenv("XDG_CONFIG_HOME");
    }

private:
    bool wasSet;
    QByteArray previous;
};

class ScopedDataHome {
public:
    explicit ScopedDataHome(const QString &path)
        : wasSet(qEnvironmentVariableIsSet("XDG_DATA_HOME")),
          previous(qgetenv("XDG_DATA_HOME")) {
        qputenv("XDG_DATA_HOME", path.toUtf8());
    }

    ~ScopedDataHome() {
        if (wasSet)
            qputenv("XDG_DATA_HOME", previous);
        else
            qunsetenv("XDG_DATA_HOME");
    }

private:
    bool wasSet;
    QByteArray previous;
};

struct DomainHttpRequest {
    QByteArray method;
    QString path;
    QMap<QByteArray, QByteArray> headers;
    QByteArray body;
};

class DomainHttpServer {
public:
    DomainHttpServer() {
        QObject::connect(&server, &QTcpServer::newConnection, &server, [this] {
            while (QTcpSocket *socket = server.nextPendingConnection()) {
                buffers.insert(socket, {});
                QObject::connect(socket, &QTcpSocket::readyRead, socket,
                                 [this, socket] { readRequest(socket); });
                QObject::connect(socket, &QTcpSocket::disconnected, socket,
                                 [this, socket] {
                    buffers.remove(socket);
                    socket->deleteLater();
                });
            }
        });
    }

    bool listen() { return server.listen(QHostAddress::LocalHost, 0); }
    QString baseUrl() const {
        return QStringLiteral("http://127.0.0.1:%1").arg(server.serverPort());
    }

    int responseStatus = 200;
    QJsonObject response{
        {QStringLiteral("status"), QStringLiteral("pending")},
        {QStringLiteral("dns_instructions"), QJsonArray{
            QJsonObject{{QStringLiteral("type"), QStringLiteral("CNAME")},
                        {QStringLiteral("host"), QStringLiteral("decks")},
                        {QStringLiteral("value"), QStringLiteral("domains.here.now")}},
            QJsonObject{{QStringLiteral("type"), QStringLiteral("TXT")},
                        {QStringLiteral("host"), QStringLiteral("_here-now.decks")},
                        {QStringLiteral("value"), QStringLiteral("verify-123")}}}}};
    QList<DomainHttpRequest> requests;
    QString error;

private:
    void fail(const QString &message) {
        if (error.isEmpty())
            error = message;
    }

    void readRequest(QTcpSocket *socket) {
        QByteArray &buffer = buffers[socket];
        buffer += socket->readAll();
        const qsizetype headerEnd = buffer.indexOf("\r\n\r\n");
        if (headerEnd < 0)
            return;
        const QList<QByteArray> lines = buffer.left(headerEnd).split('\n');
        const QList<QByteArray> first = lines.value(0).trimmed().split(' ');
        if (first.size() < 2) {
            fail(QStringLiteral("The local domain server received a bad request line."));
            return;
        }
        QMap<QByteArray, QByteArray> headers;
        for (qsizetype index = 1; index < lines.size(); ++index) {
            const QByteArray line = lines.at(index).trimmed();
            const qsizetype colon = line.indexOf(':');
            if (colon > 0) {
                headers.insert(line.left(colon).trimmed().toLower(),
                               line.mid(colon + 1).trimmed());
            }
        }
        bool lengthOk = false;
        const qsizetype contentLength = headers.value(
            QByteArrayLiteral("content-length"), QByteArrayLiteral("0"))
                                                .toLongLong(&lengthOk);
        if (!lengthOk || contentLength < 0) {
            fail(QStringLiteral("The local domain server received a bad body length."));
            return;
        }
        const qsizetype total = headerEnd + 4 + contentLength;
        if (buffer.size() < total)
            return;

        const QUrl target(QString::fromUtf8(first.at(1)));
        requests.append({first.at(0), target.path(), headers,
                         buffer.mid(headerEnd + 4, contentLength)});
        buffer.remove(0, total);

        const QByteArray body = QJsonDocument(response).toJson(QJsonDocument::Compact);
        const QByteArray reason = responseStatus >= 200 && responseStatus < 300
            ? QByteArrayLiteral("OK") : QByteArrayLiteral("Forbidden");
        const QByteArray wire = QByteArrayLiteral("HTTP/1.1 ")
            + QByteArray::number(responseStatus) + ' ' + reason
            + QByteArrayLiteral("\r\nContent-Type: application/json\r\nContent-Length: ")
            + QByteArray::number(body.size())
            + QByteArrayLiteral("\r\nConnection: close\r\n\r\n") + body;
        socket->write(wire);
        socket->disconnectFromHost();
    }

    QTcpServer server;
    QHash<QTcpSocket *, QByteArray> buffers;
};

bool writePublishConfig(const QString &configHome, const QString &baseUrl) {
    const QString path = QDir(configHome).filePath(
        QStringLiteral("omapresent/publish.toml"));
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return false;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Text))
        return false;
    const QString contents = QStringLiteral(
        "# Keep the publish preferences intact.\n"
        "default = \"herenow\"\n\n"
        "[providers.herenow]\n"
        "type = \"herenow\"\n"
        "api_base = \"%1\"\n"
        "api_key = \"ui-domain-key\"\n"
        "access = \"restricted\"\n"
        "password = \"kept-secret\"\n"
        "mount_prefix = \"/talks\"\n").arg(baseUrl);
    return file.write(contents.toUtf8()) == contents.toUtf8().size();
}

} // namespace

class PresentCaptureBackend final : public Backend {
public:
    int launchedSlideIndex = -1;

protected:
    void startPresentation(int slideIndex) override {
        launchedSlideIndex = slideIndex;
    }
};

class OmapresentTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QVERIFY(m_settingsDirectory.isValid());
        QQuickStyle::setStyle(QStringLiteral("Material"));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope,
                           m_settingsDirectory.path());
    }

    void countsWords() {
        QCOMPARE(Backend::countWords(QStringLiteral("one two-three don't 42")), 4);
        QCOMPARE(Backend::countWords(QStringLiteral("你好 世界")), 2);
        QCOMPARE(Backend::countWords(QString()), 0);
    }

    void normalizesLinks() {
        QCOMPARE(Backend::normalizedLinkUrl(QStringLiteral("www.example.com/path")),
                 QStringLiteral("https://www.example.com/path"));
        QCOMPARE(Backend::normalizedLinkUrl(QStringLiteral("mailto:writer@example.com")),
                 QStringLiteral("mailto:writer@example.com"));
        QVERIFY(Backend::normalizedLinkUrl(QStringLiteral("example.com")).isEmpty());
        QVERIFY(Backend::normalizedLinkUrl(QStringLiteral("file:///tmp/private")).isEmpty());
    }

    void suggestsSafeNames() {
        QCOMPARE(Backend::suggestedFileName(QStringLiteral("My first draft\nBody")),
                 QStringLiteral("My first draft.md"));
        QCOMPARE(Backend::suggestedFileName(QStringLiteral("A/B")), QStringLiteral("A-B.md"));
        QCOMPARE(Backend::suggestedFileName(QString()), QStringLiteral("Untitled.md"));
        QCOMPARE(Backend::suggestedFileName(QStringLiteral("Already.md")),
                 QStringLiteral("Already.md"));
    }

    void findsInlineMarkdownRanges() {
        const auto markup = MarkdownHighlighter::inlineMarkup(
            QStringLiteral("**bold** and *italic* and [site](https://example.com)"));
        QCOMPARE(markup.size(), 3);
        QCOMPARE(markup.at(0).content.start, 2);
        QCOMPARE(markup.at(0).content.length, 4);
        QCOMPARE(markup.at(2).content.length, 4);
        QCOMPARE(markup.at(2).markers[0].length, 1);
    }

    void loadsCurrentOmarchyTheme() {
        QTemporaryDir homeDirectory;
        QVERIFY(homeDirectory.isValid());

        const QByteArray originalHome = qgetenv("HOME");
        struct HomeRestorer {
            QByteArray value;
            ~HomeRestorer() { qputenv("HOME", value); }
        } restoreHome{originalHome};
        QVERIFY(qputenv("HOME", homeDirectory.path().toUtf8()));

        const QString themeDirectory = homeDirectory.path()
            + QStringLiteral("/.local/state/omarchy/current/theme");
        QVERIFY(QDir().mkpath(themeDirectory));

        QFile colorsFile(themeDirectory + QStringLiteral("/colors.toml"));
        QVERIFY(colorsFile.open(QIODevice::WriteOnly | QIODevice::Text));
        const QByteArray palette(
            "mode = \"light\"\n"
            "accent = \"#112233\"\n"
            "selection = \"#445566\"\n"
            "background = \"#fefefe\"\n"
            "foreground = \"#101010\"\n");
        QCOMPARE(colorsFile.write(palette), qint64(palette.size()));
        colorsFile.close();

        Backend backend;
        QCOMPARE(backend.themeBackground(), QStringLiteral("#fefefe"));
        QCOMPARE(backend.themeForeground(), QStringLiteral("#101010"));
        QCOMPARE(backend.themeAccent(), QStringLiteral("#112233"));
        QCOMPARE(backend.themeSelection(), QStringLiteral("#445566"));
        QVERIFY(!backend.darkMode());
    }

    void themeSignalReloadsCurrentPalette() {
        QTemporaryDir homeDirectory;
        QVERIFY(homeDirectory.isValid());

        const bool homeWasSet = qEnvironmentVariableIsSet("HOME");
        const QByteArray originalHome = qgetenv("HOME");
        struct HomeRestorer {
            bool wasSet;
            QByteArray value;
            ~HomeRestorer() {
                if (wasSet)
                    qputenv("HOME", value);
                else
                    qunsetenv("HOME");
            }
        } restoreHome{homeWasSet, originalHome};
        QVERIFY(qputenv("HOME", homeDirectory.path().toUtf8()));

        const QString themeDirectory = homeDirectory.path()
            + QStringLiteral("/.local/state/omarchy/current/theme");
        QVERIFY(QDir().mkpath(themeDirectory));
        const QString colorsPath = themeDirectory + QStringLiteral("/colors.toml");
        QFile colors(colorsPath);
        QVERIFY(colors.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(colors.write("mode = \"dark\"\naccent = \"#112233\"\n") > 0);
        colors.close();

        Backend backend;
        QCOMPARE(backend.themeAccent(), QStringLiteral("#112233"));
        QSignalSpy colorsSpy(&backend, &Backend::themeColorsChanged);

        const QString backgroundPath = homeDirectory.path()
            + QStringLiteral("/.local/state/omarchy/current/background");
        QFile background(backgroundPath);
        QVERIFY(background.open(QIODevice::WriteOnly));
        QVERIFY(background.write("local background fixture") > 0);
        background.close();

        QVERIFY(colors.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text));
        QVERIFY(colors.write("mode = \"dark\"\naccent = \"#a1b2c3\"\n") > 0);
        colors.close();
        QCOMPARE(::raise(SIGUSR1), 0);

        QTRY_COMPARE(backend.themeAccent(), QStringLiteral("#a1b2c3"));
        QVERIFY(!colorsSpy.isEmpty());
        QVERIFY(!backend.previewRenderScript().contains(
            QUrl::fromLocalFile(backgroundPath).toString()));
    }

    void ignoresFileWatcherEventsForSavedContents() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());

        const QString path = directory.filePath(QStringLiteral("first-save.md"));
        Backend backend;
        QSignalSpy externalChangeSpy(&backend, &Backend::externalChangeDetected);

        backend.saveAs(QUrl::fromLocalFile(path));
        QVERIFY(QFileInfo::exists(path));

        QFile sameContents(path);
        QVERIFY(sameContents.open(QIODevice::WriteOnly | QIODevice::Truncate));
        sameContents.close();
        QTest::qWait(100);
        QCOMPARE(externalChangeSpy.count(), 0);

        QFile changedContents(path);
        QVERIFY(changedContents.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QCOMPARE(changedContents.write("changed elsewhere"), qint64(17));
        changedContents.close();
        QTRY_COMPARE(externalChangeSpy.count(), 1);
    }

    void keepsCursorAndSelectionStableAcrossInsertions() {
        const QString mutationsPath = QFINDTESTDATA("../src/EditorMutations.js");
        QVERIFY(!mutationsPath.isEmpty());

        QQmlEngine engine;
        QQmlComponent component(&engine);
        const QByteArray harness = R"QML(
            import QtQuick
            import "EditorMutations.js" as EditorMutations

            TextEdit {
                property string insertionText
                property int insertionCursor
                property string wrappedText
                property int wrappedSelectionStart
                property int wrappedSelectionEnd

                Component.onCompleted: {
                    text = "alpha omega";
                    cursorPosition = 5;
                    EditorMutations.replaceRange(this, 5, 5, "one\r\ntwo");
                    insertionText = text;
                    insertionCursor = cursorPosition;

                    text = "alpha beta omega";
                    select(6, 10);
                    EditorMutations.replaceRange(this, selectionStart, selectionEnd,
                                                 "**beta**", 2, 6);
                    wrappedText = text;
                    wrappedSelectionStart = selectionStart;
                    wrappedSelectionEnd = selectionEnd;
                }
            }
        )QML";
        const QUrl harnessUrl = QUrl::fromLocalFile(
            QFileInfo(mutationsPath).absolutePath() + QStringLiteral("/MutationHarness.qml"));
        component.setData(harness, harnessUrl);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> editor(component.create());
        QVERIFY2(editor, qPrintable(component.errorString()));

        QCOMPARE(editor->property("insertionText").toString(),
                 QStringLiteral("alphaone\ntwo omega"));
        QCOMPARE(editor->property("insertionCursor").toInt(), 12);
        QCOMPARE(editor->property("wrappedText").toString(),
                 QStringLiteral("alpha **beta** omega"));
        QCOMPARE(editor->property("wrappedSelectionStart").toInt(), 8);
        QCOMPARE(editor->property("wrappedSelectionEnd").toInt(), 12);
    }

    void numbersEachSlideInTheEditorMargin() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        QTemporaryDir deckDirectory;
        QVERIFY(deckDirectory.isValid());
        const QString deckPath = deckDirectory.filePath(QStringLiteral("talk.md"));
        const QByteArray source =
            "---\ntitle: \"T\"\n---\n\n# One\n\nNotes.\n\n---\n\n\n# Two\n\n- a\n\n--- {s, skip}\n\n# Three\n";
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write(source) > 0);
        deck.close();

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        backend.open(QUrl::fromLocalFile(deckPath));

        // Each marker points at the first words of its slide, never at a
        // separator, the frontmatter or a blank line.
        const QVariantList markers = backend.slideMarkers();
        QCOMPARE(markers.size(), 3);
        const QString text = QString::fromUtf8(source);
        const QStringList firstWords{QStringLiteral("# One"), QStringLiteral("# Two"),
                                     QStringLiteral("# Three")};
        for (int i = 0; i < markers.size(); ++i) {
            const QVariantMap marker = markers.at(i).toMap();
            QCOMPARE(marker.value(QStringLiteral("number")).toInt(), i + 1);
            QCOMPARE(marker.value(QStringLiteral("position")).toInt(),
                     int(text.indexOf(firstWords.at(i))));
        }

        // The window draws one circle per slide, in order down the page.
        QObject *repeater = window->findChild<QObject *>(QStringLiteral("slideMarkers"));
        QVERIFY(repeater);
        QTRY_COMPARE(repeater->property("count").toInt(), 3);
        qreal previousY = -1;
        for (int i = 0; i < 3; ++i) {
            QQuickItem *circle = nullptr;
            QVERIFY(QMetaObject::invokeMethod(repeater, "itemAt", Q_RETURN_ARG(QQuickItem *, circle),
                                              Q_ARG(int, i)));
            QVERIFY(circle);
            QVERIFY(circle->y() > previousY);
            previousY = circle->y();
        }

        // For looking at by eye: OMAPRESENT_TEST_GRAB=/path/to.png saves the window.
        const QString grabPath = qEnvironmentVariable("OMAPRESENT_TEST_GRAB");
        if (!grabPath.isEmpty()) {
            if (auto *quickWindow = qobject_cast<QQuickWindow *>(window.data())) {
                QTest::qWait(300);
                quickWindow->grabWindow().save(grabPath);
            }
        }
    }

    void savesAndOpensFromFooterButtons() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QVERIFY(window->findChild<QObject *>(QStringLiteral("sourceEditor")));

        // The preview pane is the one part of the window that needs a web
        // engine, and this suite never initialises one. It must therefore stay
        // unbuilt — if it ever loads here, QtWebEngine aborts the whole binary.
        QObject *previewLoader = window->findChild<QObject *>(QStringLiteral("previewLoader"));
        QVERIFY(previewLoader);
        QVERIFY(!backend.webEngineReady());
        QVERIFY(!previewLoader->property("active").toBool());
        QVERIFY(!window->findChild<QObject *>(QStringLiteral("previewPane")));

        QObject *saveButton = window->findChild<QObject *>(QStringLiteral("saveButton"));
        QObject *openButton = window->findChild<QObject *>(QStringLiteral("openButton"));
        QObject *presentButton =
            window->findChild<QObject *>(QStringLiteral("presentFromCaretButton"));
        QVERIFY(saveButton);
        QVERIFY(openButton);
        QVERIFY(presentButton);
        QCOMPARE(presentButton->property("text").toString(), QStringLiteral("Present"));
        QCOMPARE(presentButton->property("accessibleLabel").toString(),
                 QStringLiteral("Present from current slide"));
        QVERIFY(presentButton->property("toolTipText").toString()
                    .contains(QStringLiteral("Ctrl+Return")));

        QSignalSpy saveDialogSpy(&backend, &Backend::saveDialogRequested);
        QVERIFY(QMetaObject::invokeMethod(saveButton, "clicked"));
        QCOMPARE(saveDialogSpy.count(), 1);

        QSignalSpy openDialogSpy(&backend, &Backend::openDialogRequested);
        QVERIFY(QMetaObject::invokeMethod(openButton, "clicked"));
        QCOMPARE(openDialogSpy.count(), 1);
    }

    void followsTheEditorCaretInTheLivePreview() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QVERIFY(editor);

        const QString deck = QStringLiteral("# One\n\n---\n\n# Two\n");
        QSignalSpy previewSpy(&backend, &Backend::previewUpdate);
        editor->setProperty("text", deck);
        const int secondSlide = deck.indexOf(QStringLiteral("# Two"));
        QVERIFY(secondSlide > 0);
        editor->setProperty("cursorPosition", secondSlide);

        // The normal debounce remains in force, but its one emitted script
        // updates the deck and then moves to the freshly parsed caret slide.
        QTRY_VERIFY(previewSpy.count() > 0);
        const QString editedScript = previewSpy.constLast().constFirst().toString();
        QVERIFY(editedScript.contains(QStringLiteral("window.omapresent.update(")));
        QVERIFY(!editedScript.contains(QStringLiteral("window.omapresent.render(")));
        QVERIFY(editedScript.contains(QStringLiteral("window.omapresent.goto(1);")));

        // A caret-only move follows immediately and does not wait for a second
        // document render. This is the focused non-WebEngine seam for preview
        // following; PreviewPane runs the emitted script when it exists.
        const int beforeMove = previewSpy.count();
        editor->setProperty("cursorPosition", 0);
        QTRY_COMPARE(previewSpy.count(), beforeMove + 1);
        const QString moveScript = previewSpy.constLast().constFirst().toString();
        QVERIFY(moveScript.contains(QStringLiteral("window.omapresent.goto(0);")));
        QVERIFY(!moveScript.contains(QStringLiteral("window.omapresent.update(")));
    }

    void presentsFromTheFreshCaretSlideAfterASeparatorEdit() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        PresentCaptureBackend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QObject *presentButton =
            window->findChild<QObject *>(QStringLiteral("presentFromCaretButton"));
        QVERIFY(editor);
        QVERIFY(presentButton);

        const QString beforeEdit = QStringLiteral("# One\n\n# Two\n");
        QSignalSpy previewSpy(&backend, &Backend::previewUpdate);
        editor->setProperty("text", beforeEdit);
        QTRY_VERIFY(previewSpy.count() > 0);
        const int oldSecondSlide = beforeEdit.indexOf(QStringLiteral("# Two"));
        QCOMPARE(backend.slideIndexForCursor(oldSecondSlide), 0);

        // Do not wait for the debounce after inserting this separator. The
        // old DeckModel has one slide, while the current editor text has two.
        const QString afterEdit = QStringLiteral("# One\n\n---\n\n# Two\n");
        const int newSecondSlide = afterEdit.indexOf(QStringLiteral("# Two"));
        previewSpy.clear();
        editor->setProperty("text", afterEdit);
        editor->setProperty("cursorPosition", newSecondSlide);
        QVERIFY(QMetaObject::invokeMethod(presentButton, "clicked"));

        QCOMPARE(backend.launchedSlideIndex, 1);
        QCOMPARE(backend.slideIndexForCursor(newSecondSlide), 1);
        QCOMPARE(previewSpy.count(), 1);
        const QString script = previewSpy.constFirst().constFirst().toString();
        QVERIFY(script.contains(QStringLiteral("window.omapresent.update(")));
        QVERIFY(script.contains(QStringLiteral("window.omapresent.goto(1);")));
    }

    void scalesTextWithDesktopTextSize() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QVERIFY(editor);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), 20);

        // `omarchy display text size 16` sets the GNOME factor to 16/12.
        backend.setTextScale(16.0 / 12.0);
        QCOMPARE(window->property("editorFontPixelSize").toInt(), 27);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), 27);

        backend.setTextScale(9.0 / 12.0);
        QCOMPARE(window->property("editorFontPixelSize").toInt(), 15);
        QCOMPARE(editor->property("font").value<QFont>().pixelSize(), 15);
    }

    void remembersLastSaveDirectory() {
        QTemporaryDir saveDirectory;
        QVERIFY(saveDirectory.isValid());

        const QString savedPath = saveDirectory.filePath(QStringLiteral("first.md"));
        Backend savedDocument;
        savedDocument.saveAs(QUrl::fromLocalFile(savedPath));

        Backend nextDocument;
        QSignalSpy saveDialogSpy(&nextDocument, &Backend::saveDialogRequested);
        nextDocument.saveAsDialog();
        QCOMPARE(saveDialogSpy.count(), 1);

        const QUrl suggestedUrl = saveDialogSpy.takeFirst().constFirst().toUrl();
        QCOMPARE(QFileInfo(suggestedUrl.toLocalFile()).absolutePath(),
                 saveDirectory.path());
        QCOMPARE(QFileInfo(suggestedUrl.toLocalFile()).fileName(),
                 QStringLiteral("Untitled.md"));

        QSettings().setValue(QStringLiteral("file/lastSaveDirectory"),
                             saveDirectory.filePath(QStringLiteral("missing")));
        Backend fallbackDocument;
        QSignalSpy fallbackDialogSpy(&fallbackDocument, &Backend::saveDialogRequested);
        fallbackDocument.saveAsDialog();
        const QUrl fallbackUrl = fallbackDialogSpy.takeFirst().constFirst().toUrl();
        QCOMPARE(QFileInfo(fallbackUrl.toLocalFile()).absolutePath(), QDir::homePath());
    }

    void parsesTheCommandLine() {
        const Backend::CommandLine edit =
            Backend::parseCommandLine({QStringLiteral("talk.md")});
        QVERIFY(edit.error.isEmpty());
        QVERIFY(edit.command == Backend::CommandLine::Edit);
        QCOMPARE(edit.file, QStringLiteral("talk.md"));
        QVERIFY(edit.needsWindow());

        QVERIFY(Backend::parseCommandLine({}).error.isEmpty());

        const Backend::CommandLine present =
            Backend::parseCommandLine({QStringLiteral("present"), QStringLiteral("talk.md")});
        QVERIFY(present.command == Backend::CommandLine::Present);
        QCOMPARE(present.file, QStringLiteral("talk.md"));

        const Backend::CommandLine exported = Backend::parseCommandLine(
            {QStringLiteral("export"), QStringLiteral("--pdf"), QStringLiteral("talk.md")});
        QVERIFY(exported.error.isEmpty());
        QVERIFY(exported.command == Backend::CommandLine::ExportPdf);
        QVERIFY(!exported.needsWindow());

        const Backend::CommandLine published = Backend::parseCommandLine(
            {QStringLiteral("publish"), QStringLiteral("talk.md"),
             QStringLiteral("--provider"), QStringLiteral("mybox"), QStringLiteral("--yes")});
        QVERIFY(published.error.isEmpty());
        QVERIFY(published.command == Backend::CommandLine::Publish);
        QCOMPARE(published.provider, QStringLiteral("mybox"));
        QVERIFY(published.assumeYes);
        QCOMPARE(Backend::parseCommandLine({QStringLiteral("publish"),
                                            QStringLiteral("--provider=s3"),
                                            QStringLiteral("talk.md")}).provider,
                 QStringLiteral("s3"));

        // An upload is never assumed: without --yes something has to ask.
        QVERIFY(!Backend::parseCommandLine({QStringLiteral("publish"),
                                            QStringLiteral("talk.md")}).assumeYes);

        QVERIFY(!Backend::parseCommandLine({QStringLiteral("export"),
                                            QStringLiteral("talk.md")}).error.isEmpty());
        QVERIFY(!Backend::parseCommandLine({QStringLiteral("present")}).error.isEmpty());
        QVERIFY(!Backend::parseCommandLine({QStringLiteral("--wat"),
                                            QStringLiteral("talk.md")}).error.isEmpty());
        QVERIFY(!Backend::parseCommandLine({QStringLiteral("publish"),
                                            QStringLiteral("--provider")}).error.isEmpty());
        QVERIFY(!Backend::parseCommandLine({QStringLiteral("--pdf"),
                                            QStringLiteral("talk.md")}).error.isEmpty());
        QVERIFY(!Backend::parseCommandLine({QStringLiteral("present"), QStringLiteral("a.md"),
                                            QStringLiteral("b.md")}).error.isEmpty());

        // `present` is a subcommand, so a file of that name needs a path.
        QCOMPARE(Backend::parseCommandLine({QStringLiteral("./present")}).file,
                 QStringLiteral("./present"));
    }

    void decodesWaylandUriListDrops() {
        const QString drop = QStringLiteral(
            "# a uri-list may carry comments\r\n"
            "file:///home/jethro/My%20Pictures/q3%20budget.png\r\n"
            "file:///home/jethro/plain.png\r\n"
            "https://example.com/elsewhere.png\r\n");

        const QStringList paths = Backend::pathsFromUriList(drop);
        QCOMPARE(paths.size(), 2);
        QCOMPARE(paths.at(0), QStringLiteral("/home/jethro/My Pictures/q3 budget.png"));
        QCOMPARE(paths.at(1), QStringLiteral("/home/jethro/plain.png"));
        QVERIFY(Backend::pathsFromUriList(QString()).isEmpty());
    }

    void insertsASlideBreakOnTheThirdReturn() {
        const QString mutationsPath = QFINDTESTDATA("../src/EditorMutations.js");
        QVERIFY(!mutationsPath.isEmpty());

        QQmlEngine engine;
        QQmlComponent component(&engine);
        const QByteArray harness = R"QML(
            import QtQuick
            import "EditorMutations.js" as EditorMutations

            QtObject {
                property string brokenText
                property int caret
                property bool secondReturnIsOrdinary
                property bool afterASeparatorIsOrdinary
                property bool midDocumentIsOrdinary
                property bool emptyDocumentIsOrdinary

                Component.onCompleted: {
                    var text = "# One\n\n\n\n";
                    var edit = EditorMutations.slideBreakForReturn(text, text.length);
                    brokenText = text.slice(0, edit.start) + edit.insert + text.slice(edit.end);
                    caret = edit.start + edit.insert.length;

                    secondReturnIsOrdinary =
                        EditorMutations.slideBreakForReturn("# One\n\n", 7) === null;
                    afterASeparatorIsOrdinary =
                        EditorMutations.slideBreakForReturn("# One\n\n---\n\n\n\n", 14) === null;
                    midDocumentIsOrdinary =
                        EditorMutations.slideBreakForReturn("# One\n\n\n\n# Two", 9) === null;
                    emptyDocumentIsOrdinary =
                        EditorMutations.slideBreakForReturn("\n\n\n\n", 4) === null;
                }
            }
        )QML";
        const QUrl harnessUrl = QUrl::fromLocalFile(
            QFileInfo(mutationsPath).absolutePath() + QStringLiteral("/ReturnHarness.qml"));
        component.setData(harness, harnessUrl);
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> harnessObject(component.create());
        QVERIFY2(harnessObject, qPrintable(component.errorString()));

        QCOMPARE(harnessObject->property("brokenText").toString(),
                 QStringLiteral("# One\n\n---\n\n"));
        // The caret lands on the new slide, past the separator.
        QCOMPARE(harnessObject->property("caret").toInt(), 12);
        QVERIFY(harnessObject->property("secondReturnIsOrdinary").toBool());
        QVERIFY(harnessObject->property("afterASeparatorIsOrdinary").toBool());
        QVERIFY(harnessObject->property("midDocumentIsOrdinary").toBool());
        QVERIFY(harnessObject->property("emptyDocumentIsOrdinary").toBool());
    }

    void buildsTheDeckDocumentTheRendererExpects() {
        QTemporaryDir missingBackground;
        QVERIFY(missingBackground.isValid());
        const QString missingBackgroundPath =
            missingBackground.filePath(QStringLiteral("background"));
        const QJsonObject parsed{
            {QStringLiteral("frontmatter"),
             QJsonObject{{QStringLiteral("title"), QStringLiteral("Quarterly Review")}}},
            {QStringLiteral("slides"),
             QJsonArray{QJsonObject{{QStringLiteral("index"), 0},
                                    {QStringLiteral("markdown"), QStringLiteral("# Hello\n")}}}}};
        const QJsonObject assets{
            {QStringLiteral("budget.png"), QStringLiteral("file:///pictures/budget.png")},
            {QStringLiteral("missing.png"), QString()}};

        const QJsonObject deck = RenderHost::composeDeck(
            QStringLiteral("preview"), parsed, assets, QJsonObject(),
            QJsonObject{{QStringLiteral("accent"), QStringLiteral("#ff0000")}},
            missingBackgroundPath, 1.25);

        QCOMPARE(deck.value(QStringLiteral("mode")).toString(), QStringLiteral("preview"));
        QCOMPARE(deck.value(QStringLiteral("slides")).toArray().size(), 1);
        QCOMPARE(deck.value(QStringLiteral("frontmatter")).toObject()
                     .value(QStringLiteral("title")).toString(),
                 QStringLiteral("Quarterly Review"));
        // An unresolved reference stays in the map as an empty string, which is
        // what tells the renderer to draw the placeholder.
        QVERIFY(deck.value(QStringLiteral("assets")).toObject()
                    .contains(QStringLiteral("missing.png")));
        QCOMPARE(deck.value(QStringLiteral("backgroundImage")).toString(), QString());
        QCOMPARE(deck.value(QStringLiteral("textScale")).toDouble(), 1.25);

        // A deck built before anything has been parsed still has to render.
        const QJsonObject empty = RenderHost::composeDeck(
            QStringLiteral("pdf"), QJsonObject(), QJsonObject(), QJsonObject(),
            QJsonObject(), QString(), 1.0);
        QVERIFY(empty.value(QStringLiteral("slides")).isArray());
        QVERIFY(empty.value(QStringLiteral("slides")).toArray().isEmpty());
        QVERIFY(empty.value(QStringLiteral("backgroundImage")).toString().isEmpty());
    }

    void transportsApprovedLocalImagesForRendererModes() {
        QTemporaryDir directory;
        QVERIFY(directory.isValid());

        const QByteArray png = QByteArray::fromHex(
            "89504e470d0a1a0a0000000d49484452000000010000000108060000001f15c489"
            "0000000d49444154789c6360f8cfc000000301010018dd8db40000000049454e44ae426082");
        const QString imagePath = directory.path()
            + QStringLiteral("/Dropbox/Screenshots & screen recording/"
                             "CleanShot 2026-08-25 at 15.37.24@2x.png");
        const QString backgroundPath = directory.path() + QStringLiteral("/background");
        const QString textPath = directory.path() + QStringLiteral("/not-an-image.txt");
        QVERIFY(QDir().mkpath(QFileInfo(imagePath).absolutePath()));
        for (const auto &entry : {qMakePair(imagePath, png),
                                  qMakePair(backgroundPath, png),
                                  qMakePair(textPath, QByteArray("plain text"))}) {
            QFile file(entry.first);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QCOMPARE(file.write(entry.second), qint64(entry.second.size()));
        }

        const QString wikiReference =
            QStringLiteral("~/Dropbox/Screenshots & screen recording/"
                           "CleanShot 2026-08-25 at 15.37.24@2x.png");
        const QString imageUrl = QUrl::fromLocalFile(imagePath).toString();
        const QString backgroundUrl = QUrl::fromLocalFile(backgroundPath).toString();
        const QString videoUrl = QUrl::fromLocalFile(directory.path()
                                                      + QStringLiteral("/clip.mp4"))
                                     .toString();
        const QJsonObject assets{
            {wikiReference, imageUrl},
            {QStringLiteral("invalid.png"), QUrl::fromLocalFile(textPath).toString()},
            {QStringLiteral("remote.png"), QStringLiteral("https://example.com/image.png")},
            {QStringLiteral("inline.png"), QStringLiteral("data:image/png;base64,AA==")},
            {QStringLiteral("empty.png"), QString()}};
        const QJsonObject media{
            {QStringLiteral("clip.mp4"), QJsonObject{
                {QStringLiteral("cachedFile"), videoUrl},
                {QStringLiteral("poster"), imageUrl}}},
            {QStringLiteral("remote.mp4"), QJsonObject{
                {QStringLiteral("poster"), QStringLiteral("data:image/png;base64,AA==")}}}};
        const QJsonObject parsed{
            {QStringLiteral("slides"), QJsonArray{QJsonObject{
                {QStringLiteral("markdown"), QStringLiteral("![[%1]]").arg(wikiReference)}}}}};

        const auto compose = [&](const QString &mode) {
            return RenderHost::composeDeck(mode, parsed, assets, media, QJsonObject(),
                                           backgroundPath, 1.0);
        };
        const QJsonObject preview = compose(QStringLiteral("preview"));
        const QJsonObject presenter = compose(QStringLiteral("presenter"));
        const QJsonObject audience = compose(QStringLiteral("present"));
        const QJsonObject pdf = compose(QStringLiteral("pdf"));
        const QJsonObject web = compose(QStringLiteral("web"));
        const QString dataBackground = QStringLiteral("data:image/png;base64,AA==");
        const QJsonObject dataBackgroundDeck = RenderHost::composeDeck(
            QStringLiteral("present"), parsed, assets, media, QJsonObject(),
            dataBackground, 1.0);

        const QString expectedPrefix = QStringLiteral("data:image/png;base64,");
        const QJsonObject previewAssets = preview.value(QStringLiteral("assets")).toObject();
        QVERIFY(previewAssets.value(wikiReference).toString().startsWith(expectedPrefix));
        QCOMPARE(QByteArray::fromBase64(
                     previewAssets.value(wikiReference).toString().mid(expectedPrefix.size())
                         .toLatin1()), png);
        QCOMPARE(previewAssets.value(QStringLiteral("invalid.png")).toString(), QString());
        QCOMPARE(previewAssets.value(QStringLiteral("remote.png")).toString(),
                 QStringLiteral("https://example.com/image.png"));
        QCOMPARE(previewAssets.value(QStringLiteral("inline.png")).toString(),
                 QStringLiteral("data:image/png;base64,AA=="));
        QCOMPARE(previewAssets.value(QStringLiteral("empty.png")).toString(), QString());
        QVERIFY(preview.value(QStringLiteral("backgroundImage")).toString()
                    .startsWith(expectedPrefix));
        QCOMPARE(preview.value(QStringLiteral("media")).toObject().value(QStringLiteral("clip.mp4"))
                     .toObject().value(QStringLiteral("cachedFile")).toString(),
                 MediaScheme::urlForFile(videoUrl));
        QVERIFY(preview.value(QStringLiteral("media")).toObject().value(QStringLiteral("clip.mp4"))
                    .toObject().value(QStringLiteral("poster")).toString()
                    .startsWith(expectedPrefix));
        QCOMPARE(preview.value(QStringLiteral("media")).toObject().value(QStringLiteral("remote.mp4"))
                     .toObject().value(QStringLiteral("poster")).toString(),
                 QStringLiteral("data:image/png;base64,AA=="));

        QCOMPARE(presenter.value(QStringLiteral("assets")), preview.value(QStringLiteral("assets")));
        QCOMPARE(audience.value(QStringLiteral("assets")), preview.value(QStringLiteral("assets")));
        QCOMPARE(pdf.value(QStringLiteral("assets")), preview.value(QStringLiteral("assets")));
        QCOMPARE(pdf.value(QStringLiteral("backgroundImage")),
                 preview.value(QStringLiteral("backgroundImage")));
        QCOMPARE(dataBackgroundDeck.value(QStringLiteral("backgroundImage")).toString(),
                 dataBackground);
        QCOMPARE(web.value(QStringLiteral("assets")).toObject().value(wikiReference).toString(),
                 imageUrl);
        QCOMPARE(web.value(QStringLiteral("backgroundImage")).toString(), backgroundUrl);
    }

    void wrapsTheDeckInASafeJavaScriptCall() {
        const QJsonObject deck{
            {QStringLiteral("slides"),
             QJsonArray{QJsonObject{{QStringLiteral("markdown"),
                                     QStringLiteral("a") + QChar(0x2028)
                                         + QStringLiteral("b")}}}}};

        const QString script = RenderHost::callScript(QStringLiteral("update"), deck);
        QVERIFY(script.startsWith(
            QStringLiteral("window.omapresent && window.omapresent.update({")));
        // Legal in JSON, fatal in a JavaScript source literal.
        QVERIFY(!script.contains(QChar(0x2028)));
        QVERIFY(script.contains(QStringLiteral("\\u2028")));
    }

    void injectsAWorkingHostBridge() {
        // Without this script the renderer draws but never reports where the
        // reader is, and it fails by going quiet rather than by crashing.
        const QString bridge = RenderHost::bridgeScript();
        QVERIFY(!bridge.isEmpty());
        QVERIFY(bridge.contains(QStringLiteral("new QWebChannel(")));
        QVERIFY(bridge.contains(QStringLiteral("channel.objects.omapresentHost")));
        QVERIFY(bridge.contains(QStringLiteral("window.omapresent.onState")));
    }

    void recordsWhatTheRendererReports() {
        RenderHost host;
        QSignalSpy stateSpy(&host, &RenderHost::stateChanged);

        host.state(QStringLiteral(
            "{\"slideIndex\":4,\"slideCount\":12,\"scrollFraction\":0.25}"));
        QCOMPARE(stateSpy.count(), 1);
        QCOMPARE(host.slideIndex(), 4);
        QCOMPARE(host.slideCount(), 12);
        QCOMPARE(host.scrollFraction(), 0.25);

        // A page mid-load can say something unhelpful; it must not clear what
        // we already knew.
        host.state(QStringLiteral("not json at all"));
        QCOMPARE(stateSpy.count(), 1);
        QCOMPARE(host.slideIndex(), 4);
    }

    void sizesThePdfCanvasFromTheAspectKey() {
        const QPageLayout wide = RenderHost::pageLayoutFor(QStringLiteral("16:9"));
        QCOMPARE(wide.orientation(), QPageLayout::Landscape);
        QCOMPARE(wide.fullRectPoints().width(), 960);
        QCOMPARE(wide.fullRectPoints().height(), 540);
        // No margins, no scaling: a slide fills its page (spec §8).
        QCOMPARE(wide.margins(), QMarginsF());

        QCOMPARE(RenderHost::pageLayoutFor(QStringLiteral("4:3")).fullRectPoints().height(), 720);
        // Anything unparsable falls back to the default canvas.
        QCOMPARE(RenderHost::pageLayoutFor(QStringLiteral("widescreen"))
                     .fullRectPoints().height(), 540);
        QCOMPARE(RenderHost::pageLayoutFor(QString()).fullRectPoints().height(), 540);
    }

    void linksTheBundledSkillIntoEveryAgentDirectory() {
        QTemporaryDir home;
        QTemporaryDir skill;
        QVERIFY(home.isValid() && skill.isValid());
        QVERIFY(QDir().mkpath(home.filePath(QStringLiteral(".claude/skills"))));
        // An agent that is installed but keeps no skills yet.
        QVERIFY(QDir().mkpath(home.filePath(QStringLiteral(".codex"))));

        const QStringList directories = Backend::agentSkillDirectories(home.path());
        QCOMPARE(directories.size(), 2);
        QVERIFY(directories.contains(home.filePath(QStringLiteral(".claude/skills"))));
        QVERIFY(directories.contains(home.filePath(QStringLiteral(".codex/skills"))));

        const QString link = home.filePath(QStringLiteral(".claude/skills/omapresent"));
        QCOMPARE(Backend::installAgentSkill(skill.path(), QStringLiteral("omapresent"),
                                            directories).size(), 2);
        QVERIFY(QFileInfo(link).isSymLink());
        QCOMPARE(QFileInfo(QFileInfo(link).symLinkTarget()).canonicalFilePath(),
                 QFileInfo(skill.path()).canonicalFilePath());

        // Running again changes nothing.
        QCOMPARE(Backend::installAgentSkill(skill.path(), QStringLiteral("omapresent"),
                                            directories).size(), 2);

        // Something the user put there by hand is left exactly where it is.
        QVERIFY(QFile::remove(link));
        QVERIFY(QDir().mkpath(link));
        QCOMPARE(Backend::installAgentSkill(skill.path(), QStringLiteral("omapresent"),
                                            directories).size(), 1);
        QVERIFY(QFileInfo(link).isDir());
        QVERIFY(!QFileInfo(link).isSymLink());

        // Nothing to link when the package is not installed.
        QVERIFY(Backend::installAgentSkill(QStringLiteral("/nowhere/omapresent/skill"),
                                           QStringLiteral("omapresent"),
                                           directories).isEmpty());
    }

    void reopensADeckAtTheTop() {
        QTemporaryDir stateDirectory;
        QTemporaryDir deckDirectory;
        QVERIFY(stateDirectory.isValid() && deckDirectory.isValid());

        const QByteArray originalStateHome = qgetenv("XDG_STATE_HOME");
        struct StateHomeRestorer {
            QByteArray value;
            ~StateHomeRestorer() {
                if (value.isEmpty())
                    qunsetenv("XDG_STATE_HOME");
                else
                    qputenv("XDG_STATE_HOME", value);
            }
        } restoreStateHome{originalStateHome};
        QVERIFY(qputenv("XDG_STATE_HOME", stateDirectory.path().toUtf8()));

        const QString deckPath = deckDirectory.filePath(QStringLiteral("talk.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("# One\n\n---\n\n# Two\n") > 0);
        deck.close();

        {
            Backend backend;
            backend.open(QUrl::fromLocalFile(deckPath));
            // What the renderer reports over the omapresentHost channel.
            backend.renderHost()->state(
                QStringLiteral("{\"slideIndex\":3,\"scrollFraction\":0.5}"));
        }

        Backend reopened;
        reopened.open(QUrl::fromLocalFile(deckPath));
        const QString script = reopened.previewRenderScript();
        QVERIFY(script.contains(QStringLiteral(".render({")));
        // Even a deck that was left on a later slide opens at its first one.
        QVERIFY(!script.contains(QStringLiteral(".goto(")));
        QVERIFY(!script.contains(QStringLiteral(".setScroll(")));

        // A deck nobody has opened starts at the top too.
        QVERIFY(QFile::remove(stateDirectory.filePath(
            QStringLiteral("omapresent/sessions.json"))));
        Backend unseen;
        unseen.open(QUrl::fromLocalFile(deckPath));
        QVERIFY(!unseen.previewRenderScript().contains(QStringLiteral(".goto(")));
    }

    void recoveredDeckRestoresRelativeImageAssets() {
        QTemporaryDir dataDirectory;
        QTemporaryDir deckDirectory;
        QTemporaryDir replacementDirectory;
        QVERIFY(dataDirectory.isValid() && deckDirectory.isValid()
                && replacementDirectory.isValid());
        ScopedDataHome dataHome(dataDirectory.path());

        const QString deckPath = deckDirectory.filePath(QStringLiteral("deck.md"));
        const QString imagePath = deckDirectory.filePath(QStringLiteral("image with spaces.png"));
        const QString videoPath = deckDirectory.filePath(QStringLiteral("clip with spaces.webm"));
        const QByteArray png = QByteArray::fromHex(
            "89504e470d0a1a0a0000000d49484452000000010000000108060000001f15c489"
            "0000000d49444154789c6360f8cfc000000301010018dd8db40000000049454e44ae426082");
        QFile image(imagePath);
        QVERIFY(image.open(QIODevice::WriteOnly));
        QCOMPARE(image.write(png), qint64(png.size()));
        image.close();
        QFile video(videoPath);
        QVERIFY(video.open(QIODevice::WriteOnly));
        QVERIFY(video.write("not a real video") > 0);
        video.close();

        const QString deckText = QStringLiteral(
            "# Recovered\n\n![[image with spaces.png]]\n\nclip with spaces.webm\n");
        const QString appDataDirectory =
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        QVERIFY(QDir().mkpath(appDataDirectory));
        QFile recovery(QDir(appDataDirectory).filePath(QStringLiteral("recovery-0.json")));
        QVERIFY(recovery.open(QIODevice::WriteOnly | QIODevice::Text));
        const QJsonObject snapshot{
            {QStringLiteral("fileUrl"), QUrl::fromLocalFile(deckPath).toString()},
            {QStringLiteral("text"), deckText}};
        QVERIFY(recovery.write(QJsonDocument(snapshot).toJson(QJsonDocument::Compact)) > 0);
        recovery.close();

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *editor = window->findChild<QObject *>(QStringLiteral("sourceEditor"));
        QVERIFY(editor);
        QCOMPARE(backend.fileUrl(), QUrl::fromLocalFile(deckPath));
        QCOMPARE(backend.assets()->deckDir(), deckDirectory.path());

        QSignalSpy previewSpy(&backend, &Backend::previewUpdate);
        editor->setProperty("text", deckText + QStringLiteral("\n"));
        QTRY_VERIFY(previewSpy.count() > 0);

        const QString expectedUrl = QStringLiteral("data:image/png;base64,%1")
            .arg(QString::fromLatin1(png.toBase64()));
        // A window is handed the video under the app's media scheme, never as
        // a file: URL the page may be refused (src/mediascheme.h).
        const QString expectedVideoUrl = MediaScheme::urlForFile(
            QUrl::fromLocalFile(videoPath).toString(QUrl::FullyEncoded));
        QVERIFY(previewSpy.constLast().constFirst().toString().contains(expectedUrl));
        QVERIFY(previewSpy.constLast().constFirst().toString().contains(expectedVideoUrl));
        const QJsonObject audienceDeck =
            backend.presentation()->deckForRole(QStringLiteral("audience"));
        QCOMPARE(audienceDeck.value(QStringLiteral("assets")).toObject().value(
                     QStringLiteral("image with spaces.png"))
                     .toString(),
                 expectedUrl);
        QCOMPARE(audienceDeck.value(QStringLiteral("media")).toObject().value(
                     QStringLiteral("clip with spaces.webm")).toObject().value(
                     QStringLiteral("cachedFile")).toString(),
                 expectedVideoUrl);

        const QString replacementDeckPath =
            replacementDirectory.filePath(QStringLiteral("replacement.md"));
        const QString replacementImagePath =
            replacementDirectory.filePath(QStringLiteral("image with spaces.png"));
        const QString replacementVideoPath =
            replacementDirectory.filePath(QStringLiteral("clip with spaces.webm"));
        QFile replacementDeckFile(replacementDeckPath);
        QVERIFY(replacementDeckFile.open(QIODevice::WriteOnly));
        QVERIFY(replacementDeckFile.write(deckText.toUtf8()) > 0);
        replacementDeckFile.close();
        QFile replacementImage(replacementImagePath);
        QVERIFY(replacementImage.open(QIODevice::WriteOnly));
        QVERIFY(replacementImage.write("replacement image") > 0);
        replacementImage.close();
        QFile replacementVideo(replacementVideoPath);
        QVERIFY(replacementVideo.open(QIODevice::WriteOnly));
        QVERIFY(replacementVideo.write("replacement video") > 0);
        replacementVideo.close();

        backend.open(QUrl::fromLocalFile(replacementDeckPath));
        QCOMPARE(backend.fileUrl(), QUrl::fromLocalFile(replacementDeckPath));
        QCOMPARE(backend.assets()->deckDir(), replacementDirectory.path());
        const QJsonObject replacementDeck =
            backend.presentation()->deckForRole(QStringLiteral("audience"));
        QCOMPARE(replacementDeck.value(QStringLiteral("assets")).toObject().value(
                     QStringLiteral("image with spaces.png")).toString(),
                 QString());
        QCOMPARE(replacementDeck.value(QStringLiteral("media")).toObject().value(
                     QStringLiteral("clip with spaces.webm")).toObject().value(
                     QStringLiteral("cachedFile")).toString(),
                 MediaScheme::urlForFile(
                     QUrl::fromLocalFile(replacementVideoPath).toString(QUrl::FullyEncoded)));
    }

    void fileFreeRecoveryKeepsUntitledIdentity() {
        QTemporaryDir dataDirectory;
        QVERIFY(dataDirectory.isValid());
        ScopedDataHome dataHome(dataDirectory.path());

        const QString appDataDirectory =
            QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
        QVERIFY(QDir().mkpath(appDataDirectory));
        QFile recovery(QDir(appDataDirectory).filePath(QStringLiteral("recovery-0.json")));
        QVERIFY(recovery.open(QIODevice::WriteOnly | QIODevice::Text));
        const QJsonObject snapshot{
            {QStringLiteral("fileUrl"), QString()},
            {QStringLiteral("text"), QStringLiteral("# File-free recovery\n")}};
        QVERIFY(recovery.write(QJsonDocument(snapshot).toJson(QJsonDocument::Compact)) > 0);
        recovery.close();

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QVERIFY(backend.fileUrl().isEmpty());
        QCOMPARE(backend.fileName(), QStringLiteral("Untitled.md"));
        QVERIFY(backend.assets()->deckDir().isEmpty());
        QVERIFY(backend.media()->cacheDir().isEmpty());
        QSignalSpy saveDialogSpy(&backend, &Backend::saveDialogRequested);
        backend.save();
        QCOMPARE(saveDialogSpy.count(), 1);
    }

    void settingsReachTheRunningApplication() {
        QTemporaryDir configDirectory;
        QVERIFY(configDirectory.isValid());
        const QString settingsPath = configDirectory.filePath(QStringLiteral("settings.toml"));

        Backend backend;
        backend.settings()->setPath(settingsPath);

        // The desktop's own preferences, before settings.toml has a say.
        backend.setDarkMode(true);
        backend.setTextScale(1.0);
        QVERIFY(backend.darkMode());
        QCOMPARE(backend.textScale(), 1.0);
        QVERIFY(backend.tripleReturnBreaksSlide());

        QFile file(settingsPath);
        QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(file.write(
            "[editor]\n"
            "dark_mode = \"light\"\n"
            "text_scale = 1.5\n"
            "auto_break_triple_return = false\n"
            "remember_geometry = false\n") > 0);
        file.close();
        backend.settings()->reload();

        // editor.dark_mode overrules the portal, and text_scale multiplies the
        // desktop scale rather than replacing it.
        QVERIFY(!backend.darkMode());
        QCOMPARE(backend.textScale(), 1.5);
        QVERIFY(!backend.tripleReturnBreaksSlide());

        // A later portal change is still filtered through the setting.
        backend.setDarkMode(true);
        QVERIFY(!backend.darkMode());
        backend.setTextScale(2.0);
        QCOMPARE(backend.textScale(), 3.0);

        // editor.remember_geometry off means the window always opens at the
        // default size, whatever was stored last time.
        backend.saveWindowGeometry(10, 20, 640, 480, false);
        const QVariantMap geometry = backend.windowGeometry();
        QCOMPARE(geometry.value(QStringLiteral("width")).toInt(), 1280);
        QCOMPARE(geometry.value(QStringLiteral("x")).toInt(), -1);
    }

    void presentationEnvironmentSettings_data() {
        QTest::addColumn<bool>("inhibitIdle");
        QTest::addColumn<bool>("doNotDisturb");
        QTest::newRow("neither") << false << false;
        QTest::newRow("idle-only") << true << false;
        QTest::newRow("dnd-only") << false << true;
        QTest::newRow("both") << true << true;
    }

    void presentationEnvironmentSettings() {
        QFETCH(bool, inhibitIdle);
        QFETCH(bool, doNotDisturb);

        QTemporaryDir configDirectory;
        QVERIFY(configDirectory.isValid());
        const QString settingsPath = configDirectory.filePath(QStringLiteral("settings.toml"));
        QFile settings(settingsPath);
        QVERIFY(settings.open(QIODevice::WriteOnly | QIODevice::Text));
        const QByteArray contents = QByteArray("[presentation]\n")
            + "inhibit_idle = " + (inhibitIdle ? QByteArray("true") : QByteArray("false"))
            + "\ndo_not_disturb = "
            + (doNotDisturb ? QByteArray("true") : QByteArray("false")) + "\n";
        QCOMPARE(settings.write(contents), qint64(contents.size()));
        settings.close();

        Backend backend;
        backend.settings()->setPath(settingsPath);
        QCOMPARE(backend.presentation()->inhibitIdleEnabled(), inhibitIdle);
        QCOMPARE(backend.presentation()->doNotDisturbEnabled(), doNotDisturb);
        QVERIFY(!backend.presentation()->active());
    }

    void packagedThemeHookUsesOmarchyConvention() {
#ifdef Q_OS_MACOS
        // The hook is installed by GNU `install -D` and Omarchy's own
        // `omarchy hook install`. A Mac has neither, and no Omarchy to hook.
        QSKIP("The Omarchy theme hook is packaged and installed on Linux only.");
#endif
        const QString source = QFINDTESTDATA("../pkgbuild/omapresent-theme-refresh");
        QVERIFY2(!source.isEmpty(), "Could not find the packaged theme hook source.");

        QFile sourceFile(source);
        QVERIFY(sourceFile.open(QIODevice::ReadOnly));
        const QByteArray sourceText = sourceFile.readAll();
        QVERIFY(sourceText.contains("theme_name=${1-}"));
        QVERIFY(sourceText.contains("pkill -USR1 -x omapresent"));
        QVERIFY(!sourceText.contains("curl"));
        QVERIFY(!sourceText.contains("wget"));
        QVERIFY(!sourceText.contains("exec omapresent"));

        QFile sourcePkgbuild(QFINDTESTDATA("../pkgbuild/PKGBUILD"));
        QFile stagedPkgbuild(
            QFINDTESTDATA("../pkgbuild/omarchy-pkgs/omapresent/PKGBUILD"));
        QVERIFY(sourcePkgbuild.open(QIODevice::ReadOnly));
        QVERIFY(stagedPkgbuild.open(QIODevice::ReadOnly));
        const QByteArray pkgbuild = sourcePkgbuild.readAll();
        QCOMPARE(stagedPkgbuild.readAll(), pkgbuild);
        QVERIFY(pkgbuild.contains("install -Dm755 pkgbuild/omapresent-theme-refresh"));

        QTemporaryDir packageRoot;
        QTemporaryDir homeDirectory;
        QTemporaryDir fakeBin;
        QVERIFY(packageRoot.isValid() && homeDirectory.isValid() && fakeBin.isValid());
        const QString packaged = packageRoot.filePath(
            QStringLiteral("usr/share/omapresent/hooks/omapresent-theme-refresh"));

        QProcess packageInstall;
        packageInstall.start(QStringLiteral("/usr/bin/install"),
                             {QStringLiteral("-Dm755"), source, packaged});
        QVERIFY2(packageInstall.waitForFinished(),
                 qPrintable(packageInstall.errorString()));
        QCOMPARE(packageInstall.exitCode(), 0);
        const QFileInfo packagedInfo(packaged);
        QVERIFY(packagedInfo.isFile());
        QVERIFY(packagedInfo.permission(QFileDevice::ExeOwner));
        QVERIFY(packagedInfo.permission(QFileDevice::ExeGroup));
        QVERIFY(packagedInfo.permission(QFileDevice::ExeOther));

        const QString omarchy = QStandardPaths::findExecutable(QStringLiteral("omarchy"));
        QVERIFY2(!omarchy.isEmpty(), "The verified Omarchy hook installer is missing.");
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("HOME"), homeDirectory.path());
        QProcess hookInstall;
        hookInstall.setProcessEnvironment(environment);
        hookInstall.start(omarchy,
                          {QStringLiteral("hook"), QStringLiteral("install"),
                           QStringLiteral("theme-set"), packaged});
        QVERIFY2(hookInstall.waitForFinished(), qPrintable(hookInstall.errorString()));
        QVERIFY2(hookInstall.exitCode() == 0,
                 qPrintable(QString::fromUtf8(hookInstall.readAllStandardError())));

        const QString installed = homeDirectory.filePath(
            QStringLiteral(".config/omarchy/hooks/theme-set.d/omapresent-theme-refresh"));
        const QFileInfo installedInfo(installed);
        QVERIFY(installedInfo.isFile());
        QVERIFY(installedInfo.permission(QFileDevice::ExeOwner));
        QVERIFY(installedInfo.permission(QFileDevice::ExeGroup));
        QVERIFY(installedInfo.permission(QFileDevice::ExeOther));

        const QString capture = fakeBin.filePath(QStringLiteral("pkill.args"));
        const QString marker = fakeBin.filePath(QStringLiteral("must-not-exist"));
        QFile fakePkill(fakeBin.filePath(QStringLiteral("pkill")));
        QVERIFY(fakePkill.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(fakePkill.write(
            "#!/bin/bash\n"
            "printf '%s\\n' \"$@\" > \"$OMAPRESENT_TEST_CAPTURE\"\n"
            "exit \"${OMAPRESENT_TEST_PKILL_EXIT:-0}\"\n") > 0);
        fakePkill.close();
        QVERIFY(fakePkill.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                         | QFileDevice::ExeOwner));

        environment.insert(QStringLiteral("PATH"),
                           fakeBin.path() + QStringLiteral(":/usr/bin"));
        environment.insert(QStringLiteral("OMAPRESENT_TEST_CAPTURE"), capture);
        // Exit 1 is pkill's normal no-match result. The hook must still pass.
        environment.insert(QStringLiteral("OMAPRESENT_TEST_PKILL_EXIT"),
                           QStringLiteral("1"));
        QProcess hook;
        hook.setProcessEnvironment(environment);
        hook.start(installed,
                   {QStringLiteral("Gold Rush; touch ") + marker});
        QVERIFY2(hook.waitForFinished(), qPrintable(hook.errorString()));
        QCOMPARE(hook.exitStatus(), QProcess::NormalExit);
        QCOMPARE(hook.exitCode(), 0);
        QVERIFY(!QFileInfo::exists(marker));

        QFile captured(capture);
        QVERIFY(captured.open(QIODevice::ReadOnly | QIODevice::Text));
        QCOMPARE(captured.readAll(), QByteArray("-USR1\n-x\nomapresent\n"));
    }

    void settingsFillInWhatTheDeckLeavesUnsaid() {
        QTemporaryDir configDirectory;
        QTemporaryDir deckDirectory;
        QVERIFY(configDirectory.isValid() && deckDirectory.isValid());

        const QString settingsPath = configDirectory.filePath(QStringLiteral("settings.toml"));
        QFile settingsFile(settingsPath);
        QVERIFY(settingsFile.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(settingsFile.write(
            "[editor]\n"
            "font = \"IBM Plex Sans\"\n"
            "[presentation]\n"
            "default_aspect = \"4:3\"\n"
            "[export]\n"
            "pdf_aspect = \"16:10\"\n") > 0);
        settingsFile.close();

        const QString deckPath = deckDirectory.filePath(QStringLiteral("deck.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("# One\n") > 0);
        deck.close();

        Backend backend;
        backend.settings()->setPath(settingsPath);
        backend.open(QUrl::fromLocalFile(deckPath));

        const QString preview = backend.previewRenderScript();
        QVERIFY(preview.contains(QStringLiteral("\"font\":\"IBM Plex Sans\"")));
        // On screen the canvas comes from presentation.default_aspect...
        QVERIFY(preview.contains(QStringLiteral("\"aspect\":\"4:3\"")));

        // ...and the PDF has a canvas preference of its own.
        QCOMPARE(RenderHost::pageLayoutFor(
                     backend.settings()->stringValue(QStringLiteral("export.pdf_aspect")))
                     .fullRectPoints().height(),
                 600);
    }

    void aDeckAlwaysOutranksThePreference() {
        QTemporaryDir configDirectory;
        QTemporaryDir deckDirectory;
        QVERIFY(configDirectory.isValid() && deckDirectory.isValid());

        const QString settingsPath = configDirectory.filePath(QStringLiteral("settings.toml"));
        QFile settingsFile(settingsPath);
        QVERIFY(settingsFile.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(settingsFile.write(
            "[editor]\n"
            "font = \"IBM Plex Sans\"\n"
            "[presentation]\n"
            "default_aspect = \"4:3\"\n") > 0);
        settingsFile.close();

        const QString deckPath = deckDirectory.filePath(QStringLiteral("deck.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("---\ntitle: Quarterly Review\nfont: Inter\naspect: \"16:9\"\n---\n\n# One\n") > 0);
        deck.close();

        Backend backend;
        backend.settings()->setPath(settingsPath);
        backend.open(QUrl::fromLocalFile(deckPath));

        const QString preview = backend.previewRenderScript();
        QVERIFY(preview.contains(QStringLiteral("\"font\":\"Inter\"")));
        QVERIFY(preview.contains(QStringLiteral("\"aspect\":\"16:9\"")));
        QVERIFY(!preview.contains(QStringLiteral("IBM Plex Sans")));

        // Spec §4.4: the window is named after the deck, not the file.
        QCOMPARE(backend.deckTitle(), QStringLiteral("Quarterly Review"));
    }

    void anUntitledDeckFallsBackToItsFileName() {
        QTemporaryDir deckDirectory;
        QVERIFY(deckDirectory.isValid());
        const QString deckPath = deckDirectory.filePath(QStringLiteral("untitled-talk.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("# Just a heading\n") > 0);
        deck.close();

        Backend backend;
        backend.open(QUrl::fromLocalFile(deckPath));
        QCOMPARE(backend.deckTitle(), QStringLiteral("untitled-talk.md"));
    }

    void nothingFetchesMediaUntilItIsAskedTo() {
        QTemporaryDir deckDirectory;
        QVERIFY(deckDirectory.isValid());
        const QString deckPath = deckDirectory.filePath(QStringLiteral("media.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("# Watch\n\nhttps://youtu.be/dQw4w9WgXcQ\n") > 0);
        deck.close();

        Backend backend;
        QSignalSpy finishedSpy(&backend, &Backend::offlinePrefetchFinished);

        // Saving prefetches by default now (spec §4.8, and welcome.md says so),
        // so this case states the precondition it always relied on rather than
        // inheriting it: with the setting off, a save still reaches nothing.
        const QString settingsPath = deckDirectory.filePath(QStringLiteral("settings.toml"));
        QFile settings(settingsPath);
        QVERIFY(settings.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(settings.write("[presentation]\nauto_prefetch_video = false\n") > 0);
        settings.close();
        backend.settings()->setPath(settingsPath);
        QVERIFY(!backend.settings()->boolValue(
            QStringLiteral("presentation.auto_prefetch_video")));

        // Opening a deck reads the file and nothing else.
        backend.open(QUrl::fromLocalFile(deckPath));
        QCOMPARE(backend.offlineMediaUrls(),
                 QStringList{QStringLiteral("https://youtu.be/dQw4w9WgXcQ")});
        QVERIFY(!backend.offlinePrefetchRunning());
        QCOMPARE(finishedSpy.count(), 0);

        // So does saving it, while that setting says not to.
        backend.save();
        QTest::qWait(50);
        QVERIFY(!backend.offlinePrefetchRunning());
        QCOMPARE(finishedSpy.count(), 0);
    }

    void savingIsTheAskThatFetches() {
        // The other half of the case above: with the setting at its default,
        // an explicit save is what starts the fetch (spec §4.8, and what
        // welcome.md tells the reader). The media is a local file, so this
        // exercises the whole path without a single external request.
        QTemporaryDir deckDirectory;
        QVERIFY(deckDirectory.isValid());

        QFile clip(deckDirectory.filePath(QStringLiteral("clip.mp4")));
        QVERIFY(clip.open(QIODevice::WriteOnly));
        QVERIFY(clip.write(QByteArray(64, 'v')) > 0);
        clip.close();

        const QString deckPath = deckDirectory.filePath(QStringLiteral("local-media.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("# Watch\n\nclip.mp4\n") > 0);
        deck.close();

        Backend backend;
        QSignalSpy finishedSpy(&backend, &Backend::offlinePrefetchFinished);

        // Nothing is configured away: this is the shipped default.
        QVERIFY(backend.settings()->boolValue(
            QStringLiteral("presentation.auto_prefetch_video")));

        backend.open(QUrl::fromLocalFile(deckPath));
        QCOMPARE(backend.offlineMediaUrls(), QStringList{QStringLiteral("clip.mp4")});
        // Opening still asks for nothing.
        QCOMPARE(finishedSpy.count(), 0);

        backend.save();
        QVERIFY(finishedSpy.count() > 0 || finishedSpy.wait(5000));
        // It cached the file rather than failing at it.
        QVERIFY(finishedSpy.takeFirst().constFirst().toStringList().isEmpty());
        QVERIFY(QFileInfo::exists(
            deckDirectory.filePath(QStringLiteral(".omapresent-cache"))));
    }

    void aDeckWithNoWebMediaHasNothingToPrepare() {
        QTemporaryDir deckDirectory;
        QVERIFY(deckDirectory.isValid());
        const QString deckPath = deckDirectory.filePath(QStringLiteral("plain.md"));
        QFile deck(deckPath);
        QVERIFY(deck.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(deck.write("# One\n\nJust prose.\n") > 0);
        deck.close();

        Backend backend;
        backend.open(QUrl::fromLocalFile(deckPath));
        QVERIFY(backend.offlineMediaUrls().isEmpty());

        // It answers immediately rather than starting a fetch of nothing.
        QSignalSpy finishedSpy(&backend, &Backend::offlinePrefetchFinished);
        backend.prepareForOffline();
        QCOMPARE(finishedSpy.count(), 1);
        QVERIFY(finishedSpy.takeFirst().constFirst().toStringList().isEmpty());
        QVERIFY(!backend.offlinePrefetchRunning());
    }

    void publishPreferencesPersistAConfiguredDefaultProvider() {
        QTemporaryDir configHome;
        QVERIFY(configHome.isValid());
        const QByteArray oldConfigHome = qgetenv("XDG_CONFIG_HOME");
        const bool hadConfigHome = qEnvironmentVariableIsSet("XDG_CONFIG_HOME");
        struct ConfigHomeRestorer {
            QByteArray value;
            bool hadValue;
            ~ConfigHomeRestorer() {
                if (hadValue)
                    qputenv("XDG_CONFIG_HOME", value);
                else
                    qunsetenv("XDG_CONFIG_HOME");
            }
        } restoreConfigHome{oldConfigHome, hadConfigHome};
        QVERIFY(qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8()));

        const QString configPath = configHome.filePath(QStringLiteral("omapresent/publish.toml"));
        QVERIFY(QDir().mkpath(QFileInfo(configPath).absolutePath()));
        QFile config(configPath);
        QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Text));
        QVERIFY(config.write(
            "# Keep this comment.\n"
            "default = \"herenow\"\n"
            "\n"
            "[providers.herenow]\n"
            "type = \"herenow\"\n"
            "\n"
            "[providers.archive]\n"
            "type = \"command\"\n") > 0);
        config.close();

        Backend backend;
        QCOMPARE(backend.publishProvider(), QStringLiteral("herenow"));
        QVERIFY(backend.setPublishProvider(QStringLiteral("archive")));
        QCOMPARE(backend.publishProvider(), QStringLiteral("archive"));
        QVERIFY(!backend.setPublishProvider(QStringLiteral("missing")));
        QCOMPARE(backend.publishProvider(), QStringLiteral("archive"));

        QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString written = QString::fromUtf8(config.readAll());
        QVERIFY(written.contains(QStringLiteral("# Keep this comment.\n")));
        QVERIFY(written.contains(QStringLiteral("default = \"archive\"\n")));
    }

    void customDomainBackendUsesSelectedProviderAndPreservesPreferences() {
        QTemporaryDir configHome;
        QVERIFY(configHome.isValid());
        ScopedConfigHome scopedConfig(configHome.path());
        DomainHttpServer server;
        QVERIFY(server.listen());
        QVERIFY(writePublishConfig(configHome.path(), server.baseUrl()));

        Backend backend;
        QSignalSpy finished(&backend, &Backend::publishDomainSetup);
        QSignalSpy failed(&backend, &Backend::publishDomainSetupFailed);

        // Backend construction and preference reads do not contact the provider.
        QCOMPARE(server.requests.size(), 0);
        QCOMPARE(backend.publishAccess(), QStringLiteral("restricted"));
        QVERIFY(backend.setupPublishDomain(QStringLiteral("decks.example.test")));
        QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 5000);

        QCOMPARE(failed.size(), 0);
        QCOMPARE(finished.constFirst().at(0).toString(),
                 QStringLiteral("decks.example.test"));
        QCOMPARE(finished.constFirst().at(1).toString(),
                 QStringLiteral("pending"));
        const QVariantList records = finished.constFirst().at(2).toList();
        QCOMPARE(records.size(), 2);
        QCOMPARE(records.at(1).toMap().value(QStringLiteral("value")).toString(),
                 QStringLiteral("verify-123"));
        QCOMPARE(server.requests.size(), 1);
        QCOMPARE(server.requests.constFirst().method, QByteArrayLiteral("POST"));
        QCOMPARE(server.requests.constFirst().path, QStringLiteral("/api/v1/domains"));
        QCOMPARE(server.requests.constFirst().headers.value(
                     QByteArrayLiteral("authorization")),
                 QByteArrayLiteral("Bearer ui-domain-key"));
        QCOMPARE(QJsonDocument::fromJson(server.requests.constFirst().body)
                     .object().value(QStringLiteral("domain")).toString(),
                 QStringLiteral("decks.example.test"));
        QVERIFY2(server.error.isEmpty(), qPrintable(server.error));

        QFile config(configHome.filePath(QStringLiteral("omapresent/publish.toml")));
        QVERIFY(config.open(QIODevice::ReadOnly | QIODevice::Text));
        const QString saved = QString::fromUtf8(config.readAll());
        QVERIFY(saved.contains(QStringLiteral("# Keep the publish preferences intact.\n")));
        QVERIFY(saved.contains(QStringLiteral("access = \"restricted\"\n")));
        QVERIFY(saved.contains(QStringLiteral("password = \"kept-secret\"\n")));
        QVERIFY(saved.contains(QStringLiteral("mount_prefix = \"/talks\"\n")));
        QVERIFY(saved.contains(QStringLiteral("domain = \"decks.example.test\"\n")));
    }

    void customDomainUiStartsOnlyOnClickShowsErrorsAndCopiesRecords() {
        QTemporaryDir configHome;
        QVERIFY(configHome.isValid());
        ScopedConfigHome scopedConfig(configHome.path());
        DomainHttpServer server;
        QVERIFY(server.listen());
        QVERIFY(writePublishConfig(configHome.path(), server.baseUrl()));

        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());
        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));
        QVERIFY(QMetaObject::invokeMethod(window.data(), "openPublishPreferences"));

        QObject *field = window->findChild<QObject *>(QStringLiteral("publishDomainField"));
        QObject *setup = window->findChild<QObject *>(QStringLiteral("domainSetupButton"));
        QObject *status = window->findChild<QObject *>(QStringLiteral("domainSetupStatus"));
        QObject *records = window->findChild<QObject *>(QStringLiteral("domainDnsRecords"));
        QObject *copy = window->findChild<QObject *>(QStringLiteral("domainCopyButton"));
        QVERIFY(field && setup && status && records && copy);
        QVERIFY(field->setProperty("text", QStringLiteral("decks.example.test")));

        // Loading and editing the preference are offline. The click is explicit.
        QTest::qWait(50);
        QCOMPARE(server.requests.size(), 0);
        QVERIFY(QMetaObject::invokeMethod(setup, "clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(records->property("text").toString().contains(
                                     QStringLiteral("CNAME  decks  domains.here.now")),
                                 5000);
        QVERIFY(records->property("text").toString().contains(
            QStringLiteral("TXT  _here-now.decks  verify-123")));
        QVERIFY(status->property("text").toString().contains(
            QStringLiteral("pending")));
        QCOMPARE(server.requests.size(), 1);

        QGuiApplication::clipboard()->clear();
        QVERIFY(QMetaObject::invokeMethod(copy, "clicked"));
        QTRY_COMPARE(QGuiApplication::clipboard()->text(),
                     records->property("text").toString());

        server.responseStatus = 403;
        server.response = QJsonObject{{QStringLiteral("message"),
                                       QStringLiteral("domain is already claimed")}};
        QVERIFY(QMetaObject::invokeMethod(setup, "clicked"));
        QTRY_VERIFY_WITH_TIMEOUT(status->property("text").toString().contains(
                                     QStringLiteral("domain is already claimed")),
                                 5000);
        QCOMPARE(records->property("text").toString(), QString());
        QCOMPARE(server.requests.size(), 2);
    }

    void editingACopyOfTheWelcomeDeckNeverTouchesTheOriginal() {
        // Stands in for /usr/share/omapresent/welcome.md, read-only as installed.
        QTemporaryDir homeDirectory;
        QVERIFY(homeDirectory.isValid());
        const QByteArray originalHome = qgetenv("HOME");
        struct HomeRestorer {
            QByteArray value;
            ~HomeRestorer() { qputenv("HOME", value); }
        } restoreHome{originalHome};
        QVERIFY(qputenv("HOME", homeDirectory.path().toUtf8()));

        const QString welcome = Backend::welcomeDeckPath();
        if (welcome.isEmpty())
            QSKIP("No welcome deck is installed next to this build.");
        const QByteArray before = [&welcome]() {
            QFile file(welcome);
            return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
        }();
        QVERIFY(!before.isEmpty());

        Backend backend;
        const QString copy = backend.editWelcomeCopy();
        QVERIFY(!copy.isEmpty());
        QCOMPARE(QFileInfo(copy).absolutePath(), homeDirectory.path());
        QVERIFY(QFileInfo(copy).isWritable());
        QCOMPARE(backend.fileUrl(), QUrl::fromLocalFile(copy));

        // A second copy never lands on the first.
        const QString second = backend.editWelcomeCopy();
        QVERIFY(!second.isEmpty());
        QVERIFY(second != copy);

        QFile original(welcome);
        QVERIFY(original.open(QIODevice::ReadOnly));
        QCOMPARE(original.readAll(), before);
    }

    void actionsMenuUsesTheFullLabelWidth() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *menu = window->findChild<QObject *>(QStringLiteral("actionsMenu"));
        QVERIFY(menu);
        QQuickWindow *quickWindow = qobject_cast<QQuickWindow *>(window.data());
        QVERIFY(quickWindow);
        QVERIFY(quickWindow->screen());
        QCOMPARE(menu->property("actionMenuScreenWidth").toReal(),
                 qreal(quickWindow->screen()->size().width()));

        const QStringList itemNames{
            QStringLiteral("exportPdfItem"), QStringLiteral("prepareOfflineItem"),
            QStringLiteral("publishItem"), QStringLiteral("publishPreferencesItem"),
            QStringLiteral("howItWorksItem"), QStringLiteral("editWelcomeCopyItem"),
            QStringLiteral("shortcutsItem")};
        qreal widestItem = 0;
        QHash<QString, QFont> originalFonts;
        for (const QString &name : itemNames) {
            QObject *item = window->findChild<QObject *>(name);
            QVERIFY2(item, qPrintable(name));
            widestItem = qMax(widestItem, item->property("implicitWidth").toReal());
            originalFonts.insert(name, item->property("font").value<QFont>());
        }

        const qreal minimumWidth = menu->property("actionMenuMinimumWidth").toReal();
        const qreal maximumWidth = menu->property("actionMenuMaximumWidth").toReal();
        const qreal actualWidth = menu->property("width").toReal();
        const qreal expectedWidth = qMin(qMax(minimumWidth, widestItem), maximumWidth);
        QCOMPARE(actualWidth, expectedWidth);

        // The normal offscreen screen is wide enough for every current English
        // label. A menu that is narrower than its widest item elides that label.
        QVERIFY(maximumWidth >= widestItem);
        QVERIFY(actualWidth >= widestItem);

        // On a narrow screen, the screen edge wins over both the useful minimum
        // and the widest label. The text keeps its normal font size.
        const qreal edgeInset = menu->property("actionMenuEdgeInset").toReal();
        const qreal narrowMaximum = minimumWidth - 1;
        QVERIFY(menu->setProperty("actionMenuScreenWidth",
                                  narrowMaximum + edgeInset * 2));
        QCOMPARE(menu->property("actionMenuMaximumWidth").toReal(), narrowMaximum);
        QCOMPARE(menu->property("width").toReal(), narrowMaximum);
        for (const QString &name : itemNames) {
            QObject *item = window->findChild<QObject *>(name);
            QCOMPARE(item->property("font").value<QFont>(), originalFonts.value(name));
        }
    }

    void everyNewControlIsReachableAndWired() {
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        // Nothing the menu offers may be a label with no handler behind it.
        const QStringList controls{
            QStringLiteral("menuButton"),          QStringLiteral("actionsMenu"),
            QStringLiteral("exportPdfItem"),       QStringLiteral("prepareOfflineItem"),
            QStringLiteral("publishItem"),         QStringLiteral("publishPreferencesItem"),
            QStringLiteral("howItWorksItem"),      QStringLiteral("editWelcomeCopyItem"),
            QStringLiteral("shortcutsItem"),       QStringLiteral("offlineDialog"),
            QStringLiteral("welcomeCopyDialog"),   QStringLiteral("publishPreferences"),
            QStringLiteral("claimDialog"),          QStringLiteral("publishProviderBox"),
            QStringLiteral("publishAccessBox"),     QStringLiteral("publishPasswordField"),
            QStringLiteral("publishDomainField"),   QStringLiteral("publishEmailField"),
            QStringLiteral("domainSetupButton"),    QStringLiteral("domainSetupStatus"),
            QStringLiteral("domainDnsRecords"),     QStringLiteral("domainCopyButton"),
            QStringLiteral("publishSignInButton"),  QStringLiteral("publishCodeField"),
            QStringLiteral("publishVerifyButton"),  QStringLiteral("publishSlugLabel"),
            QStringLiteral("publishNowButton"),     QStringLiteral("republishButton"),
            QStringLiteral("versionsButton"),       QStringLiteral("publishVersionList")};
        for (const QString &name : controls)
            QVERIFY2(window->findChild<QObject *>(name), qPrintable(name));

        // The offline action tells the user what it is about to download.
        QObject *offlineDialog = window->findChild<QObject *>(QStringLiteral("offlineDialog"));
        QVERIFY(QMetaObject::invokeMethod(window.data(), "requestOfflinePreparation"));
        QCOMPARE(offlineDialog->property("videoCount").toInt(), 0);

        // Publish preferences load from the live provider config, not a stub.
        QVERIFY(QMetaObject::invokeMethod(window.data(), "openPublishPreferences"));
        QObject *providerBox = window->findChild<QObject *>(QStringLiteral("publishProviderBox"));
        QVERIFY(providerBox);
        QVERIFY(!providerBox->property("model").toStringList().isEmpty());
        QObject *accessBox = window->findChild<QObject *>(QStringLiteral("publishAccessBox"));
        QVERIFY(accessBox);
        QCOMPARE(accessBox->property("model").toStringList().size(), 4);
    }

    void theEditorFullscreenShortcutCannotStealF11FromTheAudience() {
        // Both windows belong to one application, so an application-scoped
        // shortcut in the editor fires while the audience window is the active
        // one. That is what made F11 fullscreen the editor from the audience
        // window and kept the key from ever reaching Presentation::handleKey.
        // Window scope is what distinguishes "the editor is active" from "the
        // audience is active" — Qt will only fire this while the editor window
        // itself is the active window.
        const QString mainQmlPath = QFINDTESTDATA("../src/Main.qml");
        QVERIFY(!mainQmlPath.isEmpty());

        Backend backend;
        QQmlEngine engine;
        engine.rootContext()->setContextProperty(QStringLiteral("backend"), &backend);
        QQmlComponent component(&engine, QUrl::fromLocalFile(mainQmlPath));
        QVERIFY2(component.isReady(), qPrintable(component.errorString()));
        QScopedPointer<QObject> window(component.create());
        QVERIFY2(window, qPrintable(component.errorString()));

        QObject *fullScreen =
            window->findChild<QObject *>(QStringLiteral("fullScreenShortcut"));
        QVERIFY(fullScreen);
        QCOMPARE(fullScreen->property("context").toInt(), int(Qt::WindowShortcut));
        QVERIFY(fullScreen->property("context").toInt() != int(Qt::ApplicationShortcut));

        // The editor keeps both of its own fullscreen keys while it is active.
        const QVariantList sequences = fullScreen->property("sequences").toList();
        QStringList keys;
        for (const QVariant &sequence : sequences)
            keys.append(sequence.toString());
        QVERIFY(keys.contains(QStringLiteral("F11")));
        QVERIFY(keys.contains(QStringLiteral("Meta+F")));
        QVERIFY(fullScreen->property("enabled").toBool());
    }

private:
    QTemporaryDir m_settingsDirectory;
};

OMAPRESENT_TEST_SUITE(OmapresentTest)
#include "tst_omapresent.moc"
