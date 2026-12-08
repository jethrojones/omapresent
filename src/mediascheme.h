#pragma once

// MediaScheme — how the renderer page reaches a video file on disk.
//
// The page is loaded from qrc:, and Chromium does not let every qrc: page read
// file: URLs: on macOS a <video src="file:///…"> is refused with "Not allowed
// to load local resource". Images never met this because RenderHost inlines
// them as data: URLs, which a 90 MB video cannot be. So a local video is
// handed to the page as omapresent-media:///<same path>, and this handler
// streams the file. Chromium seeks in it as it would in a file.
//
// The handler answers only GET, only for the app's own qrc: page, and only for
// an existing .mp4, .webm or .mov — the three suffixes of spec §4.8.

#include <QString>
#include <QWebEngineUrlSchemeHandler>

class QWebEngineUrlRequestJob;

class MediaScheme : public QWebEngineUrlSchemeHandler {
    Q_OBJECT

public:
    explicit MediaScheme(QObject *parent = nullptr);

    // Tells Chromium the scheme exists. Must run before the application object
    // is created; later calls are ignored by Qt.
    static void registerScheme();
    // Installs one handler on the profile the QML web views share.
    static void installOnDefaultProfile(QObject *owner);

    void requestStarted(QWebEngineUrlRequestJob *job) override;

    // --- Pure helpers, directly unit-tested -------------------------------
    static QByteArray schemeName();
    // file:///a/b%20c.mp4 → omapresent-media:///a/b%20c.mp4. Anything that is
    // not a local video file URL comes back unchanged.
    static QString urlForFile(const QString &fileUrl);
    // The file a request names, or empty when this handler will not serve it.
    static QString localPathFor(const QUrl &requestUrl);
    static bool isVideoPath(const QString &path);
    static QByteArray contentTypeFor(const QString &path);
};
