#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-radio-cache-validator.cpp
 * @brief Unit tests for RadioCacheValidator.
 *
 * Tests the validator's lifecycle without actual network requests:
 * empty cache, cancellation, double-start safety.
 * Full HEAD-request integration is exercised in the build/run smoke test.
 */

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QTimer>
#include <QDir>

#include "radio/radio-cache.h"
#include "radio/radio-cache-validator.h"
#include "radio/radio-constants.h"

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

// ── Helpers ──────────────────────────────────────────────────────────────────

static CachedStation makeStation(int i)
{
    CachedStation s;
    s.stationuuid = QStringLiteral("uuid-%1").arg(i);
    s.name        = QStringLiteral("Station %1").arg(i);
    s.url         = QStringLiteral("http://stream.example/%1").arg(i);
    s.urlResolved = s.url;
    s.source      = QStringLiteral("test");
    s.bitrate     = 128;
    return s;
}

// ── Tests ───────────────────────────────────────────────────────────────────

TEST_CASE("validator: empty cache emits finished immediately")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    RadioCache cache;
    REQUIRE(cache.open(tmpDir.filePath("radio.db")));

    RadioCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &RadioCacheValidator::finished);
    QSignalSpy progressSpy(&validator, &RadioCacheValidator::progress);

    validator.start();

    // finished emitted synchronously (empty cache → immediate finish)
    CHECK(finishedSpy.size() == 1);
    CHECK(progressSpy.size() == 0);  // no stations → no progress
}

TEST_CASE("validator: cancel before start is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    RadioCache cache;
    REQUIRE(cache.open(tmpDir.filePath("radio.db")));
    RadioCacheValidator validator(&cache);

    validator.cancel();  // should not crash
    CHECK_FALSE(validator.isRunning());
}

TEST_CASE("validator: double start is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    RadioCache cache;
    REQUIRE(cache.open(tmpDir.filePath("radio.db")));

    // Insert stations with OLD lastCheckTime so stationsNeedingCheck picks them.
    {
        auto s = makeStation(1);
        s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-1);
        cache.upsertStations({s});
    }

    RadioCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &RadioCacheValidator::finished);

    validator.start();
    validator.start();  // second call should be a no-op

    // Both calls: first starts async work, second is ignored.
    // finished() comes asynchronously once network requests conclude.
    CHECK(finishedSpy.size() == 0);  // not yet finished
    // Wait for actual completion (will fail due to no network — that's fine,
    // we just test that the second start didn't crash).
    finishedSpy.wait(20000);
    CHECK(finishedSpy.size() == 1);  // exactly one finish
}

TEST_CASE("validator: stations get checked results written back")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    RadioCache cache;
    REQUIRE(cache.open(tmpDir.filePath("radio.db")));

    // Insert a station with an old last_check_time to force re-check.
    CachedStation s = makeStation(1);
    s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-1);
    cache.upsertStations({s});

    RadioCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &RadioCacheValidator::finished);
    QSignalSpy progressSpy(&validator, &RadioCacheValidator::progress);

    validator.start();

    // The validator will attempt HEAD requests which will fail.
    // finished() comes asynchronously.
    REQUIRE(finishedSpy.wait(30000));  // allow for network timeouts
    CHECK(finishedSpy.size() == 1);
    CHECK(progressSpy.size() > 0);

    // Verify the cache was updated.
    auto updated = cache.station(QStringLiteral("uuid-1"));
    CHECK(updated.has_value());
    CHECK(updated->lastcheckok == false);  // network request failed
    CHECK(updated->consecutiveFailures >= 1);
}

TEST_CASE("validator: destroyed while running is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    RadioCache cache;
    REQUIRE(cache.open(tmpDir.filePath("radio.db")));

    QVector<CachedStation> batch;
    for (int i = 0; i < 10; ++i)
        batch.append(makeStation(i));
    cache.upsertStations(batch);

    // Create validator on heap, start it, delete it immediately.
    // Should not crash.
    auto *validator = new RadioCacheValidator(&cache, nullptr);
    validator->start();
    delete validator;  // ~RadioCacheValidator calls cancel()
}
