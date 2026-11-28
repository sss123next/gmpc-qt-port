#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-stream-cache-validator.cpp
 * @brief Unit tests for StreamCacheValidator (network-aware version).
 *
 * Tests lifecycle, cancellation, and resilience without real network.
 * The network probe to 1.1.1.1 will fail in most test environments,
 * so start() always completes asynchronously via probe-failure path.
 */

#include <QCoreApplication>
#include <QTemporaryDir>
#include <QSignalSpy>
#include <QTimer>
#include <QDir>

#include "streams/stream-cache.h"
#include "streams/stream-cache-validator.h"
#include "streams/stream-constants.h"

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

/// Wait for a signal or timeout. Returns true if signal was received.
static bool waitForSignal(QSignalSpy &spy, int timeoutMs = 15000)
{
    if (spy.size() > 0) return true;
    return spy.wait(timeoutMs);
}

// ── Tests ───────────────────────────────────────────────────────────────────

TEST_CASE("validator: empty cache emits finished after probe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    StreamCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);
    QSignalSpy progressSpy(&validator, &StreamCacheValidator::progress);

    validator.start();

    // start() is async now — network probe fires, then completes.
    // Regardless of probe outcome, finished() is emitted.
    REQUIRE(waitForSignal(finishedSpy));
    CHECK(finishedSpy.size() == 1);
    // There should be no stations, so no progress even if probe succeeded.
    CHECK(progressSpy.size() == 0);
}

TEST_CASE("validator: cancel before start is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));
    StreamCacheValidator validator(&cache);

    validator.cancel();  // should not crash
    CHECK_FALSE(validator.isRunning());
    CHECK_FALSE(validator.isPaused());
}

TEST_CASE("validator: double start is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    // Insert stations with OLD lastCheckTime so stationsNeedingCheck picks them.
    {
        auto s = makeStation(1);
        s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-1);
        cache.upsertStations({s});
    }

    StreamCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);

    validator.start();
    validator.start();  // second call should be a no-op

    CHECK(validator.isRunning());
    // Wait for completion (probe will fail, then finished()).
    REQUIRE(waitForSignal(finishedSpy));
    CHECK(finishedSpy.size() == 1);  // exactly one finish
}

TEST_CASE("validator: resume without pause is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));
    StreamCacheValidator validator(&cache);

    validator.resume();  // not paused → no-op
    CHECK_FALSE(validator.isRunning());
}

TEST_CASE("validator: destroyed while running is safe")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    QVector<CachedStation> batch;
    for (int i = 0; i < 10; ++i)
        batch.append(makeStation(i));
    cache.upsertStations(batch);

    // Create validator on heap, start it, delete it immediately.
    auto *validator = new StreamCacheValidator(&cache, nullptr);
    validator->start();
    delete validator;  // ~StreamCacheValidator calls cancel()
}

TEST_CASE("validator: network error does not mark station dead")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    // Station with very old check time and one prior failure.
    CachedStation s = makeStation(1);
    s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-7);
    s.consecutiveFailures = 1;  // not yet at the dead threshold (3)
    cache.upsertStations({s});

    StreamCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);
    QSignalSpy warnSpy(&validator, &StreamCacheValidator::warning);

    validator.start();
    REQUIRE(waitForSignal(finishedSpy));

    auto updated = cache.station(QStringLiteral("uuid-1"));
    CHECK(updated.has_value());

    // Whether the probe succeeded (network available in CI) or failed,
    // a single check should never mark the station dead — it takes 3
    // consecutive HTTP-level failures.
    CHECK(updated->dead == false);
    CHECK(updated->consecutiveFailures <= 2);  // at most one increment
}
