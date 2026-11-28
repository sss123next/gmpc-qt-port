#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-track-album-resolver.cpp
 * @brief Разбор ответа iTunes Search (entity=song) при поиске релиза по трэку.
 *
 * Радио отдаёт артиста и название, но не альбом, а весь каскад обложек и кеш
 * ключуются парой artist/album.  Релиз берётся из `collectionName` песни, при
 * этом несоответствие артиста считается неудачей: чужая обложка, сохранённая в
 * кеш под станционным трэком, потом не вытеснится.
 *
 * Сеть не трогается — разбор проверяется напрямую.
 */

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include "providers/track-album-resolver.h"

namespace {

/// Один элемент ответа iTunes в форме entity=song.
QJsonObject song(const QString &artist, const QString &album,
                 const QString &title = QStringLiteral("Sherpa"))
{
    QJsonObject o;
    o.insert(QStringLiteral("wrapperType"), QStringLiteral("track"));
    o.insert(QStringLiteral("kind"), QStringLiteral("song"));
    o.insert(QStringLiteral("artistName"), artist);
    o.insert(QStringLiteral("collectionName"), album);
    o.insert(QStringLiteral("trackName"), title);
    return o;
}

QByteArray reply(const QJsonArray &results)
{
    QJsonObject root;
    root.insert(QStringLiteral("resultCount"), results.size());
    root.insert(QStringLiteral("results"), results);
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

QString albumOf(const QString &artist, const QJsonArray &results)
{
    return TrackAlbumResolver::parseAlbum(artist, reply(results));
}

} // namespace

TEST_CASE("TrackAlbumResolver: релиз берётся из collectionName")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine")));

    CHECK(albumOf(QStringLiteral("Sherpa"), results)
          == QStringLiteral("Angine de Poitrine"));
}

TEST_CASE("TrackAlbumResolver: артист сравнивается без регистра")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Angine de Poitrine"), QStringLiteral("Sherpa")));

    CHECK(albumOf(QStringLiteral("ANGINE DE POITRINE"), results)
          == QStringLiteral("Sherpa"));
}

TEST_CASE("TrackAlbumResolver: совпадение допускает разное написание имени")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Radio Paradise Variation Artists"),
                        QStringLiteral("Greatest Hits Vol. 3")));

    // Запрос приходит с тегом MPD («Radio Paradise»), ответ — со сборным
    // именем исполнителя: сравнение работает в обе стороны.
    CHECK(albumOf(QStringLiteral("Radio Paradise"), results)
          == QStringLiteral("Greatest Hits Vol. 3"));
}

TEST_CASE("TrackAlbumResolver: чужой артист — отказ, а не первая попавшаяся обложка")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Metallica"), QStringLiteral("Black Album")));

    CHECK(albumOf(QStringLiteral("Sherpa"), results).isEmpty());
}

TEST_CASE("TrackAlbumResolver: берётся первый подходящий, а не первый подряд")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Someone Else"), QStringLiteral("Wrong Record")));
    results.append(song(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine")));
    results.append(song(QStringLiteral("Sherpa"), QStringLiteral("Second Album")));

    CHECK(albumOf(QStringLiteral("Sherpa"), results)
          == QStringLiteral("Angine de Poitrine"));
}

TEST_CASE("TrackAlbumResolver: не-песни пропускаются")
{
    QJsonObject albumEntry;
    albumEntry.insert(QStringLiteral("wrapperType"), QStringLiteral("collection"));
    albumEntry.insert(QStringLiteral("collectionType"), QStringLiteral("Album"));
    albumEntry.insert(QStringLiteral("artistName"), QStringLiteral("Sherpa"));
    albumEntry.insert(QStringLiteral("collectionName"), QStringLiteral("Angine de Poitrine"));

    QJsonArray results;
    results.append(albumEntry);
    results.append(song(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine")));

    // Ответ entity=album для нас бесполезен — но если рядом есть песня, берём её.
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"),
          reply(QJsonArray{albumEntry})).isEmpty());
    CHECK(albumOf(QStringLiteral("Sherpa"), results)
          == QStringLiteral("Angine de Poitrine"));
}

TEST_CASE("TrackAlbumResolver: пустой collectionName пропускается")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Sherpa"), QString()));
    results.append(song(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine")));

    CHECK(albumOf(QStringLiteral("Sherpa"), results)
          == QStringLiteral("Angine de Poitrine"));
}

TEST_CASE("TrackAlbumResolver: имена обрезаются")
{
    QJsonArray results;
    results.append(song(QStringLiteral("  Sherpa  "), QStringLiteral("  Angine de Poitrine  ")));

    CHECK(albumOf(QStringLiteral("Sherpa"), results)
          == QStringLiteral("Angine de Poitrine"));
}

TEST_CASE("TrackAlbumResolver: без артиста спрашивать нечего")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine")));

    CHECK(albumOf(QString(), results).isEmpty());
    CHECK(albumOf(QStringLiteral("   "), results).isEmpty());
}

TEST_CASE("TrackAlbumResolver: пустые и битые ответы")
{
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"),
          reply(QJsonArray{})).isEmpty());
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"), "{}").isEmpty());
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"), "[]").isEmpty());
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"), "не json").isEmpty());
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"),
          QByteArray()).isEmpty());
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"),
          QByteArray(256, '\x00')).isEmpty());
    // results другого типа, чем массив.
    CHECK(TrackAlbumResolver::parseAlbum(QStringLiteral("Sherpa"),
          "{\"resultCount\":1,\"results\":{\"artistName\":\"Sherpa\"}}").isEmpty());
}

TEST_CASE("TrackAlbumResolver: юникод и диакритика")
{
    QJsonArray results;
    results.append(song(QStringLiteral("Аигел"), QStringLiteral("Годозино")));

    CHECK(albumOf(QStringLiteral("аигел"), results) == QStringLiteral("Годозино"));

    QJsonArray accented;
    accented.append(song(QStringLiteral("Angèle"), QStringLiteral("Brol")));
    CHECK(albumOf(QStringLiteral("Angèle"), accented) == QStringLiteral("Brol"));
}

TEST_CASE("TrackAlbumResolver: сигналы шьют seam'ом, без сети")
{
    TrackAlbumResolver prov;
    QString found;
    bool notFound = false, errored = false;
    QObject ctx;
    QObject::connect(&prov, &TrackAlbumResolver::albumFound, &ctx,
                     [&](const QString &album) { found = album; });
    QObject::connect(&prov, &TrackAlbumResolver::notFound, &ctx,
                     [&]() { notFound = true; });
    QObject::connect(&prov, &TrackAlbumResolver::error, &ctx,
                     [&](const QString &) { errored = true; });

    prov.testSetSearched(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine"));

    QJsonArray ok;
    ok.append(song(QStringLiteral("Sherpa"), QStringLiteral("Angine de Poitrine")));
    prov.testInjectSearchReply(true, reply(ok));
    CHECK(found == QStringLiteral("Angine de Poitrine"));
    CHECK_FALSE(notFound);
    CHECK_FALSE(errored);

    found.clear();
    prov.testInjectSearchReply(true, reply(QJsonArray{}));
    CHECK(found.isEmpty());
    CHECK(notFound);

    prov.testInjectSearchReply(false, QByteArray());
    CHECK(errored);
}
