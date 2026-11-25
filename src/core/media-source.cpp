/**
 * @file media-source.cpp
 * @brief Реализация классификации источников медиа.
 */

#include "media-source.h"

#include <QDir>
#include <QUrl>
#include <QFileInfo>

// ── Внутренний список схем ──────────────────────────────────────────────────

/// Схемы, относящиеся к удалённым хранилищам (RemoteFile).
static const QStringList kRemoteFileSchemes = {
    QStringLiteral("nfs"), QStringLiteral("smb"),
    QStringLiteral("webdav"), QStringLiteral("davs"),
    QStringLiteral("ftp"),
    QStringLiteral("upnp"),
    // mount-префиксы MPD
};

/// Схемы, относящиеся к живым потокам (RemoteStream).
static const QStringList kRemoteStreamSchemes = {
    QStringLiteral("http"), QStringLiteral("https"),
    QStringLiteral("rtmp"), QStringLiteral("rtmps"),
    QStringLiteral("rtmpt"), QStringLiteral("rtsp"),
    QStringLiteral("rtp"),
    QStringLiteral("mms"), QStringLiteral("mmst"),
    QStringLiteral("bcast"),
    QStringLiteral("icy"),
};

/// Проверка: является ли схема известной схемой потока/файла?
static bool schemeInList(const QString &scheme, const QStringList &list)
{
    for (const QString &s : list) {
        if (scheme == s)
            return true;
    }
    return false;
}

// ── classifySource ──────────────────────────────────────────────────────────

MediaSource classifySource(const QString &uri, bool localTransport)
{
    MediaSource ms;
    ms.uri = uri;

    if (uri.isEmpty())
        return ms;

    // Пробуем выделить схему
    const int colonPos = uri.indexOf(QLatin1Char(':'));
    if (colonPos <= 0) {
        // Нет схемы → локальный файл (если musicDirectory задан, проверяет вызывающий)
        ms.kind = SourceKind::Local;
        return ms;
    }

    const QString scheme = uri.left(colonPos).toLower();

    // Windows: один символ перед ':' — это диск (C:), не схема
    if (scheme.length() == 1 && scheme[0].isLetter()) {
        ms.kind = SourceKind::Local;
        return ms;
    }

    ms.scheme = scheme;

    // Парсим host из URI
    const QUrl url(uri);
    if (url.isValid() && !url.host().isEmpty())
        ms.host = url.host();

    // file: URI → локальный только при unix-сокете
    if (scheme == QStringLiteral("file")) {
        if (localTransport) {
            ms.kind = SourceKind::Local;
            return ms;
        }
        ms.kind = SourceKind::RemoteFile;
        return ms;
    }

    // mount: префикс → удалённое хранилище
    if (scheme.startsWith(QStringLiteral("mount"))) {
        ms.kind = SourceKind::RemoteFile;
        return ms;
    }

    // Определяем по спискам
    if (schemeInList(scheme, kRemoteStreamSchemes)) {
        ms.kind = SourceKind::RemoteStream;
        return ms;
    }

    if (schemeInList(scheme, kRemoteFileSchemes)) {
        ms.kind = SourceKind::RemoteFile;
        return ms;
    }

    // Неизвестная схема → Unknown (безопасное поведение: как RemoteStream)
    ms.kind = SourceKind::Unknown;
    return ms;
}

// ── sourceAllowsDiskMetadata ────────────────────────────────────────────────

bool sourceAllowsDiskMetadata(const MediaSource &s, const QString &musicDir)
{
    if (s.kind != SourceKind::Local)
        return false;
    if (musicDir.isEmpty())
        return false;
    return true;
}
