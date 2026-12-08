#include "mediascheme.h"

#include <QFile>
#include <QFileInfo>
#include <QQuickWebEngineProfile>
#include <QUrl>
#include <QWebEngineUrlRequestJob>
#include <QWebEngineUrlScheme>

namespace {

const QByteArray kScheme = QByteArrayLiteral("omapresent-media");

}  // namespace

MediaScheme::MediaScheme(QObject *parent) : QWebEngineUrlSchemeHandler(parent) {}

QByteArray MediaScheme::schemeName() { return kScheme; }

void MediaScheme::registerScheme() {
    if (QWebEngineUrlScheme::schemeByName(kScheme) != QWebEngineUrlScheme())
        return;
    QWebEngineUrlScheme scheme(kScheme);
    scheme.setSyntax(QWebEngineUrlScheme::Syntax::Path);
    // Secure, so the page treats it like its own content; deliberately not
    // LocalScheme, which is the very class of URL the page is refused.
    scheme.setFlags(QWebEngineUrlScheme::SecureScheme);
    QWebEngineUrlScheme::registerScheme(scheme);
}

void MediaScheme::installOnDefaultProfile(QObject *owner) {
    QQuickWebEngineProfile *profile = QQuickWebEngineProfile::defaultProfile();
    if (!profile || profile->urlSchemeHandler(kScheme))
        return;
    profile->installUrlSchemeHandler(kScheme, new MediaScheme(owner));
}

bool MediaScheme::isVideoPath(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QStringLiteral("mp4") || suffix == QStringLiteral("webm")
        || suffix == QStringLiteral("mov");
}

QByteArray MediaScheme::contentTypeFor(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    if (suffix == QStringLiteral("webm"))
        return QByteArrayLiteral("video/webm");
    if (suffix == QStringLiteral("mov"))
        return QByteArrayLiteral("video/quicktime");
    return QByteArrayLiteral("video/mp4");
}

QString MediaScheme::urlForFile(const QString &fileUrl) {
    const QUrl url(fileUrl);
    if (!url.isLocalFile() || !isVideoPath(url.toLocalFile()))
        return fileUrl;
    QUrl media;
    media.setScheme(QString::fromLatin1(kScheme));
    media.setPath(url.path());
    // "omapresent-media:/a/b.mp4" and "…:///a/b.mp4" are the same URL; write
    // the form that reads like the file: URL it stands for.
    return QString::fromLatin1(kScheme) + QStringLiteral("://")
        + QString::fromLatin1(media.toEncoded(QUrl::RemoveScheme | QUrl::FullyEncoded));
}

QString MediaScheme::localPathFor(const QUrl &requestUrl) {
    if (requestUrl.scheme() != QString::fromLatin1(kScheme))
        return {};
    if (!requestUrl.host().isEmpty())
        return {};
    const QString path = requestUrl.path(QUrl::FullyDecoded);
    if (!path.startsWith(u'/') || path.contains(QChar(0)) || !isVideoPath(path))
        return {};
    const QFileInfo info(path);
    if (!info.isFile() || !info.isReadable())
        return {};
    return info.absoluteFilePath();
}

void MediaScheme::requestStarted(QWebEngineUrlRequestJob *job) {
    if (job->requestMethod() != QByteArrayLiteral("GET")) {
        job->fail(QWebEngineUrlRequestJob::RequestDenied);
        return;
    }
    // Only the renderer page plays local files. A hosted player in an iframe
    // has an http(s) origin and gets nothing.
    if (job->initiator().scheme() != QStringLiteral("qrc")) {
        job->fail(QWebEngineUrlRequestJob::RequestDenied);
        return;
    }
    const QString path = localPathFor(job->requestUrl());
    if (path.isEmpty()) {
        job->fail(QWebEngineUrlRequestJob::UrlNotFound);
        return;
    }
    auto *file = new QFile(path, job);
    if (!file->open(QIODevice::ReadOnly)) {
        job->fail(QWebEngineUrlRequestJob::RequestFailed);
        return;
    }
    job->reply(contentTypeFor(path), file);
}
