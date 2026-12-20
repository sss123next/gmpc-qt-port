#include "metadata-manager.h"
#include "cover-provider.h"
#include "cache-sqlite.h"
#include "providers/lyrdb.h"
#include "providers/lyrics-ovh.h"
#include "providers/track-album-resolver.h"
#include "tag-reader.h"
#include "core/config.h"
#include "core/stream-meta.h"

#include <QFileInfo>
#include <QRegularExpression>
#include <QtConcurrent>
#include <QFutureWatcher>

// ── Static helpers ───────────────────────────────────────────────────────────

/// Heuristic: text starts with '<' followed by an ASCII letter → XML.
static bool looksLikeXml(const QString &text)
{
    return text.trimmed().startsWith('<') && text.size() > 1
        && text.trimmed().at(1).isLetter();
}

/// Cache key for the stream track→release mapping (same SQLite as covers).
static QString albumLookupKey(const QString &artist, const QString &title)
{
    return QStringLiteral("album:%1:%2").arg(artist, title);
}

/// Quick-and-dirty XML tag stripper for backward-compat cache entries.
static QString stripXmlTags(const QString &xml)
{
    QString out = xml;
    out.remove(QRegularExpression("<\\?xml[^>]*\\?>"));
    out.replace(QRegularExpression("<br\\s*/?>"), "\n");
    out.remove(QRegularExpression("<[^>]*>"));
    out.replace("&amp;", "&");
    out.replace("&lt;", "<");
    out.replace("&gt;", ">");
    out.replace("&quot;", "\"");
    out.replace("&apos;", "'");
    out = out.trimmed();
    out.replace(QRegularExpression("\\n{3,}"), "\n\n");
    return out;
}

MetadataManager::MetadataManager(const QString &cachePath,
                                 const QString &lastFmApiKey,
                                 const QString &discogsToken,
                                 const QString &musicDir,
                                 QObject *parent)
    : QObject(parent)
    , coverProvider_(new CoverProvider(lastFmApiKey, discogsToken, cachePath, musicDir, this))
    , lyricsProvider_(new LrcLibProvider(this))
    , lrcRedProvider_(new LrcRedProvider(this))
    , lrcmuxProvider_(new LrcmuxProvider(this))
    , unisonProvider_(new UnisonProvider(this))
    , lyricsFallback_(new LyricsOvhProvider(this))
    , albumResolver_(new TrackAlbumResolver(this))
    , cache_(new CacheSqlite(cachePath))
    , musicDir_(musicDir)
{
    // Forward cover signals — stash artist/album is done in requestCover
    connect(coverProvider_, &CoverProvider::coverReady, this,
            [this](const QByteArray &data) {
                if (!pendingArtist_.isEmpty()) {
                    onCoverData(pendingArtist_, pendingAlbum_, data);
                    pendingArtist_.clear();
                    pendingAlbum_.clear();
                    refreshingCover_ = false;
                }
            });

    connect(coverProvider_, &CoverProvider::notFound, this,
            [this]() {
                if (!pendingArtist_.isEmpty()) {
                    // During a refresh, keep old cache/display on failure.
                    if (!refreshingCover_)
                        emit coverNotFound(pendingArtist_, pendingEmitAlbum_);
                    pendingArtist_.clear();
                    pendingAlbum_.clear();
                    refreshingCover_ = false;
                }
            });

    // Релиз для стрима достигнут (или нет) — продолжаем тот же COVER-запрос.
    connect(albumResolver_, &TrackAlbumResolver::albumFound, this,
            [this](const QString &album) { onAlbumResolved(album); });
    connect(albumResolver_, &TrackAlbumResolver::notFound, this,
            [this]() { onAlbumResolved(QString()); });
    connect(albumResolver_, &TrackAlbumResolver::error, this,
            [this](const QString &msg) {
                emit error(msg);
                onAlbumResolved(QString());
            });

    // Forward lyrics signals
    connect(lyricsProvider_, &LrcLibProvider::lyricsFound, this,
            [this](const QString &plain, const QString &synced) {
                // Prefer plain text over synced — synced may be raw TTML/XML
                // (lrc.red, Unison) that is unreadable in a plain-text viewer.
                QString text = plain.isEmpty() ? synced : plain;
                if (!pendingArtistLyrics_.isEmpty()) {
                    // Cache lyrics
                    cachePut(QString("lyrics:%1:%2")
                             .arg(pendingArtistLyrics_, pendingTitleLyrics_),
                             text.toUtf8());
                    emit lyricsReady(pendingArtistLyrics_, pendingTitleLyrics_, text);
                    pendingArtistLyrics_.clear();
                    pendingTitleLyrics_.clear();
                    refreshingLyrics_ = false;
                }
            });

    // When LrcLib fails, try lrc.red
    connect(lyricsProvider_, &LrcLibProvider::notFound, this,
            [this]() {
                if (!pendingArtistLyrics_.isEmpty()) {
                    lrcRedProvider_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    connect(lyricsProvider_, &LrcLibProvider::error, this,
            [this](const QString &msg) {
                // Fall through to next provider on error too
                if (!pendingArtistLyrics_.isEmpty()) {
                    lrcRedProvider_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    // ── lrc.red ────────────────────────────────────────────────────
    connect(lrcRedProvider_, &LrcRedProvider::lyricsFound, this,
            [this](const QString &plain, const QString &synced) {
                QString text = plain.isEmpty() ? synced : plain;
                if (!pendingArtistLyrics_.isEmpty()) {
                    cachePut(QString("lyrics:%1:%2")
                             .arg(pendingArtistLyrics_, pendingTitleLyrics_),
                             text.toUtf8());
                    emit lyricsReady(pendingArtistLyrics_, pendingTitleLyrics_, text);
                    pendingArtistLyrics_.clear();
                    pendingTitleLyrics_.clear();
                    refreshingLyrics_ = false;
                }
            });

    connect(lrcRedProvider_, &LrcRedProvider::notFound, this,
            [this]() {
                if (!pendingArtistLyrics_.isEmpty()) {
                    lrcmuxProvider_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    connect(lrcRedProvider_, &LrcRedProvider::error, this,
            [this](const QString &msg) {
                emit error(msg);
                if (!pendingArtistLyrics_.isEmpty()) {
                    lrcmuxProvider_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    // ── Lrcmux ─────────────────────────────────────────────────────
    connect(lrcmuxProvider_, &LrcmuxProvider::lyricsFound, this,
            [this](const QString &plain, const QString &synced) {
                QString text = plain.isEmpty() ? synced : plain;
                if (!pendingArtistLyrics_.isEmpty()) {
                    cachePut(QString("lyrics:%1:%2")
                             .arg(pendingArtistLyrics_, pendingTitleLyrics_),
                             text.toUtf8());
                    emit lyricsReady(pendingArtistLyrics_, pendingTitleLyrics_, text);
                    pendingArtistLyrics_.clear();
                    pendingTitleLyrics_.clear();
                    refreshingLyrics_ = false;
                }
            });

    connect(lrcmuxProvider_, &LrcmuxProvider::notFound, this,
            [this]() {
                if (!pendingArtistLyrics_.isEmpty()) {
                    unisonProvider_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    connect(lrcmuxProvider_, &LrcmuxProvider::error, this,
            [this](const QString &msg) {
                emit error(msg);
                if (!pendingArtistLyrics_.isEmpty()) {
                    unisonProvider_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    // ── Unison ─────────────────────────────────────────────────────
    connect(unisonProvider_, &UnisonProvider::lyricsFound, this,
            [this](const QString &plain, const QString &synced) {
                QString text = plain.isEmpty() ? synced : plain;
                if (!pendingArtistLyrics_.isEmpty()) {
                    cachePut(QString("lyrics:%1:%2")
                             .arg(pendingArtistLyrics_, pendingTitleLyrics_),
                             text.toUtf8());
                    emit lyricsReady(pendingArtistLyrics_, pendingTitleLyrics_, text);
                    pendingArtistLyrics_.clear();
                    pendingTitleLyrics_.clear();
                    refreshingLyrics_ = false;
                }
            });

    connect(unisonProvider_, &UnisonProvider::notFound, this,
            [this]() {
                if (!pendingArtistLyrics_.isEmpty()) {
                    lyricsFallback_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    connect(unisonProvider_, &UnisonProvider::error, this,
            [this](const QString &msg) {
                emit error(msg);
                if (!pendingArtistLyrics_.isEmpty()) {
                    lyricsFallback_->fetchLyrics(pendingArtistLyrics_,
                                                  pendingTitleLyrics_);
                }
            });

    // Forward Unison attribution info.
    connect(unisonProvider_, &UnisonProvider::attributionInfo, this,
            &MetadataManager::lyricsAttribution);

    // ── Lyrics.ovh fallback ─────────────────────────────────────────
    connect(lyricsFallback_, &LyricsOvhProvider::lyricsFound, this,
            [this](const QString &plain) {
                if (!pendingArtistLyrics_.isEmpty()) {
                    cachePut(QString("lyrics:%1:%2")
                             .arg(pendingArtistLyrics_, pendingTitleLyrics_),
                             plain.toUtf8());
                    emit lyricsReady(pendingArtistLyrics_, pendingTitleLyrics_, plain);
                    pendingArtistLyrics_.clear();
                    pendingTitleLyrics_.clear();
                    refreshingLyrics_ = false;
                }
            });

    connect(lyricsFallback_, &LyricsOvhProvider::notFound, this,
            [this]() {
                if (!pendingArtistLyrics_.isEmpty()) {
                    // During a refresh, keep old cache/display on failure.
                    if (!refreshingLyrics_)
                        emit lyricsNotFound(pendingArtistLyrics_, pendingTitleLyrics_);
                    pendingArtistLyrics_.clear();
                    pendingTitleLyrics_.clear();
                    refreshingLyrics_ = false;
                }
            });

    connect(lyricsFallback_, &LyricsOvhProvider::error, this,
            [this](const QString &msg) {
                emit error(msg);
            });
}

MetadataManager::~MetadataManager()
{
    delete cache_;
}

void MetadataManager::requestCover(const QString &artist, const QString &album,
                                   const QString &uri, const QString &title)
{
    const auto &cfg = Config::instance();
    if (!cfg.metadataEnabled())
        return;

    pendingEmitAlbum_ = album;

    // У радио album пуст, а весь каскад обложек (как и кеш cover:artist:album)
    // ключуется парой artist/album: без альбома не находится ничего, даже когда
    // трэк есть в локальной библиотеке.  Сначала достигаем релиз по трэку —
    // дальше идёт штатная дорога, и обложка общего кеша не минует.
    if (maybeResolveAlbum(artist, album, uri, title, /*skipCache=*/false))
        return;

    startCoverFetch(artist, album, uri, /*skipCache=*/false);
}

bool MetadataManager::maybeResolveAlbum(const QString &artist, const QString &album,
                                       const QString &uri, const QString &title,
                                       bool skipCache)
{
    // Только стримы без альбома: локальные файлы идут ровно той же дорогой,
    // что и до появления этого шага.
    if (!album.isEmpty() || artist.isEmpty() || !StreamMeta::isStreamUri(uri))
        return false;

    // Ни релиза, ни трэка, по которому его достать, либо сеть выключена:
    // каскад с пустым album — лотерея, а не поиск (провайдеры ищут по
    // artist+album и на пустом альбоме отдают первый попавшийся релиз
    // артиста, который затем надолго осядет в кеше).
    if (title.isEmpty() || !Config::instance().metadataOnline()) {
        finishCoverAsNotFound(artist);
        return true;
    }

    // Соответствие трэк→релиз кешуем там же, где обложки: один и тот же
    // заголовок в эфире возвращается часто, а онлайновый запрос нужен только
    // ради имени альбома.
    const QByteArray known = cache_->get(albumLookupKey(artist, title));
    if (!known.isEmpty()) {
        startCoverFetch(artist, QString::fromUtf8(known), uri, skipCache);
        return true;
    }

    // Тот же трэк уже резолвится — второй запрос его же не перезапускаем
    // (два потребителя одного трэка иначе отменили бы запрос друг друга).
    if (resolvingAlbum_ && pendingArtist_ == artist && pendingTitleCover_ == title)
        return true;

    pendingArtist_ = artist;
    pendingAlbum_.clear();
    pendingTitleCover_ = title;
    pendingCoverUri_ = uri;
    pendingCoverSkipCache_ = skipCache;
    resolvingAlbum_ = true;

    albumResolver_->resolve(artist, title);
    return true;
}

void MetadataManager::onAlbumResolved(const QString &album)
{
    if (!resolvingAlbum_)
        return;   // слот уже перешёл к другому запросу
    resolvingAlbum_ = false;

    const QString title = pendingTitleCover_;
    pendingTitleCover_.clear();

    if (!album.isEmpty()) {
        cache_->put(albumLookupKey(pendingArtist_, title), album.toUtf8());
        startCoverFetch(pendingArtist_, album, pendingCoverUri_, pendingCoverSkipCache_);
        return;
    }

    // Релиз не нашли — каскаду не на чем ключоваться.
    finishCoverAsNotFound(pendingArtist_);
}

void MetadataManager::finishCoverAsNotFound(const QString &artist)
{
    // При принудительном обновлении прежнюю обложку не сбрасываем — как и
    // тогда, когда провайдеры каскада ничего не принесли.
    if (!refreshingCover_)
        emit coverNotFound(artist, pendingEmitAlbum_);
    pendingArtist_.clear();
    pendingAlbum_.clear();
    refreshingCover_ = false;
}

void MetadataManager::startCoverFetch(const QString &artist, const QString &album,
                                      const QString &uri, bool skipCache)
{
    // Слот запроса переходит к каскаду: разрешение релиза больше не нужно.
    resolvingAlbum_ = false;
    pendingTitleCover_.clear();
    pendingCoverUri_.clear();
    pendingCoverSkipCache_ = false;

    // Check cache first.  Разрешённый по трэку альбом — полноценный ключ:
    // ту же картинку переиспользует локальная библиотека с этим альбомом.
    if (!skipCache && !album.isEmpty()) {
        QByteArray cached = cache_->get(QString("cover:%1:%2").arg(artist, album));
        if (!cached.isEmpty()) {
            emit coverReady(artist, pendingEmitAlbum_, cached);
            return;
        }
    }

    // Тот же artist/album уже в полёте — не обрываем и не перезапускаем.
    // Иначе два потребителя (coverWidget_ и nowPlaying_->cover_),
    // вызывающие requestCover для одного трэка, будут каскадно отменять
    // друг друга через AsyncDownload::cancel(), удваивая время загрузки.
    if (!skipCache && pendingArtist_ == artist && pendingAlbum_ == album)
        return;

    // Stash for signal forwarding
    pendingArtist_ = artist;
    pendingAlbum_  = album;

    // Forward to CoverProvider (which handles local files first, then cascade)
    coverProvider_->fetchCover(artist, album, uri, skipCache);
}

void MetadataManager::requestLyrics(const QString &artist, const QString &title,
                                     const QString &uri)
{
    const auto &cfg = Config::instance();
    if (!cfg.metadataEnabled()) {
        emit lyricsNotFound(artist, title);
        return;
    }

    QString key = QString("lyrics:%1:%2").arg(artist, title);
    QByteArray cached = cache_->get(key);
    if (!cached.isEmpty()) {
        // Backward compat: old cache may contain raw TTML/XML from synced
        // lyrics.  Strip tags so the user doesn't see <tt><span>… in UI.
        QString text = QString::fromUtf8(cached);
        if (looksLikeXml(text))
            text = stripXmlTags(text);
        emit lyricsReady(artist, title, text);
        return;
    }

    // Try embedded lyrics from the audio file's own tags before hitting
    // the network — many files carry USLT or LYRICS tag.
    // Skip for remote streams (no local file to read tags from) and for a remote
    // player: here music_directory is a path on somebody else's machine.
    if (cfg.metadataLocal() && playerIsLocal_ && !uri.isEmpty() && !musicDir_.isEmpty()
        && !StreamMeta::isStreamUri(uri)) {
        const QString absPath = musicDir_ + QLatin1Char('/') + uri;

        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this,
                [this, watcher, key, artist, title]() {
                    const QString embedded = watcher->result();
                    watcher->deleteLater();
                    if (!embedded.isEmpty()) {
                        cachePut(key, embedded.toUtf8());
                        emit lyricsReady(artist, title, embedded);
                    } else if (Config::instance().metadataOnline()) {
                        pendingArtistLyrics_ = artist;
                        pendingTitleLyrics_ = title;
                        lyricsProvider_->fetchLyrics(artist, title);
                    } else {
                        emit lyricsNotFound(artist, title);
                    }
                });
        watcher->setFuture(QtConcurrent::run([absPath]() {
            return readEmbeddedLyrics(absPath);
        }));
        return;
    }

    if (!cfg.metadataOnline()) {
        emit lyricsNotFound(artist, title);
        return;
    }

    // Stash for later forwarding
    pendingArtistLyrics_ = artist;
    pendingTitleLyrics_ = title;

    lyricsProvider_->fetchLyrics(artist, title);
}

void MetadataManager::setMusicDir(const QString &dir)
{
    musicDir_ = dir;
    coverProvider_->setMusicDir(dir);
}

void MetadataManager::setPlayerLocal(bool local)
{
    playerIsLocal_ = local;
    coverProvider_->setPlayerLocal(local);
}

void MetadataManager::refreshCover(const QString &artist, const QString &album,
                                   const QString &uri, const QString &title)
{
    if (!Config::instance().metadataEnabled())
        return;

    // Mark as refresh so notFound doesn't destroy existing cache/display.
    refreshingCover_ = true;
    pendingEmitAlbum_ = album;

    // Стриму нужен релиз — без него каскаду нечего ключовать.  Алгоритм
    // обновления при этом тот же: skipCache доходит до CoverProvider.
    if (maybeResolveAlbum(artist, album, uri, title, /*skipCache=*/true))
        return;

    // Bypass pending dedup and the caches via the skipCache flag.
    startCoverFetch(artist, album, uri, /*skipCache=*/true);
}

void MetadataManager::refreshLyrics(const QString &artist, const QString &title,
                                    const QString &uri)
{
    if (!Config::instance().metadataEnabled())
        return;

    refreshingLyrics_ = true;

    // Bypass requestLyrics' cache check: stash pending and call the
    // first provider directly.  The fallback chain still works on notFound.
    pendingArtistLyrics_ = artist;
    pendingTitleLyrics_ = title;

    // Try embedded first (loaded on thread pool).  Skipped for remote streams —
    // no file on disk whose tags could be read — and for a remote player the file
    // is not on this disk either, only its path is.
    bool triedEmbedded = false;
    if (playerIsLocal_ && !uri.isEmpty() && !musicDir_.isEmpty()
        && !StreamMeta::isStreamUri(uri)) {
        const QString absPath = musicDir_ + QLatin1Char('/') + uri;
        triedEmbedded = true;

        auto *watcher = new QFutureWatcher<QString>(this);
        connect(watcher, &QFutureWatcher<QString>::finished, this,
                [this, watcher, artist, title]() {
                    const QString embedded = watcher->result();
                    watcher->deleteLater();
                    if (!embedded.isEmpty()) {
                        cachePut(QString("lyrics:%1:%2").arg(artist, title),
                                 embedded.toUtf8());
                        emit lyricsReady(artist, title, embedded);
                        return;
                    }
                    // Embedded miss — continue to online if configured.
                    if (Config::instance().metadataOnline()) {
                        lyricsProvider_->fetchLyrics(artist, title);
                    } else {
                        pendingArtistLyrics_.clear();
                        pendingTitleLyrics_.clear();
                        refreshingLyrics_ = false;
                    }
                });
        watcher->setFuture(QtConcurrent::run([absPath]() {
            return readEmbeddedLyrics(absPath);
        }));
        return;
    }

    if (!Config::instance().metadataOnline()) {
        // Nothing online and embedded failed — keep old cache/display.
        pendingArtistLyrics_.clear();
        pendingTitleLyrics_.clear();
        refreshingLyrics_ = false;
        return;
    }

    lyricsProvider_->fetchLyrics(artist, title);
}

void MetadataManager::onCoverData(const QString &artist, const QString &album,
                                  const QByteArray &data)
{
    cache_->put(QString("cover:%1:%2").arg(artist, album), data);
    // album — то, под чем реально искали (для стрима — разрешённый релиз);
    // клиентам отвечаем их же запросом, см. pendingEmitAlbum_.
    emit coverReady(artist, pendingEmitAlbum_, data);
}

void MetadataManager::onCoverNotFound(const QString &artist, const QString &album)
{
    emit coverNotFound(artist, album);
}

// ── Helper (private) ────────────────────────────────────────────────────────

void MetadataManager::cachePut(const QString &key, const QByteArray &data)
{
    cache_->put(key, data);
}
