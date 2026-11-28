/**
 * @file track-album-resolver.cpp
 * @brief iTunes Search API track→album resolution (see header).
 *
 * Keyless, like the Apple Music cover provider it sits beside.  Unlike that
 * provider it deliberately refuses results whose artist does not match: here a
 * false positive silently attaches another record's artwork to a radio stream
 * and gets written into the cover cache under that identity.
 *
 * Худший случай здесь — не отсутствие обложки, а чужая обложка, сохранённая в
 * кеш под именем станционного трэка: её потом не вытеснить.  Поэтому несоответствие
 * артиста считаем неудачей поиска.
 */

#include "track-album-resolver.h"
#include "tools/async-download.h"

#include <QUrl>
#include <QUrlQuery>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>

// ── Constants ──────────────────────────────────────────────────────────────

/// iTunes Search API endpoint (free, no key).
static const char *kItunesSearch = "https://itunes.apple.com/search";

// ── Constructor / Destructor ───────────────────────────────────────────────

TrackAlbumResolver::TrackAlbumResolver(QObject *parent)
    : QObject(parent), dl_(new AsyncDownload(this))
{
    // Runs ahead of the cover fetch, so keep it snappy.
    dl_->setTimeout(5000, 15000);
}

TrackAlbumResolver::~TrackAlbumResolver()
{
    if (dl_)
        dl_->cancel();
    if (!ownsDl_)
        dl_ = nullptr;
}

void TrackAlbumResolver::setDownloader(AsyncDownload *dl)
{
    if (ownsDl_ && dl_)
        delete dl_;
    dl_ = dl;
    ownsDl_ = false;
}

// ── Public API ─────────────────────────────────────────────────────────────

void TrackAlbumResolver::resolve(const QString &artist, const QString &title)
{
    searchedArtist_ = artist;
    searchedTitle_  = title;

    QUrl url(kItunesSearch);
    QUrlQuery q;
    q.addQueryItem("term", QString("%1 %2").arg(artist, title));
    q.addQueryItem("entity", "song");
    q.addQueryItem("limit", "10");
    q.addQueryItem("country", "us");
    url.setQuery(q);

    dl_->get(url, [this](bool ok, const QByteArray &data) {
        onSearchReply(ok, data);
    });
}

QString TrackAlbumResolver::parseAlbum(const QString &artist, const QByteArray &data)
{
    const QString want = artist.trimmed();
    if (want.isEmpty())
        return QString();
    const QString wantLower = want.toLower();

    QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject())
        return QString();

    const QJsonArray results = doc.object().value("results").toArray();
    for (const auto &item : results) {
        const QJsonObject obj = item.toObject();

        // entity=song: the hit itself is the song ("kind":"song",
        // "wrapperType":"track") and its release rides along in
        // "collectionName".
        const QString kind    = obj.value("kind").toString();
        const QString wrapper = obj.value("wrapperType").toString();
        if (kind != QLatin1String("song") && wrapper != QLatin1String("track"))
            continue;

        const QString album  = obj.value("collectionName").toString().trimmed();
        const QString have   = obj.value("artistName").toString().trimmed();
        if (album.isEmpty() || have.isEmpty())
            continue;

        const QString haveLower = have.toLower();
        if (!haveLower.contains(wantLower) && !wantLower.contains(haveLower))
            continue;

        return album;
    }
    return QString();
}

// ── Response handlers ──────────────────────────────────────────────────────

void TrackAlbumResolver::onSearchReply(bool ok, const QByteArray &data)
{
    if (!ok) {
        emit error(tr("Album lookup: network error"));
        return;
    }

    const QString album = parseAlbum(searchedArtist_, data);
    if (album.isEmpty())
        emit notFound();
    else
        emit albumFound(album);
}
