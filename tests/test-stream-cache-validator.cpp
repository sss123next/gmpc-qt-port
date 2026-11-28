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
#include <QTcpServer>
#include <QTcpSocket>
#include <memory>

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

TEST_CASE("validator: finished reports what was actually probed")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    StreamCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);

    validator.start();
    REQUIRE(waitForSignal(finishedSpy));
    REQUIRE(finishedSpy.size() == 1);

    // checked / total / ranToCompletion.  Пока сигнала не было, UI подставлял
    // в статус размер базы: ноль проверенных станций и полностью пройденный
    // пакет выглядели одинаково — «проверка завершена, 1.5 млн станций».
    REQUIRE(finishedSpy.at(0).size() == 3);
    CHECK(finishedSpy.at(0).at(0).toInt() == 0);
    CHECK(finishedSpy.at(0).at(1).toInt() == 0);
}

TEST_CASE("validator: start after cancel runs again")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    auto s = makeStation(1);
    s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-1);
    cache.upsertStations({s});

    StreamCacheValidator validator(&cache);
    validator.start();
    validator.cancel();
    CHECK_FALSE(validator.isRunning());

    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);
    validator.start();

    // Регрессия на мёртвую кнопку: cancel() дисконнектит ответы, так что
    // handleReply() уже не сбрасывал running_, и start() выходил из
    // `if (running_) return;` — второй запуск не происходил никогда.
    CHECK(validator.isRunning());
    validator.cancel();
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

// ── Фейковый HTTP-сервер ────────────────────────────────────────────────────

/** @brief Отвечает на HEAD заготовленным ответом, на GET — всегда 200.
 *
 *  Нужен для ответов, которых у публичных эндпоинтов не выпросишь: отказ от
 *  метода HEAD и ответ, не разбираемый как HTTP.  Оба решают, жива станция
 *  или мертва, а на реальном каталоге не воспроизводятся по требованию. */
class FakeStreamServer : public QTcpServer {
public:
    enum class HeadReply { MethodNotAllowed, NotHttp };

    explicit FakeStreamServer(HeadReply mode) : mode_(mode) {}

    int headCount = 0;
    int getCount  = 0;

    QString urlFor(const QString &path) const
    {
        return QStringLiteral("http://127.0.0.1:%1%2").arg(serverPort()).arg(path);
    }

protected:
    void incomingConnection(qintptr socketDescriptor) override
    {
        auto *sock = new QTcpSocket(this);
        if (!sock->setSocketDescriptor(socketDescriptor)) {
            delete sock;
            return;
        }
        auto conn = std::make_shared<QMetaObject::Connection>();
        *conn = connect(sock, &QTcpSocket::readyRead, sock,
                        [this, sock, conn]() {
            const QByteArray req = sock->readAll();
            if (req.isEmpty()) return;          // пустой readyRead — ждём дальше
            QObject::disconnect(*conn);         // один запрос — один ответ

            const bool isGet = req.startsWith("GET");
            if (isGet) ++getCount; else ++headCount;

            QByteArray out;
            if (isGet) {
                out = "HTTP/1.1 200 OK\r\n"
                      "Content-Length: 4\r\n"
                      "Connection: close\r\n\r\ndata";
            } else if (mode_ == HeadReply::MethodNotAllowed) {
                out = "HTTP/1.1 405 Method Not Allowed\r\n"
                      "Content-Length: 0\r\n"
                      "Connection: close\r\n\r\n";
            } else {
                out = "ICY 200 OK\r\nicy-name: Fake\r\nConnection: close\r\n\r\n";
            }
            sock->write(out);
            sock->flush();
            sock->disconnectFromHost();
        });
        connect(sock, &QAbstractSocket::disconnected, sock, &QObject::deleteLater);
    }

private:
    HeadReply mode_;
};

// ── Вердикты, зависящие от формы ответа ─────────────────────────────────────

TEST_CASE("validator: HEAD answered 405 is retried as GET, station stays alive")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    FakeStreamServer server(FakeStreamServer::HeadReply::MethodNotAllowed);
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    CachedStation s = makeStation(1);
    s.url         = server.urlFor(QStringLiteral("/live"));
    s.urlResolved = s.url;
    s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-1);
    s.consecutiveFailures = 2;   // один шаг до порога смерти
    cache.upsertStations({s});

    StreamCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);
    validator.start();
    REQUIRE(waitForSignal(finishedSpy));

    if (!finishedSpy.at(0).at(2).toBool()) {
        MESSAGE("Сеть недоступна — прогон не начался, ветка не проверена");
        return;
    }

    CHECK(server.headCount == 1);
    CHECK(server.getCount  == 1);   // без повтора GET станция была бы похоронена

    const auto st = cache.station(QStringLiteral("uuid-1"));
    REQUIRE(st.has_value());
    CHECK(st->consecutiveFailures == 0);
    CHECK_FALSE(st->dead);
    CHECK(st->lastOkTime.isValid());
}

TEST_CASE("validator: reply that is not HTTP gets no verdict")
{
    QTemporaryDir tmpDir;
    REQUIRE(tmpDir.isValid());

    FakeStreamServer server(FakeStreamServer::HeadReply::NotHttp);
    REQUIRE(server.listen(QHostAddress::LocalHost, 0));

    StreamCache cache;
    REQUIRE(cache.open(tmpDir.filePath("streams.db")));

    CachedStation s = makeStation(1);
    s.url         = server.urlFor(QStringLiteral("/live"));
    s.urlResolved = s.url;
    s.lastCheckTime = QDateTime::currentDateTimeUtc().addDays(-1);
    s.consecutiveFailures = 2;   // голый ICY-поток не должен доводить до 3
    cache.upsertStations({s});

    StreamCacheValidator validator(&cache);
    QSignalSpy finishedSpy(&validator, &StreamCacheValidator::finished);
    QSignalSpy changedSpy(&validator, &StreamCacheValidator::stationStatusChanged);
    validator.start();
    REQUIRE(waitForSignal(finishedSpy));

    if (!finishedSpy.at(0).at(2).toBool()) {
        MESSAGE("Сеть недоступна — прогон не начался, ветка не проверена");
        return;
    }

    CHECK(finishedSpy.at(0).at(0).toInt() == 1);   // станция обработана
    CHECK(changedSpy.size() == 0);                 // но вердикта не было

    const auto st = cache.station(QStringLiteral("uuid-1"));
    REQUIRE(st.has_value());
    // Отметка поставлена, иначе станция вечно вытесняла бы из пакета другие.
    CHECK(st->lastCheckTime.isValid());
    CHECK(st->consecutiveFailures == 2);
    CHECK_FALSE(st->dead);
}
