#pragma once

/**
 * @file track-album-resolver.h
 * @brief Resolves the release an artist+title belongs to (no API key required).
 *
 * Radio streams carry an ICY StreamTitle but no Album tag, and every cover
 * provider is keyed on artist+album.  This resolver asks the public iTunes
 * Search API for the *track* and reports the parent release's name, so the
 * normal cover cascade and the "cover:artist:album" cache then work exactly as
 * they do for files.  Only the album title is taken from the reply — the
 * artwork itself comes from the cascade (MusicBrainz/CAA first, i.e. the best
 * quality available).
 *
 * API docs: https://developer.apple.com/library/archive/documentation/AudioVideo/Conceptual/iTuneSearchAPI/
 */

#include <QObject>
#include <QByteArray>
#include <QString>

class AsyncDownload;

/// Looks up the album of a track through the iTunes Search API.
class TrackAlbumResolver : public QObject {
    Q_OBJECT
public:
    explicit TrackAlbumResolver(QObject *parent = nullptr);
    ~TrackAlbumResolver() override;

    /// Use a custom downloader (for test injection).
    void setDownloader(AsyncDownload *dl);

    /// Look up the release containing @a artist / @a title.
    void resolve(const QString &artist, const QString &title);

    /** @brief Pull the album out of an iTunes "entity=song" reply.
     *
     *  Takes the first song whose artistName is the one we asked about.  A
     *  mismatch is treated as "no answer": for a radio stream a wrong album
     *  means a wrong cover, which is worse than none.
     *
     *  Empty on no results, no usable collectionName or artist mismatch. */
    static QString parseAlbum(const QString &artist, const QByteArray &data);

signals:
    void albumFound(const QString &album);
    void notFound();
    void error(const QString &message);

public:   // ── Test seams (exposed for unit testing, no network) ──────────
    void testInjectSearchReply(bool ok, const QByteArray &data)
        { onSearchReply(ok, data); }
    /// Set the searched artist/title (needed before testInjectSearchReply).
    void testSetSearched(const QString &artist, const QString &title)
        { searchedArtist_ = artist; searchedTitle_ = title; }

private:
    void onSearchReply(bool ok, const QByteArray &data);

    AsyncDownload *dl_ = nullptr;
    bool ownsDl_ = true;
    QString searchedArtist_;
    QString searchedTitle_;
};
