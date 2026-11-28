#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-stream-cache-leak.cpp
 * @brief Stress-test the StreamCache SQLite layer for memory leaks.
 *
 * Opens a StreamCache, cycles many write/read/delete operations through
 * all public methods.  Verified under ASan detect_leaks=1, the cache
 * layer should show zero growth (the only allowed residual is SQLite
 * once-per-process bookkeeping — ~4 KB, not per-cycle).
 *
 * Build: cmake -B build && cmake --build build && \
 *   ASAN_OPTIONS=detect_leaks=1 build/tests/test-stream-cache-leak
 */

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QDir>

#include "streams/stream-cache.h"
#include "streams/stream-constants.h"

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

// ── helpers ──────────────────────────────────────────────────────────────────

static CachedStation makeStation(int i)
{
    CachedStation s;
    s.stationuuid = QStringLiteral("uuid-%1").arg(i);
    s.changeuuid  = QStringLiteral("cuuid-%1").arg(i);
    s.name        = QStringLiteral("Station %1").arg(i);
    s.url         = QStringLiteral("http://stream.example/%1").arg(i);
    s.urlResolved = s.url;
    s.tags        = QStringLiteral("rock,pop");
    s.countrycode = QStringLiteral("DE");
    s.language    = QStringLiteral("english");
    s.codec       = QStringLiteral("MP3");
    s.bitrate     = 128;
    s.source      = QStringLiteral("radio-browser");
    s.clickcount  = i * 10;
    return s;
}

TEST_CASE("100 write/read cycles StreamCache")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    const QString dbPath = tmpDir.filePath("streams.db");

    for (int cycle = 0; cycle < 100; ++cycle) {
        // Создаём новый экземпляр на каждый цикл: если есть утечка,
        // она накопится за 100 итераций.
        StreamCache *cache = new StreamCache(nullptr);
        CHECK(cache->open(dbPath));

        // ── write path ────────────────────────────────────────────────
        QVector<CachedStation> batch;
        batch.append(makeStation(cycle));
        cache->upsertStations(batch);

        QVector<CachedFacet> genres = {
            { QStringLiteral("genre"), QStringLiteral("rock"), 100 }
        };
        cache->replaceFacets(QStringLiteral("genre"), genres);

        cache->setMeta(QStringLiteral("last_sync"),
                       QStringLiteral("2026-11-26T00:00:00"));

        // ── read path ─────────────────────────────────────────────────
        auto f  = cache->facets(QStringLiteral("genre"));
        auto st = cache->stations(QString(), QString(), 0, 0);
        auto ss = cache->searchStations(QStringLiteral("Station"));
        auto s  = cache->station(QStringLiteral("uuid-%1").arg(cycle));
        auto nc = cache->stationsNeedingCheck(3600, 10);
        auto st2 = cache->stats();
        bool hd = cache->hasData();

        // ── maintenance ───────────────────────────────────────────────
        cache->updateCheckResult(QStringLiteral("uuid-%1").arg(cycle), true);
        cache->updateCheckResult(QStringLiteral("uuid-%1").arg(cycle), false);
        cache->markDead(QStringLiteral("uuid-%1").arg(cycle));
        cache->purgeDead(1);

        // ── проверка что read вернули данные ──────────────────────────
        CHECK(hd == true);
        CHECK(f.size() == 1);
        CHECK(ss.size() > 0);

        // Suppress unused-variable warnings in release builds
        (void)st; (void)s; (void)nc; (void)st2;

        delete cache;  // ~StreamCache → close() → sqlite3_close()
    }
    // Если после 100 циклов ASan не сообщил об утечках — тест пройден.
    CHECK(true);
}

TEST_CASE("schema creation and reopen")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    const QString dbPath = tmpDir.filePath("streams.db");

    // Первое открытие — создание схемы
    {
        StreamCache cache;
        CHECK(cache.open(dbPath));
        CHECK(cache.hasData() == false);
        // cache.close() в деструкторе
    }

    // Второе открытие — schema_version уже есть
    {
        StreamCache cache;
        CHECK(cache.open(dbPath));
        CHECK(cache.hasData() == false);
    }
}

TEST_CASE("empty operations are safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    // Не открываем БД — все методы должны безопасно завершаться
    CHECK(cache.hasData() == false);
    CHECK(cache.stats().totalStations == 0);
    CHECK(cache.facets(QStringLiteral("genre")).isEmpty());
    CHECK(cache.stations(QString(), QString(), 0, 0).isEmpty());
    CHECK(cache.searchStations(QStringLiteral("test")).isEmpty());
    CHECK(cache.station(QStringLiteral("nonexistent")) == std::nullopt);
    CHECK(cache.stationsNeedingCheck(3600, 10).isEmpty());
    cache.upsertStations({});
    cache.replaceFacets(QStringLiteral("genre"), {});
    cache.setMeta(QStringLiteral("k"), QStringLiteral("v"));
    CHECK(cache.meta(QStringLiteral("k")).isEmpty());
    cache.updateCheckResult(QStringLiteral("x"), true);
    cache.markDead(QStringLiteral("x"));
    CHECK(cache.purgeDead(1) == 0);
}

TEST_CASE("bounds: bitrate extremes")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    CHECK(cache.open(tmpDir.filePath("streams.db")));

    // Станция с битрейтом = 0 и пустыми строками
    CachedStation s;
    s.stationuuid = QStringLiteral("bounds-0");
    s.name        = QStringLiteral("Zero station");
    s.url         = QStringLiteral("http://zero.example/stream");
    s.source      = QStringLiteral("test");
    cache.upsertStations({s});

    auto found = cache.station(QStringLiteral("bounds-0"));
    CHECK(found.has_value());
    CHECK(found->bitrate == 0);
    CHECK(found->tags.isEmpty());
    CHECK(found->codec.isEmpty());
}

TEST_CASE("many stations pagination")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    CHECK(cache.open(tmpDir.filePath("streams.db")));

    // Вставляем 50 станций
    QVector<CachedStation> batch;
    for (int i = 0; i < 50; ++i) {
        auto s = makeStation(100 + i);
        s.tags = (i % 2 == 0) ? QStringLiteral("rock") : QStringLiteral("jazz");
        batch.append(s);
    }
    cache.upsertStations(batch);

    // Читаем с limit/offset
    auto rock = cache.stations(QStringLiteral("genre"), QStringLiteral("rock"), 10, 0);
    auto jazz = cache.stations(QStringLiteral("genre"), QStringLiteral("jazz"), 10, 0);
    CHECK(rock.size() == 10);
    CHECK(jazz.size() == 10);

    // Вторая страница
    auto rock2 = cache.stations(QStringLiteral("genre"), QStringLiteral("rock"), 10, 10);
    CHECK(rock2.size() == 10);  // всего 25 rock, так что вторая страница полная
    CHECK(rock2[0].stationuuid != rock[0].stationuuid);

    // Пустой результат
    auto empty = cache.stations(QStringLiteral("country"), QStringLiteral("XX"), 10, 0);
    CHECK(empty.isEmpty());
}
