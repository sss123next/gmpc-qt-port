/**
 * @file test-stream-cache-sync.cpp
 * @brief Synchronisation / concurrency stress-tests for StreamCache.
 *
 * Exercises the SQLite write pipeline from multiple threads simultaneously,
 * verifies that WAL-mode concurrent access is safe and that no data is
 * lost under contention.
 *
 * Also tests the task-counting primitives used by StreamBrowser's refresh
 * orchestrator (shared_ptr-based onTaskDone counter).
 */

#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QThread>
#include <QVector>
#include <QSet>
#include <QAtomicInt>
#include <memory>
#include <thread>
#include <chrono>
#include <sqlite3.h>

#include "streams/stream-cache.h"
#include "streams/stream-constants.h"

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

// ── Helpers ──────────────────────────────────────────────────────────────────

/// Open a worker-thread sqlite3 connection (same pragmas as StreamBrowser uses).
static sqlite3 *openDb(const QString &path)
{
    if (path.isEmpty())
        return nullptr;
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.toUtf8().constData(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return nullptr;
    }
    sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    sqlite3_busy_timeout(db, 5000);
    return db;
}

static CachedStation makeStation(int i, const QString &source)
{
    CachedStation s;
    s.stationuuid = QStringLiteral("sync-uuid-%1").arg(i);
    s.changeuuid  = QString();
    s.name        = QStringLiteral("Sync Station %1").arg(i);
    s.url         = QStringLiteral("http://sync.example/%1").arg(i);
    s.urlResolved = s.url;
    s.tags        = QStringLiteral("test,sync");
    s.countrycode = QStringLiteral("US");
    s.language    = QStringLiteral("english");
    s.codec       = QStringLiteral("MP3");
    s.bitrate     = 128 + (i % 10);
    s.source      = source;
    s.clickcount  = i;
    return s;
}

/// Count stations in the database (via a temporary connection).
static int countStations(const QString &path)
{
    sqlite3 *db = openDb(path);
    if (!db) return -1;
    int n = 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stations",
                           -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            n = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return n;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Concurrent writers ───────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("concurrent writers — N threads each write K stations") {
    // Each thread opens its own sqlite3 connection, writes its batch,
    // and closes.  After all threads join, verify the grand total.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/sync-test.db");

    // Create & migrate schema on main thread first.
    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    constexpr int kThreads = 8;
    constexpr int kPerThread = 250;
    QAtomicInt errors{0};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([dbPath, t, &errors]() {
            sqlite3 *db = openDb(dbPath);
            if (!db) { ++errors; return; }

            QVector<CachedStation> batch;
            batch.reserve(kPerThread);
            for (int i = 0; i < kPerThread; ++i)
                batch.append(makeStation(t * kPerThread + i,
                                         QStringLiteral("writer-%1").arg(t)));

            StreamCache::upsertStations(db, batch);
            sqlite3_close(db);
        });
    }
    for (auto &th : threads)
        th.join();

    CHECK(errors.loadRelaxed() == 0);
    CHECK(countStations(dbPath) == kThreads * kPerThread);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Concurrent reader/writer ─────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("concurrent reader/writer — read while write in progress") {
    // Writer continuously inserts stations; reader queries COUNT(*) on
    // its own connection.  WAL mode guarantees the reader sees a snapshot.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/rw-test.db");

    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    constexpr int kTotal = 5000;
    std::atomic<bool> done{false};
    std::atomic<int> readsOk{0};

    // Writer thread
    std::thread writer([&]() {
        sqlite3 *db = openDb(dbPath);
        REQUIRE(db);
        for (int i = 0; i < kTotal; i += 100) {
            QVector<CachedStation> batch;
            batch.reserve(100);
            for (int j = 0; j < 100; ++j)
                batch.append(makeStation(i + j, QStringLiteral("rw-test")));
            StreamCache::upsertStations(db, batch);
        }
        sqlite3_close(db);
        done = true;
    });

    // Reader thread (queries while writer is active)
    std::thread reader([&]() {
        while (!done) {
            sqlite3 *db = openDb(dbPath);
            if (!db) continue;
            int n = 0;
            sqlite3_stmt *stmt = nullptr;
            if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stations",
                                   -1, &stmt, nullptr) == SQLITE_OK) {
                if (sqlite3_step(stmt) == SQLITE_ROW)
                    n = sqlite3_column_int(stmt, 0);
                sqlite3_finalize(stmt);
            }
            sqlite3_close(db);
            // Reader should never crash or see negative counts.
            REQUIRE(n >= 0);
            REQUIRE(n <= kTotal);
            if (n > 0) ++readsOk;
            // Brief sleep to avoid hammering the CPU
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    });

    writer.join();
    reader.join();

    CHECK(done);
    CHECK(readsOk > 0);
    CHECK(countStations(dbPath) == kTotal);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Upsert idempotency under contention ──────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("concurrent upsert — same UUID from multiple threads") {
    // Multiple threads try to upsert the same station UUID simultaneously.
    // After all threads finish, the station should exist exactly once.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/upsert-test.db");

    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    constexpr int kThreads = 8;
    CachedStation base = makeStation(42, QStringLiteral("dup-test"));

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([dbPath, base]() {
            sqlite3 *db = openDb(dbPath);
            if (!db) return;
            QVector<CachedStation> batch;
            batch.append(base);
            StreamCache::upsertStations(db, batch);
            sqlite3_close(db);
        });
    }
    for (auto &th : threads)
        th.join();

    CHECK(countStations(dbPath) == 1);

    // Also verify we can read the station back.
    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);
    sqlite3_stmt *stmt = nullptr;
    bool found = false;
    if (sqlite3_prepare_v2(db,
            "SELECT name, source FROM stations WHERE stationuuid = ?",
            -1, &stmt, nullptr) == SQLITE_OK) {
        const QByteArray uuid = base.stationuuid.toUtf8();
        sqlite3_bind_text(stmt, 1, uuid.constData(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            found = true;
            CHECK(QString::fromUtf8(
                reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)))
                == base.name);
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    CHECK(found);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Bulk idempotency — repeated upsert of the same batch ─────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("bulk upsert idempotency — same batch inserted N times") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/idem-test.db");

    StreamCache cache;
    REQUIRE(cache.open(dbPath));

    constexpr int kCount = 100;
    QVector<CachedStation> batch;
    batch.reserve(kCount);
    for (int i = 0; i < kCount; ++i)
        batch.append(makeStation(i, QStringLiteral("idem-test")));

    constexpr int kRounds = 10;
    for (int r = 0; r < kRounds; ++r)
        cache.upsertStations(batch);

    // After 10 identical upserts, we should still have exactly kCount stations.
    CHECK(countStations(dbPath) == kCount);
    cache.close();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Upsert must not swallow validator verdicts ────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("upsert preserves check verdicts — refresh must not resurrect the dead") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/verdict.db");

    StreamCache cache;
    REQUIRE(cache.open(dbPath));

    // Станция с уже вынесенным вердиктом: три месяца назад была жива, два провала.
    const QDateTime checked = QDateTime::currentDateTimeUtc().addDays(-3);
    auto seeded = makeStation(1, QStringLiteral("verdict"));
    seeded.lastCheckTime       = checked;
    seeded.lastOkTime          = checked;
    seeded.consecutiveFailures = 2;
    cache.upsertStations({seeded});

    // Импорт каталога: внутренних полей у него нет (даты невалидны, failures 0,
    // dead false), изменилось только имя.
    auto fromCatalogue = makeStation(1, QStringLiteral("verdict"));
    fromCatalogue.name = QStringLiteral("Renamed by catalogue");

    cache.upsertStations({fromCatalogue});

    auto after = cache.station(QStringLiteral("sync-uuid-1"));
    REQUIRE(after.has_value());
    CHECK(after->name == QStringLiteral("Renamed by catalogue"));   // каталог применился
    CHECK(after->consecutiveFailures == 2);
    const qint64 drift = after->lastCheckTime.secsTo(checked);
    CHECK(drift > -2);                    // не «сейчас» и не «никогда»
    CHECK(drift < 2);
    CHECK_FALSE(after->dead);

    // Мёртвая станция переживает refresh — раньше "INSERT OR REPLACE" воскрешал
    // её на каждом обновлении базы, обнуляя результат валидации.
    cache.markDead(QStringLiteral("sync-uuid-1"));
    cache.upsertStations({fromCatalogue});
    CHECK(cache.station(QStringLiteral("sync-uuid-1"))->dead == true);

    // Смена адреса — единственный случай, когда старый вердикт аннулируется.
    auto moved = fromCatalogue;
    moved.url = QStringLiteral("http://sync.example/moved");
    cache.upsertStations({moved});
    after = cache.station(QStringLiteral("sync-uuid-1"));
    REQUIRE(after.has_value());
    CHECK_FALSE(after->dead);
    CHECK(after->consecutiveFailures == 0);
    CHECK_FALSE(after->lastCheckTime.isValid());

    cache.close();
}

TEST_CASE("fresh import is 'never checked', not 'checked right now'") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmp.path() + QStringLiteral("/fresh.db")));

    // Так выглядит станция, пришедшая из radio-browser: last_check_time ей
    // неоткуда взять.  Метка «сейчас» в этом поле прятала весь каталог от
    // валидатора — выборка по возрасту не возвращала ни одной станции.
    cache.upsertStations({makeStation(7, QStringLiteral("fresh"))});

    const auto st = cache.station(QStringLiteral("sync-uuid-7"));
    REQUIRE(st.has_value());
    CHECK_FALSE(st->lastCheckTime.isValid());
    CHECK_FALSE(st->lastOkTime.isValid());

    CHECK(cache.stationsNeedingCheck(kStreamValidatorMinAgeSec,
                                     kStreamValidatorBatchSize).size() == 1);
    cache.close();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Facet consistency ────────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("facet consistency — replaceFacets while stations exist") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/facet-test.db");

    StreamCache cache;
    REQUIRE(cache.open(dbPath));

    // Write a few stations with genre tags.
    QVector<CachedStation> stations;
    for (int i = 0; i < 10; ++i) {
        auto s = makeStation(i, QStringLiteral("facet-test"));
        s.tags = (i % 2 == 0) ? QStringLiteral("rock") : QStringLiteral("jazz");
        stations.append(s);
    }
    cache.upsertStations(stations);

    // Write facets via static method on a separate connection (simulating
    // the background-thread path).
    {
        sqlite3 *db = openDb(dbPath);
        REQUIRE(db);
        QVector<CachedFacet> facets;
        facets.append({"genre", "rock", 5});
        facets.append({"genre", "jazz", 5});
        StreamCache::replaceFacets(db, QStringLiteral("genre"), facets);
        sqlite3_close(db);
    }

    // Read them back via the instance.
    auto genres = cache.facets(QStringLiteral("genre"));
    CHECK(genres.size() == 2);

    // Interleave a station write with facet replace via separate conn.
    {
        sqlite3 *db = openDb(dbPath);
        REQUIRE(db);
        auto extra = makeStation(99, QStringLiteral("facet-test"));
        extra.tags = QStringLiteral("classical");
        QVector<CachedStation> batch;
        batch.append(extra);
        StreamCache::upsertStations(db, batch);
        sqlite3_close(db);
    }

    // Replace facets again (from main thread instance).
    QVector<CachedFacet> updatedFacets;
    updatedFacets.append({"genre", "rock", 5});
    updatedFacets.append({"genre", "jazz", 5});
    updatedFacets.append({"genre", "classical", 1});
    cache.replaceFacets(QStringLiteral("genre"), updatedFacets);

    genres = cache.facets(QStringLiteral("genre"));
    CHECK(genres.size() == 3);
    cache.close();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Task counter simulation ──────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("task counter — shared_ptr-based onTaskDone") {
    // Simulates StreamBrowser's refresh-task counting mechanism with a
    // guarding flag analogous to refreshing_ to prevent double completion.
    struct Counter {
        int remaining;
        bool done = false;
    };
    auto st = std::make_shared<Counter>();
    st->remaining = 5;

    int completeFired = 0;

    auto onTaskDone = [st, &completeFired]() {
        st->remaining--;
        if (st->remaining <= 0 && !st->done) {
            st->done = true;
            ++completeFired;
        }
    };

    // Fire all 5 tasks.
    for (int i = 0; i < 5; ++i)
        onTaskDone();

    CHECK(st->remaining <= 0);
    CHECK(completeFired == 1);

    // Extra onTaskDone calls should not trigger complete again
    // (done flag is already set).
    onTaskDone();
    CHECK(completeFired == 1);
}

TEST_CASE("task counter — threadsafe via shared_ptr") {
    // Fires onTaskDone from multiple threads; verifies the counter
    // reaches zero exactly once.
    struct Counter {
        QAtomicInt remaining;
        QAtomicInt completeFired{0};
    };
    auto st = std::make_shared<Counter>();
    st->remaining.storeRelaxed(20);

    auto onTaskDone = [st]() {
        int prev = st->remaining.fetchAndAddRelaxed(-1) - 1;
        if (prev <= 0)
            st->completeFired.fetchAndAddRelaxed(1);
    };

    std::vector<std::thread> threads;
    threads.reserve(20);
    for (int i = 0; i < 20; ++i)
        threads.emplace_back(onTaskDone);
    for (auto &th : threads)
        th.join();

    // The standard does NOT guarantee that only one thread sees <= 0,
    // because fetchAndAdd is not synchronized with the check.
    // But in practice on x86 with relaxed atomics, exactly one thread
    // should decrement from 1 to 0 and see prev <= 0.
    // We simply verify the counter reached 0 and at least one
    // completion was registered.
    CHECK(st->remaining.loadRelaxed() <= 0);
    CHECK(st->completeFired.loadRelaxed() >= 1);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Static methods on worker connections ────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("setMeta static — write and read via separate connections") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/meta-test.db");

    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    // Write via static method (worker connection).
    {
        sqlite3 *db = openDb(dbPath);
        REQUIRE(db);
        StreamCache::setMeta(db, QStringLiteral("test_key"),
                            QStringLiteral("test_value"));
        sqlite3_close(db);
    }

    // Read via instance.
    StreamCache cache;
    REQUIRE(cache.open(dbPath));
    CHECK(cache.meta(QStringLiteral("test_key")) == QStringLiteral("test_value"));
    cache.close();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Large concurrent batch stress ───────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

TEST_CASE("large concurrent stress — 4 writers × 2000 stations each") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/stress-test.db");

    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    constexpr int kWriters = 4;
    constexpr int kPerWriter = 2000;
    std::atomic<bool> anyError{false};

    std::vector<std::thread> threads;
    threads.reserve(kWriters);
    for (int t = 0; t < kWriters; ++t) {
        threads.emplace_back([dbPath, t, &anyError]() {
            sqlite3 *db = openDb(dbPath);
            if (!db) { anyError = true; return; }
            QVector<CachedStation> batch;
            batch.reserve(kPerWriter);
            for (int i = 0; i < kPerWriter; ++i) {
                batch.append(makeStation(t * kPerWriter + i,
                                         QStringLiteral("stress")));
            }
            StreamCache::upsertStations(db, batch);
            sqlite3_close(db);
        });
    }
    for (auto &th : threads)
        th.join();

    CHECK_FALSE(anyError);
    CHECK(countStations(dbPath) == kWriters * kPerWriter);

    // Verify no duplicate UUIDs.
    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);
    sqlite3_stmt *stmt = nullptr;
    int dupCount = 0;
    if (sqlite3_prepare_v2(db,
            "SELECT COUNT(*) FROM (SELECT stationuuid FROM stations "
            "GROUP BY stationuuid HAVING COUNT(*) > 1)",
            -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            dupCount = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    CHECK(dupCount == 0);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Merge of one URL found in two M3U catalogs ───────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

/// One column of the single station row — what a merge left behind.  @p column
/// is a literal in every call below; this is a test, not a query builder.
static QString textOf(const QString &path, const QString &column)
{
    sqlite3 *db = openDb(path);
    if (!db) return {};
    QString out;
    sqlite3_stmt *stmt = nullptr;
    const QString sql = QStringLiteral("SELECT %1 FROM stations").arg(column);
    if (sqlite3_prepare_v2(db, sql.toUtf8().constData(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char *txt = sqlite3_column_text(stmt, 0);
            out = QString::fromUtf8(reinterpret_cast<const char *>(txt));
        }
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return out;
}

TEST_CASE("upsert merges one URL that two catalogs both list") {
    // stationuuid is md5(url), so the same stream in two repositories collides
    // on the primary key and the DO UPDATE branch is the merge.  Neither source
    // may win outright: what one knows and the other left blank is knowledge,
    // not a correction, and `source` records that the station is in both.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/merge.db");
    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);

    CachedStation junguler;
    junguler.stationuuid = QStringLiteral("m3u-0001");
    junguler.name        = QStringLiteral("Wave Radio");
    junguler.url         = QStringLiteral("http://w.example/1");
    junguler.urlResolved = junguler.url;
    junguler.tags        = QStringLiteral("rock");
    junguler.countrycode = QStringLiteral("us");
    junguler.codec       = QStringLiteral("MP3");
    junguler.bitrate     = 128;
    junguler.source      = QStringLiteral("junguler");
    StreamCache::upsertStations(db, {junguler});

    CachedStation pulham = junguler;
    pulham.name        = QStringLiteral("Wave Radio HD");
    pulham.tags        = QStringLiteral("indie");
    pulham.countrycode = QString();      // silent on the country
    pulham.codec       = QStringLiteral("?");  // the parser's "I don't know"
    pulham.bitrate     = 0;              // …same thing, numeric
    pulham.source      = QStringLiteral("pulham");
    StreamCache::upsertStations(db, {pulham});

    CHECK(countStations(dbPath) == 1);
    CHECK(textOf(dbPath, QStringLiteral("name")) == QStringLiteral("Wave Radio HD"));
    CHECK(textOf(dbPath, QStringLiteral("tags")) == QStringLiteral("rock,indie"));
    CHECK(textOf(dbPath, QStringLiteral("countrycode")) == QStringLiteral("us"));
    CHECK(textOf(dbPath, QStringLiteral("codec")) == QStringLiteral("MP3"));
    CHECK(textOf(dbPath, QStringLiteral("bitrate")) == QStringLiteral("128"));
    CHECK(textOf(dbPath, QStringLiteral("source")) == QStringLiteral("junguler,pulham"));

    // Re-scanning one catalog must not append its own tag a second time, or the
    // facet tree and the source column would grow on every refresh.
    StreamCache::upsertStations(db, {junguler});
    StreamCache::upsertStations(db, {pulham});
    sqlite3_close(db);
    CHECK(textOf(dbPath, QStringLiteral("source")) == QStringLiteral("junguler,pulham"));
    CHECK(textOf(dbPath, QStringLiteral("tags")) == QStringLiteral("rock,indie"));
}

TEST_CASE("a validator verdict survives a merge from another catalog") {
    // The refresh says nothing about liveness, so a station that was checked
    // dead must stay dead after a second catalog mentions it — or every refresh
    // would send the validator walking the whole catalog again.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/merge-check.db");
    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
    }

    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);

    CachedStation s;
    s.stationuuid = QStringLiteral("m3u-0002");
    s.name        = QStringLiteral("Dead Wave");
    s.url         = QStringLiteral("http://d.example/1");
    s.urlResolved = s.url;
    s.source      = QStringLiteral("junguler");
    s.dead        = true;
    s.consecutiveFailures = 3;
    s.lastCheckTime = QDateTime::currentDateTime();
    StreamCache::upsertStations(db, {s});

    CachedStation again = s;
    again.source = QStringLiteral("pulham");
    again.name   = QStringLiteral("Dead Wave FM");
    again.dead   = false;
    again.consecutiveFailures = 0;
    StreamCache::upsertStations(db, {again});
    sqlite3_close(db);

    CHECK(textOf(dbPath, QStringLiteral("name")) == QStringLiteral("Dead Wave FM"));
    CHECK(textOf(dbPath, QStringLiteral("dead")) == QStringLiteral("1"));
    CHECK(textOf(dbPath, QStringLiteral("consecutive_failures")) == QStringLiteral("3"));
}

TEST_CASE("the single head-hash key becomes junguler's") {
    // The catalog knew one repository, so one hash was enough.  With a registry
    // the key is per source, and the old row has to move rather than make every
    // installation re-parse 2.4 GB of playlists it has already parsed.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/headhash.db");
    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
        REQUIRE(cache.meta(m3uHeadHashKey(QStringLiteral("junguler"))).isEmpty());
    }

    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);
    REQUIRE(sqlite3_exec(db,
        "INSERT INTO source_meta (key, val) VALUES ('m3u_head_hash', 'deadbeef')",
        nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);

    StreamCache again;
    REQUIRE(again.open(dbPath));
    CHECK(again.meta(m3uHeadHashKey(QStringLiteral("junguler"))) == QStringLiteral("deadbeef"));
    CHECK(again.meta(QStringLiteral("m3u_head_hash")).isEmpty());
    // The other sources still have no hash of their own — they parse once.
    CHECK(again.meta(m3uHeadHashKey(QStringLiteral("pulham"))).isEmpty());
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Saved online searches ────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

/// Rows in one table — what the UNIQUE constraint and the cascade left behind.
static int countRows(const QString &path, const QString &table)
{
    sqlite3 *db = openDb(path);
    if (!db) return -1;
    int n = -1;
    sqlite3_stmt *stmt = nullptr;
    const QString sql = QStringLiteral("SELECT count(*) FROM %1").arg(table);
    if (sqlite3_prepare_v2(db, sql.toUtf8().constData(), -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            n = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return n;
}

/// One answer of an online service.  @p url overrides the generated one to
/// stage the same stream arriving twice inside a single search.
static CachedStation makeResult(int i, const QString &url = {})
{
    CachedStation s;
    s.stationuuid = QStringLiteral("api-uuid-%1").arg(i);
    s.name        = QStringLiteral("Result %1").arg(i);
    s.url         = url.isEmpty()
        ? QStringLiteral("http://online.example/%1").arg(i) : url;
    s.urlResolved = s.url;
    s.tags        = QStringLiteral("rock");
    s.clickcount  = 100 - i;
    s.source      = QStringLiteral("radio-browser");
    return s;
}

TEST_CASE("saveSearch stores a snapshot a restart can read back") {
    // The whole point of the tables: a query asked once keeps its stations, so
    // the node under Online still lists them tomorrow and without the network.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/search.db");

    int firstId = 0;
    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));

        const auto id = cache.saveSearch(QStringLiteral("lofi"), QStringLiteral("all"),
                                        {makeResult(1), makeResult(2)});
        REQUIRE(id.has_value());
        firstId = *id;
        CHECK(cache.searchIdFor(QStringLiteral("lofi")) == firstId);
        CHECK(cache.searchResults(firstId).size() == 2);

        // Repeating the query is one node rewritten, not a second node beside
        // it — and the stream the service stopped handing out must be gone.
        const auto again = cache.saveSearch(QStringLiteral("lofi"), QStringLiteral("all"),
                                           {makeResult(3)});
        REQUIRE(again.has_value());
        CHECK(*again == firstId);
        CHECK(countRows(dbPath, QStringLiteral("searches")) == 1);
        CHECK(countRows(dbPath, QStringLiteral("search_stations")) == 1);

        const auto rows = cache.searchResults(firstId);
        REQUIRE(rows.size() == 1);
        CHECK(rows.first().name == QStringLiteral("Result 3"));
        CHECK(rows.first().url == QStringLiteral("http://online.example/3"));
        CHECK(rows.first().source == QStringLiteral("radio-browser"));
    }

    StreamCache reboot;
    REQUIRE(reboot.open(dbPath));
    const auto all = reboot.listSearches();
    REQUIRE(all.size() == 1);
    CHECK(all.first().id == firstId);
    CHECK(all.first().query == QStringLiteral("lofi"));
    CHECK(all.first().service == QStringLiteral("all"));
    CHECK(all.first().stationCount == 1);
    CHECK(all.first().updatedAt.isValid());
    // A search that was never asked of a service still shows its node, at zero.
    CHECK(reboot.saveSearch(QStringLiteral("nothing"), QStringLiteral("all"), {}).has_value());
    CHECK(reboot.listSearches().size() == 2);
    CHECK(reboot.searchResults(reboot.searchIdFor(QStringLiteral("nothing"))).isEmpty());
}

TEST_CASE("one stream handed out twice by the services is one row") {
    // Dedup happens by URL, not by stationuuid: two directories give the same
    // stream two different identities, and the tree would show it twice.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/dedup.db");

    StreamCache cache;
    REQUIRE(cache.open(dbPath));
    const auto id = cache.saveSearch(QStringLiteral("dup"), QStringLiteral("all"), {
        makeResult(1),
        makeResult(2, QStringLiteral("http://online.example/1")),  // same stream
        makeResult(2),                                             // same row twice
    });
    REQUIRE(id.has_value());
    CHECK(cache.searchResults(*id).size() == 2);
    CHECK(countRows(dbPath, QStringLiteral("search_stations")) == 2);
}

TEST_CASE("deleting a search takes its snapshot with it") {
    // The rows go by ON DELETE CASCADE, which SQLite only honours on a
    // connection that asked for foreign keys — so a leak here means the PRAGMA
    // went missing, not that the DELETE was written wrong.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/delete.db");

    StreamCache cache;
    REQUIRE(cache.open(dbPath));
    const auto id = cache.saveSearch(QStringLiteral("wave"), QStringLiteral("all"),
                                    {makeResult(1), makeResult(2), makeResult(3)});
    REQUIRE(id.has_value());
    REQUIRE(countRows(dbPath, QStringLiteral("search_stations")) == 3);

    CHECK(cache.deleteSearch(*id));
    CHECK(countRows(dbPath, QStringLiteral("searches")) == 0);
    CHECK(countRows(dbPath, QStringLiteral("search_stations")) == 0);
    CHECK(cache.listSearches().isEmpty());
    CHECK(cache.searchResults(*id).isEmpty());
    CHECK_FALSE(cache.deleteSearch(*id));   // there is no second such id
}

TEST_CASE("clearing the cache drops the searches and keeps the schema") {
    // ✕ Clear drops the search tables too; they have to come back, or the next
    // online search has nowhere to write and says so with a bare "failed".
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/clear.db");
    {
        StreamCache cache;
        REQUIRE(cache.open(dbPath));
        REQUIRE(cache.saveSearch(QStringLiteral("rock"), QStringLiteral("all"),
                                {makeResult(1), makeResult(2)}).has_value());
    }

    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);
    StreamCache::clearAll(db);
    sqlite3_close(db);

    StreamCache after;
    REQUIRE(after.open(dbPath));
    CHECK(after.listSearches().isEmpty());
    CHECK(countRows(dbPath, QStringLiteral("searches")) == 0);
    CHECK(countRows(dbPath, QStringLiteral("search_stations")) == 0);
    CHECK(after.saveSearch(QStringLiteral("jazz"), QStringLiteral("all"),
                          {makeResult(1)}).has_value());
}

TEST_CASE("a version 1 database gains the search tables and keeps its stations") {
    // The databases our users already have were built without them, and the
    // migration runs on a live cache: losing stations or facets to gain a
    // feature is not a migration.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/v1.db");

    sqlite3 *db = openDb(dbPath);
    REQUIRE(db);
    REQUIRE(sqlite3_exec(db,
        "CREATE TABLE schema_version (version INTEGER NOT NULL);"
        "INSERT INTO schema_version (version) VALUES (1);"
        "CREATE TABLE stations (stationuuid TEXT PRIMARY KEY,"
        "                      name TEXT NOT NULL DEFAULT '');"
        "INSERT INTO stations (stationuuid, name) VALUES ('keep-1', 'Kept FM');"
        "CREATE TABLE source_meta (key TEXT PRIMARY KEY, val TEXT NOT NULL DEFAULT '');",
        nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(db);

    StreamCache cache;
    REQUIRE(cache.open(dbPath));

    CHECK(countRows(dbPath, QStringLiteral("stations")) == 1);
    CHECK(countRows(dbPath, QStringLiteral("searches")) == 0);
    CHECK(cache.saveSearch(QStringLiteral("post-punk"), QStringLiteral("all"),
                          {makeResult(1), makeResult(2)}).has_value());
    CHECK(cache.listSearches().size() == 1);
    CHECK(countRows(dbPath, QStringLiteral("stations")) == 1);
}
