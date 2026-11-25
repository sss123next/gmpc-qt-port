#pragma once

/**
 * @file media-source.h
 * @brief Классификация источника трэка (локальный файл / удалённый файл / стрим).
 *
 * Определяет типы источников по URI и транспорту, а также разрешает/запрещает
 * дисковые операции (TagLib, cover.jpg). Чистая логика, без Qt-виджетов и MPD.
 */

#include <QString>

/// Категория источника по его URI и транспортному каналу.
enum class SourceKind {
    Local,        ///< относительный путь внутри music_directory (файл на диске)
    RemoteFile,   ///< удалённое *хранилище*: nfs://, smb://, webdav(s)://, mount:…
    RemoteStream, ///< живой поток: http(s)://, rtmp(s)://, rtsp://, rtp://, icy://, mms://, bcast://
    Unknown,      ///< нераспознанная схема или пустой URI
};

/// Классифицированный источник трэка.
struct MediaSource {
    SourceKind kind = SourceKind::Unknown;
    QString uri;          ///< `file` как его отдал MPD (оригинальный URI)
    QString realUri;      ///< пост-редиректный адрес (RealUri), если получен
    QString scheme;       ///< схема: "http", "smb", …; пусто для Local
    QString host;         ///< хост для удалённых источников; пусто для Local
    bool     live = false; ///< !seekable && длительность неизвестна (живой стрим)

    /** @brief Короткий источник непуст? */
    explicit operator bool() const { return kind != SourceKind::Unknown; }
};

/** @brief Классифицировать URI трэка.
 *
 *  @param uri            `file` как его отдал MPD.
 *  @param localTransport true, если клиент подключён к MPD через unix-сокет:
 *                        только тогда MPD может отдать абсолютный локальный путь.
 *  @returns классифицированный MediaSource.
 */
[[nodiscard]] MediaSource classifySource(const QString &uri, bool localTransport);

/** @brief Можно ли трогать диск для этого источника?
 *
 *  Проверяет, что источник — локальный файл (SourceKind::Local) и musicDir задан.
 *  Единственный гейт для поиска cover.jpg / TagLib.
 *
 *  @param s         классифицированный источник.
 *  @param musicDir  music_directory от сервера MPD (может быть пустым).
 *  @returns true, если диск можно читать.
 */
[[nodiscard]] bool sourceAllowsDiskMetadata(const MediaSource &s, const QString &musicDir);
