#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-stream-meta.cpp
 * @brief Разбор того, что MPD сообщает о живом потоке: схемы, ICY StreamTitle,
 *        имя кодека из URL и названия станции.
 *
 * Кейсы взяты с живых станций: MPD отдаёт весь StreamTitle одним `Title`,
 * Artist/Album отсутствуют, а имени кодека в `status` нет вовсе — поэтому
 * эвристика по частоте дискретизации рисовала «MP3» на AAC-потоке.
 */

#include <QString>

#include "core/playlist-model.h"
#include "core/stream-meta.h"

using StreamMeta::isStreamUri;
using StreamMeta::splitStreamTitle;
using StreamMeta::codecFromUri;
using StreamMeta::codecFromStationName;

namespace {

SongEntry stream(const QString &uri, const QString &title,
                 const QString &artist = {}, const QString &name = {})
{
    SongEntry s;
    s.uri    = uri;
    s.title  = title;
    s.artist = artist;
    s.name   = name;
    return s;
}

} // namespace

// ── isStreamUri() ───────────────────────────────────────────────────────────

TEST_CASE("сетевые схемы распознаны")
{
    for (const char *scheme : { "http://", "https://", "rtmp://", "rtmps://",
                                "rtsp://", "rtp://", "icy://", "mms://" })
        CHECK(isStreamUri(QString(scheme) + "host/stream"));
}

TEST_CASE("локальные файлы потоками не считаются")
{
    CHECK_FALSE(isStreamUri("music/rock/track.flac"));
    CHECK_FALSE(isStreamUri("/mnt/media/track.ogg"));
    CHECK_FALSE(isStreamUri("file:///home/user/track.mp3"));
    CHECK_FALSE(isStreamUri(QString()));
    // «http» внутри пути — не схема.
    CHECK_FALSE(isStreamUri("music/http/track.mp3"));
}

// ── splitStreamTitle() ───────────────────────────────────────────────────────

TEST_CASE("StreamTitle делится на артиста и заголовок")
{
    SongEntry s = stream("https://stream.radioparadise.com/aac-128",
                         "Angine de Poitrine - Sherpa");
    CHECK(splitStreamTitle(s));
    CHECK_EQ(s.artist, "Angine de Poitrine");
    CHECK_EQ(s.title, "Sherpa");
}

TEST_CASE("тире разных видов тоже разделяет")
{
    SUBCASE("em dash") {
        SongEntry s = stream("http://h/s", "Tom Waits — Telephone");
        CHECK(splitStreamTitle(s));
        CHECK_EQ(s.artist, "Tom Waits");
        CHECK_EQ(s.title, "Telephone");
    }
    SUBCASE("en dash") {
        SongEntry s = stream("http://h/s", "Tom Waits – Telephone");
        CHECK(splitStreamTitle(s));
        CHECK_EQ(s.artist, "Tom Waits");
        CHECK_EQ(s.title, "Telephone");
    }
}

TEST_CASE("разбиваем по первому разделителю")
{
    SongEntry s = stream("http://h/s", "Queen - Bohemian Rhapsody - Remastered");
    CHECK(splitStreamTitle(s));
    CHECK_EQ(s.artist, "Queen");
    CHECK_EQ(s.title, "Bohemian Rhapsody - Remastered");
}

TEST_CASE("пробелы вокруг разделителя обязательны")
{
    // Иначе дефисы в названиях («Wolfmother -New-») превратятся в артиста.
    SongEntry s = stream("http://h/s", "Don't-Stop-Believin");
    CHECK_FALSE(splitStreamTitle(s));
    CHECK(s.artist.isEmpty());
    CHECK_EQ(s.title, "Don't-Stop-Believin");
}

TEST_CASE("неполный заголовок не портем")
{
    SUBCASE("пустой артист") {
        SongEntry s = stream("http://h/s", "  - Telephone");
        CHECK_FALSE(splitStreamTitle(s));
    }
    SUBCASE("пустой заголовок") {
        SongEntry s = stream("http://h/s", "Tom Waits -   ");
        CHECK_FALSE(splitStreamTitle(s));
    }
    SUBCASE("без разделителя") {
        SongEntry s = stream("http://h/s", "Своя атмосфера");
        CHECK_FALSE(splitStreamTitle(s));
    }
}

TEST_CASE("заполненный артист не перезаписывается")
{
    // Локальный файл с «Artist - Track» в заголовке остаётся как есть —
    // деление нужно только ICY, где Artist заведомо пуст.
    SongEntry s = stream("music/a/b.mp3", "Tom Waits - Telephone", "Tom Waits");
    CHECK_FALSE(splitStreamTitle(s));
    CHECK_EQ(s.artist, "Tom Waits");
    CHECK_EQ(s.title, "Tom Waits - Telephone");
}

// ── codecFromUri() ───────────────────────────────────────────────────────────

TEST_CASE("кодек из пути и параметров URL")
{
    SUBCASE("токен с суффиксом битрейта")
        CHECK_EQ(codecFromUri("https://stream.radioparadise.com/aac-128"), "AAC");
    SUBCASE("расширение с query — без мусора вида MP3?LISTENING_ID=X")
        CHECK_EQ(codecFromUri("http://rfc-stream.ravonne.com/spd/roadhouse.mp3?listening_id=42"), "MP3");
    SUBCASE("параметр content-type")
        CHECK_EQ(codecFromUri("http://icecast.example.com/radio/;type=audio/ogg"), "OGG");
    SUBCASE("сегмент пути")
        CHECK_EQ(codecFromUri("http://stream.example.org:8000/opus"), "OPUS");
    SUBCASE("производные форматы различаются") {
        CHECK_EQ(codecFromUri("http://h/he-aac"), "HE-AAC");
        CHECK_EQ(codecFromUri("http://h/aacplus"), QString());   // не опознан — не выдумываем
        CHECK_EQ(codecFromUri("http://h/aac%2B"), "AAC");        // aac+ в URL-кодировании
    }
    SUBCASE("схема не выдаётся за кодек")
        CHECK_EQ(codecFromUri("mms://host/radio"), QString());
}

TEST_CASE("цифра или буква на границе токена — не кодек")
{
    CHECK_EQ(codecFromUri("http://h/stream1mp40"), QString());
    CHECK_EQ(codecFromUri("http://h/wave-loops"), QString());
    CHECK_EQ(codecFromUri("http://h/sampler"), QString());
}

TEST_CASE("неизвестный URL остаётся неизвестным")
{
    CHECK_EQ(codecFromUri("https://live.example.net/stream"), QString());
    CHECK_EQ(codecFromUri(QString()), QString());
    // Локальный файл — не URL, но и здесь только опознанный токен.
    CHECK_EQ(codecFromUri("music/rock/track.flac"), "FLAC");
}

// ── codecFromStationName() ───────────────────────────────────────────────────

TEST_CASE("кодек из названия станции")
{
    SUBCASE("скобки круглые")
        CHECK_EQ(codecFromStationName("Radio Paradise (128k aac)"), "AAC");
    SUBCASE("скобки квадратные")
        CHECK_EQ(codecFromStationName("SomaFM: Groove Salad [320 kbps mp3]"), "MP3");
    SUBCASE("вне скобок")
        CHECK_EQ(codecFromStationName("Jazz24 - AAC"), "AAC");
}

TEST_CASE("название без формата не превращается в формат")
{
    CHECK_EQ(codecFromStationName("Best Rock FM"), QString());
    CHECK_EQ(codecFromStationName("Radio Swan Valley"), QString());
    CHECK_EQ(codecFromStationName(QString()), QString());
}
