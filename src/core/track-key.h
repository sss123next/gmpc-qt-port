#pragma once

/**
 * @file track-key.h
 * @brief Идентификация трэка с детекцией изменений (ревизия).
 *
 * Для живых стримов (http/rtmp/…) теги могут мутировать без смены songid.
 * TrackKey добавляет revision — хеш мутабельных тегов, чтобы UI и MPRIS
 * реагировали на смену «песни» внутри одного стрима.
 */

#include <QString>
#include <QHash>
#include <cstdint>

struct SongEntry;

/// Идентификатор трэка, учитывающий мутацию тегов стрима.
struct TrackKey {
    int     songId   = -1;   ///< MPD song id (-1 = ничего не играет)
    QString uri;             ///< file/URI трэка
    quint32 revision = 0;    ///< хеш мутабельных тегов; 0 = не менялся

    bool operator==(const TrackKey &other) const noexcept = default;
    bool operator!=(const TrackKey &other) const noexcept = default;
};

/** @brief Вычислить ревизию трэка.
 *
 *  Хеширует набор тегов, которые могут мутировать у живого стрима:
 *  title, name, artist, album, comment.
 *  Для локальных файлов (и вообще когда теги стабильны) хеш будет
 *  одинаковым при каждом вызове — это норма: TrackKey::operator==
 *  корректно работает с постоянной ревизией.
 *
 *  @returns хеш тегов (0, если song пуст или songId < 0).
 */
[[nodiscard]] quint32 computeTrackRevision(const SongEntry &song);
