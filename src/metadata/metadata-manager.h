#pragma once

/**
 * @file metadata-manager.h
 * @brief Orchestrator for metadata and cover-art retrieval.
 *
 * Coordinates CoverProvider and lyric fetchers.  Clients connect
 * to coverReady() / lyricsReady() and call requestCover() / requestLyrics().
 *
 * Implicitly shares the AsyncDownload instance across sub-providers
 * so that concurrent requests are serialised per-manager.
 */

#include <QObject>
#include <QByteArray>
#include <QString>

class CoverProvider;
class LrcLibProvider;
class LrcRedProvider;
class LrcmuxProvider;
class UnisonProvider;
class LyricsOvhProvider;
class CacheSqlite;
class TrackAlbumResolver;

/// Central coordinator for metadata fetching and caching.
class MetadataManager : public QObject {
    Q_OBJECT
public:
    /// @param cachePath     Path to the SQLite cache database.
    /// @param lastFmApiKey  API key for Last.FM (empty = disabled).
    /// @param discogsToken  Discogs personal access token (empty = unauthenticated).
    /// @param musicDir      MPD music directory (for local cover file lookup). Empty = skip.
    explicit MetadataManager(const QString &cachePath,
                             const QString &lastFmApiKey,
                             const QString &discogsToken,
                             const QString &musicDir = QString(),
                             QObject *parent = nullptr);

    ~MetadataManager() override;

    /** @brief Start a cover-art fetch.  May return cached data immediately.
     *  @param uri    Song file URI from MPD (relative to music dir), for local
     *                file lookup.  Empty string skips local file search.
     *  @param title  Track title, used only to resolve the album of a remote
     *                stream that carries no Album tag (see coverReady()). */
    void requestCover(const QString &artist, const QString &album,
                      const QString &uri = QString(),
                      const QString &title = QString());

    /// Start a lyrics fetch.
    /// @param uri  Song file URI from MPD, for embedded-tag lookup. Empty = skip.
    void requestLyrics(const QString &artist, const QString &title,
                       const QString &uri = QString());

    /** @brief Update music directory for local cover file lookup.
     *  Passes through to CoverProvider::setMusicDir(). */
    void setMusicDir(const QString &dir);

    /** @brief Report whether the player's files live on this machine.
     *
     *  Lyrics and cover art carried by the file's own tags are worth reading only
     *  when musicDir_ is a path of this machine; for a remote player the same path
     *  belongs to another computer.  Forwarded to CoverProvider, kept here for the
     *  embedded-lyrics gates.  Defaults to true — see CoverProvider::setPlayerLocal(). */
    void setPlayerLocal(bool local);

    /** @brief Force re-fetch cover: invalidates cache and runs full provider pipeline.
     *  Emits coverReady/coverNotFound when done.
     *  @param title  See requestCover() — resolves a stream's album again. */
    void refreshCover(const QString &artist, const QString &album,
                      const QString &uri = QString(),
                      const QString &title = QString());
    /** @brief Force re-fetch lyrics: invalidates cache and runs full provider pipeline.
     *  Emits lyricsReady/lyricsNotFound when done. */
    void refreshLyrics(const QString &artist, const QString &title,
                       const QString &uri = QString());

signals:
    /** @brief Cover image data is ready.
     *
     *  artist/album echo *what the client asked for*, not what was looked up:
     *  a radio stream has no Album tag, so its request comes back as
     *  coverReady(artist, "") even when the fetch resolved a real release to
     *  find the image.  Clients filter this signal by their own request
     *  identity, so leaking the resolved album here would drop the reply.
     */
    void coverReady(const QString &artist, const QString &album,
                    const QByteArray &data);
    /// Emitted when cover not found in any provider (identity as asked).
    void coverNotFound(const QString &artist, const QString &album);

    /// Emitted when lyrics text is ready.
    void lyricsReady(const QString &artist, const QString &title,
                     const QString &lyrics);
    /// Emitted when lyrics not found.
    void lyricsNotFound(const QString &artist, const QString &title);

    /// Emitted on any provider error (for logging / UI).
    void error(const QString &message);

    /// Emitted when Unison provides attribution info (must credit in UI).
    void lyricsAttribution(const QString &unisonUrl,
                           const QString &submitterName,
                           const QString &submitterUrl);

private:
    void onCoverData(const QString &artist, const QString &album,
                     const QByteArray &data);
    void onCoverNotFound(const QString &artist, const QString &album);
    void cachePut(const QString &key, const QByteArray &data);

    /** @brief Hand a resolved artist/album pair to the cover cascade.
     *
     *  Separated from requestCover() because a stream request may have to wait
     *  for an album lookup first; both paths end up here. */
    void startCoverFetch(const QString &artist, const QString &album,
                         const QString &uri, bool skipCache);

    /** @brief Start an online release lookup for a tag-less stream.
     *
     *  Only remote streams with an artist and title but no album take this
     *  path, so local files keep their exact previous behaviour.
     *  @return true when the lookup (or its cached answer) took the request
     *          over — the caller must not fetch anything. */
    bool maybeResolveAlbum(const QString &artist, const QString &album,
                           const QString &uri, const QString &title,
                           bool skipCache);
    /// Completes a cover request that waited on the album lookup.
    /// Empty @a album means "no release found": the request ends as not-found.
    void onAlbumResolved(const QString &album);
    /** @brief Ends a cover request that can never reach the cascade.
     *
     *  Every cover provider searches by artist *and* album, so a request with
     *  no album would either find nothing or the first unrelated release by
     *  that artist — and cache it under this track.  Reporting "not found" is
     *  the honest answer; @a artist keeps the identity the client asked with. */
    void finishCoverAsNotFound(const QString &artist);

    CoverProvider    *coverProvider_ = nullptr;
    LrcLibProvider   *lyricsProvider_ = nullptr;
    LrcRedProvider   *lrcRedProvider_ = nullptr;
    LrcmuxProvider   *lrcmuxProvider_ = nullptr;
    UnisonProvider   *unisonProvider_ = nullptr;
    LyricsOvhProvider *lyricsFallback_ = nullptr;
    TrackAlbumResolver *albumResolver_ = nullptr;
    CacheSqlite      *cache_ = nullptr;
    QString           musicDir_;
    /// Файлы плеера на этой машине — читать их теги вообще есть смысл.
    bool              playerIsLocal_ = true;

    // Pending request state for signal forwarding
    QString pendingArtist_;
    QString pendingAlbum_;
    QString pendingArtistLyrics_;
    QString pendingTitleLyrics_;

    // State of the cover request while it waits on the album lookup: the
    // request has to survive the extra round trip and resume afterwards.
    bool resolvingAlbum_ = false;
    QString pendingTitleCover_;      ///< Title whose release is being looked up
    QString pendingCoverUri_;        ///< URI to hand to the cascade afterwards
    bool pendingCoverSkipCache_ = false;

    // Album identity to report back to clients.  Differs from pendingAlbum_
    // only for streams, where pendingAlbum_ holds the release the lookup
    // resolved (the cache key) while clients must keep seeing their own
    // empty-album request.
    QString pendingEmitAlbum_;

    // Refresh-in-progress flags: suppress "not found" emissions on failure
    // so existing cache and display are preserved when re-fetch yields nothing.
    bool refreshingCover_ = false;
    bool refreshingLyrics_ = false;
};

// ── Forward-declare external providers ──────────────────────────────────────
#include "tools/async-download.h"
#include "providers/lyrdb.h"
#include "providers/lrc-red.h"
#include "providers/lrcmux.h"
#include "providers/unison.h"
#include "providers/lyrics-ovh.h"
