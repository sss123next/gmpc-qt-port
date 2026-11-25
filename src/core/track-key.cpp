/**
 * @file track-key.cpp
 * @brief Реализация TrackKey и computeTrackRevision.
 */

#include "track-key.h"
#include "playlist-model.h"  // SongEntry

quint32 computeTrackRevision(const SongEntry &song)
{
    if (song.id < 0)
        return 0;

    // Хешируем только мутабельные теги стрима — title, name, artist, album, comment.
    // Это те поля, которые MPD обновляет при получении ICY-метаданных.
    // Для локальных файлов они не меняются, но хеш всё равно корректен.
    static_assert(sizeof(quint32) >= sizeof(uint));
    uint h = qHash(song.title);
    h = qHash(song.name, h);
    h = qHash(song.artist, h);
    h = qHash(song.album, h);
    h = qHash(song.comment, h);
    return static_cast<quint32>(h);
}
