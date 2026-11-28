/**
 * @file stream-cache.cpp
 * @brief Persistent SQLite cache for station metadata.
 *
 * Schema versioning: current version is 1. On open(), if schema_version
 * is absent or lower, migration runs.
 */

#include "stream-cache.h"

#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>
#include <QDateTime>
#include <QtConcurrent>
#include <sqlite3.h>

// ── Helper: open a worker-thread sqlite3 connection ──────────────────────────
// (Duplicated from stream-browser.cpp because the static clearAll path runs
//  on QThreadPool and must not touch the main-thread db_ handle.)

static sqlite3 *openWorkerDb(const QString &path)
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

// ── Schema DDL ───────────────────────────────────────────────────────────────

static const char *kSchemaV1 = R"(
CREATE TABLE IF NOT EXISTS schema_version (
    version INTEGER PRIMARY KEY
);

INSERT INTO schema_version (version) VALUES (1);

CREATE TABLE IF NOT EXISTS stations (
    stationuuid      TEXT PRIMARY KEY,
    changeuuid       TEXT NOT NULL DEFAULT '',
    name             TEXT NOT NULL DEFAULT '',
    url              TEXT NOT NULL DEFAULT '',
    url_resolved     TEXT NOT NULL DEFAULT '',
    homepage         TEXT NOT NULL DEFAULT '',
    favicon          TEXT NOT NULL DEFAULT '',
    tags             TEXT NOT NULL DEFAULT '',
    countrycode      TEXT NOT NULL DEFAULT '',
    language         TEXT NOT NULL DEFAULT '',
    codec            TEXT NOT NULL DEFAULT '',
    bitrate          INTEGER NOT NULL DEFAULT 0,
    hls              INTEGER NOT NULL DEFAULT 0,
    lastcheckok      INTEGER NOT NULL DEFAULT 0,
    clickcount       INTEGER NOT NULL DEFAULT 0,
    clicktrend       INTEGER NOT NULL DEFAULT 0,
    votes            INTEGER NOT NULL DEFAULT 0,
    source           TEXT NOT NULL DEFAULT 'radio-browser',

    -- Internal
    last_check_time  TEXT NOT NULL DEFAULT '',
    last_ok_time     TEXT NOT NULL DEFAULT '',
    consecutive_failures INTEGER NOT NULL DEFAULT 0,
    dead             INTEGER NOT NULL DEFAULT 0
);

CREATE INDEX IF NOT EXISTS idx_stations_tags ON stations(tags);
CREATE INDEX IF NOT EXISTS idx_stations_name ON stations(name);
CREATE INDEX IF NOT EXISTS idx_stations_dead ON stations(dead);
CREATE INDEX IF NOT EXISTS idx_stations_lastcheck ON stations(last_check_time);
CREATE INDEX IF NOT EXISTS idx_stations_source ON stations(source);

CREATE TABLE IF NOT EXISTS facets (
    kind           TEXT NOT NULL,
    value          TEXT NOT NULL,
    stationcount   INTEGER NOT NULL DEFAULT 0,
    PRIMARY KEY (kind, value)
);

CREATE TABLE IF NOT EXISTS source_meta (
    key            TEXT PRIMARY KEY,
    val            TEXT NOT NULL DEFAULT ''
);
)";

// Static helpers to avoid repeating QByteArray conversions
namespace {

QString e(const QString &s) {
    // SQLite quote — simple single-quote doubling is enough for our use
    // (no Unicode escapes needed in station data).
    QString out = s;
    out.replace("'", "''");
    return out;
}

QByteArray toUtf8(const QString &s) { return s.toUtf8(); }

} // anonymous namespace

// ── Construction / open / close ──────────────────────────────────────────────

StreamCache::StreamCache(QObject *parent)
    : QObject(parent)
{
}

StreamCache::~StreamCache()
{
    close();
}

bool StreamCache::open(const QString &dbPath)
{
    if (open_) return true;

    if (dbPath.isEmpty()) {
        const QString cacheDir = QStandardPaths::writableLocation(
            QStandardPaths::CacheLocation) + QStringLiteral("/streams");
        QDir().mkpath(cacheDir);
        dbPath_ = cacheDir + QStringLiteral("/streams.db");
    } else {
        dbPath_ = dbPath;
    }

    QDir().mkpath(QFileInfo(dbPath_).absolutePath());

    if (sqlite3_open(dbPath_.toUtf8().constData(), &db_) != SQLITE_OK) {
        qWarning() << "StreamCache: failed to open" << dbPath_;
        db_ = nullptr;
        return false;
    }

    // Performance pragmas
    sqlite3_exec(db_, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA cache_size=-2048", nullptr, nullptr, nullptr);  // 2 MB
    sqlite3_busy_timeout(db_, 5000);  // Wait up to 5 s for concurrent writer

    migrateSchema();
    open_ = true;
    qInfo() << "StreamCache: opened" << dbPath_;
    return true;
}

void StreamCache::close()
{
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
    open_ = false;
}

// ── Schema migration ────────────────────────────────────────────────────────

void StreamCache::migrateSchema()
{
    if (!db_) return;

    // Check current version
    int version = 0;
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db_,
                "SELECT version FROM schema_version ORDER BY version DESC LIMIT 1",
                -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW)
                version = sqlite3_column_int(stmt, 0);
            sqlite3_finalize(stmt);
        }
    }

    if (version >= 1) return;  // up to date

    // Run v1 schema
    char *err = nullptr;
    if (sqlite3_exec(db_, kSchemaV1, nullptr, nullptr, &err) != SQLITE_OK) {
        qWarning() << "StreamCache: schema migration failed:" << err;
        sqlite3_free(err);
    }
}

// ── Batch writes (static helpers — thread-safe, take explicit sqlite3 handle) ──

void StreamCache::upsertStations(sqlite3 *db, const QVector<CachedStation> &stations)
{
    if (!db || stations.isEmpty()) return;

    sqlite3_exec(db, "BEGIN TRANSACTION", nullptr, nullptr, nullptr);

    // Каталог обновляется, вердикты валидатора — нет.  "INSERT OR REPLACE"
    // стирал бы last_check_time / last_ok_time / consecutive_failures / dead
    // при каждом refresh (импорт ими не располагает и приносил бы нули), то
    // есть результат проверки жил бы ровно до следующего обновления базы.
    // Внутренние поля сбрасываются только когда сменился адрес: старый вердикт
    // к новому URL отношения не имеет.
    const char *sql = R"(
        INSERT INTO stations
            (stationuuid, changeuuid, name, url, url_resolved,
             homepage, favicon, tags, countrycode, language,
             codec, bitrate, hls, lastcheckok,
             clickcount, clicktrend, votes, source,
             last_check_time, last_ok_time, consecutive_failures, dead)
        VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10,
                ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22)
        ON CONFLICT(stationuuid) DO UPDATE SET
            changeuuid  = excluded.changeuuid,
            name        = excluded.name,
            url         = excluded.url,
            url_resolved = excluded.url_resolved,
            homepage    = excluded.homepage,
            favicon     = excluded.favicon,
            tags        = excluded.tags,
            countrycode = excluded.countrycode,
            language    = excluded.language,
            codec       = excluded.codec,
            bitrate     = excluded.bitrate,
            hls         = excluded.hls,
            clickcount  = excluded.clickcount,
            clicktrend  = excluded.clicktrend,
            votes       = excluded.votes,
            source      = excluded.source,
            lastcheckok = CASE WHEN stations.url IS NOT excluded.url
                               THEN excluded.lastcheckok ELSE stations.lastcheckok END,
            last_check_time = CASE WHEN stations.url IS NOT excluded.url
                               THEN '' ELSE stations.last_check_time END,
            last_ok_time    = CASE WHEN stations.url IS NOT excluded.url
                               THEN '' ELSE stations.last_ok_time END,
            consecutive_failures = CASE WHEN stations.url IS NOT excluded.url
                               THEN 0 ELSE stations.consecutive_failures END,
            dead = CASE WHEN stations.url IS NOT excluded.url
                               THEN 0 ELSE stations.dead END
    )";

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        qWarning() << "StreamCache: upsert prepare failed";
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        return;
    }

    for (const auto &s : stations) {
        sqlite3_bind_text(stmt, 1,  toUtf8(s.stationuuid),  -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 2,  toUtf8(s.changeuuid),   -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 3,  toUtf8(s.name),         -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4,  toUtf8(s.url),          -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 5,  toUtf8(s.urlResolved),  -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 6,  toUtf8(s.homepage),     -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 7,  toUtf8(s.favicon),      -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 8,  toUtf8(s.tags),         -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 9,  toUtf8(s.countrycode),  -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 10, toUtf8(s.language),     -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 11, toUtf8(s.codec),        -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt,  12, s.bitrate);
        sqlite3_bind_int(stmt,  13, s.hls ? 1 : 0);
        sqlite3_bind_int(stmt,  14, s.lastcheckok ? 1 : 0);
        sqlite3_bind_int(stmt,  15, s.clickcount);
        sqlite3_bind_int(stmt,  16, s.clicktrend);
        sqlite3_bind_int(stmt,  17, s.votes);
        sqlite3_bind_text(stmt, 18, toUtf8(s.source),       -1, SQLITE_TRANSIENT);
        // '' означает «никогда не проверяли».  Подставлять сюда current time
        // нельзя: выборка валидатора (StreamCache::stationsNeedingCheck) берёт
        // станцию по возрасту last_check_time, и свежая метка времени прятала
        // бы весь только что загруженный каталог от первой же проверки.
        // Колонки NOT NULL, поэтому именно '' , а не NULL — constData() у
        // пустого QByteArray указывает на терминирующий ноль, а не на nullptr.
        const QByteArray checkTime = toUtf8(s.lastCheckTime.isValid()
                                        ? s.lastCheckTime.toString(Qt::ISODate) : QString());
        const QByteArray okTime    = toUtf8(s.lastOkTime.isValid()
                                        ? s.lastOkTime.toString(Qt::ISODate) : QString());
        sqlite3_bind_text(stmt, 19, checkTime.constData(),  -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 20, okTime.constData(),     -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt,  21, s.consecutiveFailures);
        sqlite3_bind_int(stmt,  22, s.dead ? 1 : 0);

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            qWarning() << "StreamCache: upsert failed for" << s.stationuuid;
        }
        sqlite3_reset(stmt);
    }

    sqlite3_finalize(stmt);

    if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        qWarning() << "StreamCache: upsert COMMIT failed —"
                   << sqlite3_errmsg(db) << " — rolling back"
                   << stations.size() << "stations";
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    }
}

void StreamCache::replaceFacets(sqlite3 *db, const QString &kind,
                               const QVector<CachedFacet> &facets)
{
    if (!db) return;

    // Prepare INSERT statement first — если не получается, не начинаем транзакцию
    const char *insertSql = "INSERT OR REPLACE INTO facets (kind, value, stationcount) VALUES (?, ?, ?)";
    sqlite3_stmt *insertStmt = nullptr;
    if (sqlite3_prepare_v2(db, insertSql, -1, &insertStmt, nullptr) != SQLITE_OK)
        return;

    sqlite3_exec(db, "BEGIN TRANSACTION", nullptr, nullptr, nullptr);

    // Delete old facets of this kind
    {
        sqlite3_stmt *delStmt = nullptr;
        const QByteArray k = toUtf8(kind);
        if (sqlite3_prepare_v2(db,
                "DELETE FROM facets WHERE kind = ?", -1, &delStmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(delStmt, 1, k.constData(), -1, SQLITE_TRANSIENT);
            sqlite3_step(delStmt);
            sqlite3_finalize(delStmt);
        }
    }

    // Insert new facets
    bool ok = true;
    for (const auto &f : facets) {
        sqlite3_bind_text(insertStmt, 1, toUtf8(kind).constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(insertStmt, 2, toUtf8(f.value).constData(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(insertStmt,  3, f.stationCount);
        if (sqlite3_step(insertStmt) != SQLITE_DONE) {
            qWarning() << "StreamCache: facet insert failed for" << f.value;
            ok = false;
        }
        sqlite3_reset(insertStmt);
    }

    sqlite3_finalize(insertStmt);

    if (ok)
        sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr);
    else
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
}

void StreamCache::setMeta(sqlite3 *db, const QString &key, const QString &value)
{
    if (!db) return;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "INSERT OR REPLACE INTO source_meta (key, val) VALUES (?, ?)",
            -1, &stmt, nullptr) != SQLITE_OK) return;

    sqlite3_bind_text(stmt, 1, toUtf8(key).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, toUtf8(value).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

// ── Instance methods (delegate to static, emit signals) ─────────────────────

void StreamCache::upsertStations(const QVector<CachedStation> &stations)
{
    upsertStations(db_, stations);
    emit cacheUpdated();
}

void StreamCache::replaceFacets(const QString &kind, const QVector<CachedFacet> &facets)
{
    replaceFacets(db_, kind, facets);
    emit cacheUpdated();
}

void StreamCache::setMeta(const QString &key, const QString &value)
{
    setMeta(db_, key, value);
}

QString StreamCache::meta(const QString &key, const QString &defaultValue) const
{
    if (!db_) return defaultValue;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "SELECT val FROM source_meta WHERE key = ?", -1, &stmt, nullptr) != SQLITE_OK)
        return defaultValue;

    sqlite3_bind_text(stmt, 1, toUtf8(key).constData(), -1, SQLITE_TRANSIENT);
    QString result;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        result = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
    }
    sqlite3_finalize(stmt);
    return result.isEmpty() ? defaultValue : result;
}

// ── Reads ────────────────────────────────────────────────────────────────────

QVector<CachedFacet> StreamCache::facets(const QString &kind) const
{
    QVector<CachedFacet> out;
    if (!db_) return out;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "SELECT value, stationcount FROM facets WHERE kind = ? ORDER BY stationcount DESC",
            -1, &stmt, nullptr) != SQLITE_OK) return out;

    sqlite3_bind_text(stmt, 1, toUtf8(kind).constData(), -1, SQLITE_TRANSIENT);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CachedFacet f;
        f.kind = kind;
        f.value = QString::fromUtf8(
            reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
        f.stationCount = sqlite3_column_int(stmt, 1);
        out.append(f);
    }
    sqlite3_finalize(stmt);
    return out;
}

QVector<CachedStation> StreamCache::stations(const QString &kind, const QString &value,
                                            int limit, int offset,
                                            bool randomOrder) const
{
    QVector<CachedStation> out;
    if (!db_) return out;

    // Build query based on kind
    QString sql = QStringLiteral("SELECT * FROM stations WHERE dead = 0");
    QVector<QString> binds;

    if (!kind.isEmpty() && !value.isEmpty()) {
        if (kind == QStringLiteral("genre")) {
            if (value == QStringLiteral("Unsorted")) {
                // Special pseudo-facet: stations with no tags
                sql += QStringLiteral(" AND tags = ''");
            } else {
                // genres are stored in tags CSV — search with LIKE
                sql += QStringLiteral(" AND ',' || tags || ',' LIKE ?");
                binds.append(QStringLiteral("%,") + value + QStringLiteral(",%"));
            }
        } else if (kind == QStringLiteral("country")) {
            sql += QStringLiteral(" AND LOWER(countrycode) = LOWER(?)");
            binds.append(value);
        } else if (kind == QStringLiteral("language")) {
            sql += QStringLiteral(" AND LOWER(language) = LOWER(?)");
            binds.append(value);
        } else if (kind == QStringLiteral("source")) {
            sql += QStringLiteral(" AND source = ?");
            binds.append(value);
        }
    }

    // Random order uses stationuuid (≈ random, MD5-based), backed by PK index.
    if (randomOrder)
        sql += QStringLiteral(" ORDER BY stationuuid");
    else
        sql += QStringLiteral(" ORDER BY clickcount DESC");

    if (limit > 0)
        sql += QStringLiteral(" LIMIT ?");
    if (offset > 0)
        sql += QStringLiteral(" OFFSET ?");

    // Prepare and bind
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    int idx = 1;
    for (const auto &b : binds)
        sqlite3_bind_text(stmt, idx++, toUtf8(b).constData(), -1, SQLITE_TRANSIENT);
    if (limit > 0)
        sqlite3_bind_int(stmt, idx++, limit);
    if (offset > 0)
        sqlite3_bind_int(stmt, idx++, offset);

    out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);
    return out;
}

QVector<CachedStation> StreamCache::searchStations(const QString &query,
                                                   int limit, int offset) const
{
    QVector<CachedStation> out;
    if (!db_ || query.isEmpty()) return out;

    sqlite3_stmt *stmt = nullptr;
    const QString sql = QStringLiteral(
        "SELECT * FROM stations WHERE dead = 0 AND name LIKE ? ORDER BY clickcount DESC LIMIT ? OFFSET ?");

    if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    const QString like = QStringLiteral("%") + query + QStringLiteral("%");
    sqlite3_bind_text(stmt, 1, toUtf8(like).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, limit);
    sqlite3_bind_int(stmt, 3, offset);

    out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);
    return out;
}

QVector<CachedStation> StreamCache::searchStations(const QString &kind,
                                                   const QString &value,
                                                   const QString &query,
                                                   int limit, int offset) const
{
    QVector<CachedStation> out;
    if (!db_ || query.isEmpty()) return out;

    // Build query: facet filter + name LIKE
    QString sql = QStringLiteral("SELECT * FROM stations WHERE dead = 0 AND name LIKE ?");
    QVector<QString> binds;
    const QString like = QStringLiteral("%") + query + QStringLiteral("%");
    binds.append(like);

    if (!kind.isEmpty() && !value.isEmpty()) {
        if (kind == QStringLiteral("country")) {
            sql += QStringLiteral(" AND LOWER(countrycode) = LOWER(?)");
            binds.append(value);
        } else if (kind == QStringLiteral("language")) {
            sql += QStringLiteral(" AND LOWER(language) = LOWER(?)");
            binds.append(value);
        } else if (kind == QStringLiteral("genre")) {
            if (value == QStringLiteral("Unsorted")) {
                sql += QStringLiteral(" AND tags = ''");
            } else {
                sql += QStringLiteral(" AND ',' || tags || ',' LIKE ?");
                binds.append(QStringLiteral("%,") + value + QStringLiteral(",%"));
            }
        } else if (kind == QStringLiteral("source")) {
            sql += QStringLiteral(" AND source = ?");
            binds.append(value);
        }
    }

    sql += QStringLiteral(" ORDER BY clickcount DESC LIMIT ? OFFSET ?");

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    int idx = 1;
    sqlite3_bind_text(stmt, idx++, toUtf8(binds[0]).constData(), -1, SQLITE_TRANSIENT);
    if (binds.size() > 1)
        sqlite3_bind_text(stmt, idx++, toUtf8(binds[1]).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, idx++, limit);
    sqlite3_bind_int(stmt, idx++, offset);

    out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);
    return out;
}

std::optional<CachedStation> StreamCache::station(const QString &uuid) const
{
    if (!db_) return std::nullopt;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "SELECT * FROM stations WHERE stationuuid = ?", -1, &stmt, nullptr) != SQLITE_OK)
        return std::nullopt;

    sqlite3_bind_text(stmt, 1, toUtf8(uuid).constData(), -1, SQLITE_TRANSIENT);
    auto out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);
    return out.isEmpty() ? std::nullopt : std::make_optional(out.first());
}

QVector<CachedStation> StreamCache::stationsNeedingCheck(int minAgeSec,
                                                         int maxCount) const
{
    QVector<CachedStation> out;
    if (!db_) return out;

    sqlite3_stmt *stmt = nullptr;
    // Find stations where:
    //   - last_check_time is empty OR
    //   - last_check_time is older than minAgeSec (for previously ok) OR
    //   - last_check_time is older than 1h (for previously failed)
    const QString sql = QStringLiteral(
        "SELECT * FROM stations WHERE dead = 0 AND ("
        "  last_check_time = ''"
        "  OR (lastcheckok = 1 AND last_check_time < datetime('now', ?))"
        "  OR (lastcheckok = 0 AND last_check_time < datetime('now', '-1 hours'))"
        ") ORDER BY last_check_time ASC LIMIT ?");

    if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    const QString ago = QStringLiteral("-") + QString::number(minAgeSec) + QStringLiteral(" seconds");
    sqlite3_bind_text(stmt, 1, toUtf8(ago).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, maxCount);

    out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);
    return out;
}

// ── Cache maintenance ───────────────────────────────────────────────────────

void StreamCache::updateCheckResult(const QString &uuid, bool ok)
{
    if (!db_) return;

    const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    sqlite3_stmt *stmt = nullptr;

    if (ok) {
        if (sqlite3_prepare_v2(db_,
                "UPDATE stations SET lastcheckok = 1, last_check_time = ?, "
                "last_ok_time = ?, consecutive_failures = 0 WHERE stationuuid = ?",
                -1, &stmt, nullptr) != SQLITE_OK) return;
    } else {
        if (sqlite3_prepare_v2(db_,
                "UPDATE stations SET lastcheckok = 0, last_check_time = ?, "
                "consecutive_failures = consecutive_failures + 1 WHERE stationuuid = ?",
                -1, &stmt, nullptr) != SQLITE_OK) return;
    }

    sqlite3_bind_text(stmt, 1, toUtf8(now).constData(), -1, SQLITE_TRANSIENT);
    if (ok)
        sqlite3_bind_text(stmt, 2, toUtf8(now).constData(), -1, SQLITE_TRANSIENT);
    const int bindIdx = ok ? 3 : 2;
    sqlite3_bind_text(stmt, bindIdx, toUtf8(uuid).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void StreamCache::touchChecked(const QString &uuid)
{
    if (!db_) return;

    // Только отметка времени: lastcheckok и consecutive_failures остаются
    // как были — вердикта на этот ответ не было.
    const QString now = QDateTime::currentDateTimeUtc().toString(Qt::ISODate);
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "UPDATE stations SET last_check_time = ? WHERE stationuuid = ?",
            -1, &stmt, nullptr) != SQLITE_OK) return;

    sqlite3_bind_text(stmt, 1, toUtf8(now).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, toUtf8(uuid).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void StreamCache::markDead(const QString &uuid)
{
    if (!db_) return;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "UPDATE stations SET dead = 1 WHERE stationuuid = ?",
            -1, &stmt, nullptr) != SQLITE_OK) return;

    sqlite3_bind_text(stmt, 1, toUtf8(uuid).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

int StreamCache::purgeDead(int days)
{
    if (!db_) return 0;

    sqlite3_stmt *stmt = nullptr;
    const QString sql = QStringLiteral(
        "DELETE FROM stations WHERE dead = 1 AND last_ok_time != '' "
        "AND last_ok_time < datetime('now', ?)");

    if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return 0;

    const QString ago = QStringLiteral("-") + QString::number(days) + QStringLiteral(" days");
    sqlite3_bind_text(stmt, 1, toUtf8(ago).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    const int removed = sqlite3_changes(db_);
    sqlite3_finalize(stmt);
    return removed;
}

CacheStats StreamCache::stats() const
{
    CacheStats st = {};
    if (!db_) return st;

    sqlite3_stmt *stmt = nullptr;

    // Total
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM stations", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) st.totalStations = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }

    // Dead
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM stations WHERE dead = 1", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) st.deadStations = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }

    // By source
    struct { int *ptr; const char *src; } sources[] = {
        { &st.stationsBySource[0], "radio-browser" },
        { &st.stationsBySource[1], "junguler" },
        { &st.stationsBySource[2], "radioparadise" },
    };
    for (const auto &s : sources) {
        const QString sql = QStringLiteral("SELECT COUNT(*) FROM stations WHERE source = ?");
        if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, s.src, -1, SQLITE_STATIC);
            if (sqlite3_step(stmt) == SQLITE_ROW) *s.ptr = sqlite3_column_int(stmt, 0);
            sqlite3_finalize(stmt);
        }
    }

    // Facet counts
    struct { int *ptr; const char *k; } kinds[] = {
        { &st.facetCount[0], "genre" },
        { &st.facetCount[1], "country" },
        { &st.facetCount[2], "language" },
    };
    for (const auto &k : kinds) {
        const QString sql = QStringLiteral("SELECT COUNT(*) FROM facets WHERE kind = ?");
        if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_text(stmt, 1, k.k, -1, SQLITE_STATIC);
            if (sqlite3_step(stmt) == SQLITE_ROW) *k.ptr = sqlite3_column_int(stmt, 0);
            sqlite3_finalize(stmt);
        }
    }

    return st;
}

bool StreamCache::hasData() const
{
    if (!db_) return false;
    sqlite3_stmt *stmt = nullptr;
    bool has = false;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM stations LIMIT 1", -1, &stmt, nullptr) == SQLITE_OK) {
        has = (sqlite3_step(stmt) == SQLITE_ROW);
        sqlite3_finalize(stmt);
    }
    return has;
}

void StreamCache::walCheckpoint()
{
    if (!db_) return;
    sqlite3_exec(db_, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
}

void StreamCache::walCheckpoint(sqlite3 *db)
{
    if (!db) return;
    sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Facet recount — remove empty categories, fix counts ─────────────────────
// ══════════════════════════════════════════════════════════════════════════════

/// Helper: read existing facets of one kind into a lower→original case map.
static QHash<QString, QString> readFacetValueMap(sqlite3 *db, const char *kind)
{
    QHash<QString, QString> map;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "SELECT value FROM facets WHERE kind = ?",
            -1, &stmt, nullptr) != SQLITE_OK)
        return map;
    sqlite3_bind_text(stmt, 1, kind, -1, SQLITE_STATIC);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const auto *val = sqlite3_column_text(stmt, 0);
        if (val) {
            const QString v = QString::fromUtf8(
                reinterpret_cast<const char *>(val));
            map.insert(v.toLower(), v);
        }
    }
    sqlite3_finalize(stmt);
    return map;
}

/** @brief Optimised static recount — 3 scans instead of N.
 *
 *  Countries and languages use GROUP BY (one scan each).
 *  Genres use a single pass with CSV splitting in application code.
 *  Original facet case is preserved via a lookup map. */
void StreamCache::recountFacets(sqlite3 *db)
{
    if (!db) return;

    // ── Countries ──────────────────────────────────────────────────
    {
        // Preserve display case from existing DB values
        const auto orig = readFacetValueMap(db, "country");
        QHash<QString, int> counts;

        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT LOWER(countrycode), COUNT(*) FROM stations"
                " WHERE dead=0 AND countrycode != ''"
                " GROUP BY LOWER(countrycode)",
                -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto *val = sqlite3_column_text(stmt, 0);
                if (val)
                    counts[QString::fromUtf8(
                        reinterpret_cast<const char*>(val))]
                        = sqlite3_column_int(stmt, 1);
            }
            sqlite3_finalize(stmt);
        }

        QVector<CachedFacet> facets;
        facets.reserve(counts.size());
        for (auto it = counts.constBegin(); it != counts.constEnd(); ++it)
            facets.append({QStringLiteral("country"),
                           orig.value(it.key(), it.key()), it.value()});
        replaceFacets(db, QStringLiteral("country"), facets);
    }

    // ── Languages ──────────────────────────────────────────────────
    {
        const auto orig = readFacetValueMap(db, "language");
        QHash<QString, int> counts;

        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT LOWER(language), COUNT(*) FROM stations"
                " WHERE dead=0 AND language != ''"
                " GROUP BY LOWER(language)",
                -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto *val = sqlite3_column_text(stmt, 0);
                if (val)
                    counts[QString::fromUtf8(
                        reinterpret_cast<const char*>(val))]
                        = sqlite3_column_int(stmt, 1);
            }
            sqlite3_finalize(stmt);
        }

        QVector<CachedFacet> facets;
        facets.reserve(counts.size());
        for (auto it = counts.constBegin(); it != counts.constEnd(); ++it)
            facets.append({QStringLiteral("language"),
                           orig.value(it.key(), it.key()), it.value()});
        replaceFacets(db, QStringLiteral("language"), facets);
    }

    // ── Genres ─────────────────────────────────────────────────────
    {
        const auto orig = readFacetValueMap(db, "genre");
        QHash<QString, int> counts;

        // Count explicitly-tagged stations (existing behaviour)
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db,
                "SELECT LOWER(tags) FROM stations"
                " WHERE dead=0 AND tags != ''",
                -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto *val = sqlite3_column_text(stmt, 0);
                if (val) {
                    const QString tags = QString::fromUtf8(
                        reinterpret_cast<const char*>(val));
                    const auto parts = tags.split(QStringLiteral(","),
                                                  Qt::SkipEmptyParts);
                    for (const auto &tag : parts) {
                        const QString t = tag.trimmed();
                        if (!t.isEmpty())
                            counts[t]++;
                    }
                }
            }
            sqlite3_finalize(stmt);
        }

        // Count untagged stations → put under "Unsorted"
        if (sqlite3_prepare_v2(db,
                "SELECT COUNT(*) FROM stations"
                " WHERE dead=0 AND tags = ''",
                -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW) {
                int empty = sqlite3_column_int(stmt, 0);
                if (empty > 0)
                    counts[QStringLiteral("Unsorted")] = empty;
            }
            sqlite3_finalize(stmt);
        }

        QVector<CachedFacet> facets;
        facets.reserve(counts.size());
        for (auto it = counts.constBegin(); it != counts.constEnd(); ++it)
            facets.append({QStringLiteral("genre"),
                           orig.value(it.key().toLower(), it.key()),
                           it.value()});
        replaceFacets(db, QStringLiteral("genre"), facets);
    }
}

void StreamCache::recountFacets()
{
    // Delegate to the static optimised version on the main-thread handle.
    // For large databases consider calling the static version on a
    // worker connection to avoid blocking the GUI.
    recountFacets(db_);
}

void StreamCache::clearAll()
{
    if (!db_) return;

    // Schedule background DDL + VACUUM so the GUI never blocks.
    const QString path = dbPath_;
    QtConcurrent::run([path]() {
        sqlite3 *db = openWorkerDb(path);
        if (!db) return;
        StreamCache::clearAll(db);
        sqlite3_close(db);
    }).then(this, [this]() {
        emit cacheUpdated();
    });
}

void StreamCache::clearAll(sqlite3 *db)
{
    if (!db) return;

    // DROP TABLE is orders of magnitude faster than DELETE for large tables
    // (DDL vs DML — no per-row MVCC, no index maintenance).
    sqlite3_exec(db, "DROP TABLE IF EXISTS stations", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS facets", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS source_meta", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS schema_version", nullptr, nullptr, nullptr);

    // Recreate schema
    sqlite3_exec(db, kSchemaV1, nullptr, nullptr, nullptr);

    // Flush WAL
    sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);

    // VACUUM to reclaim disk space from dropped tables / freelist bloat.
    // SQLite never shrinks the file on DROP; for a multi-GB database that
    // has been cleared many times, this can save gigabytes of disk.
    sqlite3_exec(db, "VACUUM", nullptr, nullptr, nullptr);
}

// ── Internal helper ─────────────────────────────────────────────────────────

QVector<CachedStation> StreamCache::readStationsRaw(sqlite3_stmt *stmt) const
{
    QVector<CachedStation> out;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        CachedStation s;
        int col = 0;
        auto txt = [&](int c) -> QString {
            const auto *p = sqlite3_column_text(stmt, c);
            return p ? QString::fromUtf8(reinterpret_cast<const char *>(p)) : QString();
        };

        s.stationuuid    = txt(col++);
        s.changeuuid     = txt(col++);
        s.name           = txt(col++);
        s.url            = txt(col++);
        s.urlResolved    = txt(col++);
        s.homepage       = txt(col++);
        s.favicon        = txt(col++);
        s.tags           = txt(col++);
        s.countrycode    = txt(col++);
        s.language       = txt(col++);
        s.codec          = txt(col++);
        s.bitrate        = sqlite3_column_int(stmt, col++);
        s.hls            = sqlite3_column_int(stmt, col++) != 0;
        s.lastcheckok    = sqlite3_column_int(stmt, col++) != 0;
        s.clickcount     = sqlite3_column_int(stmt, col++);
        s.clicktrend     = sqlite3_column_int(stmt, col++);
        s.votes          = sqlite3_column_int(stmt, col++);
        s.source         = txt(col++);
        s.lastCheckTime  = QDateTime::fromString(txt(col++), Qt::ISODate);
        s.lastOkTime     = QDateTime::fromString(txt(col++), Qt::ISODate);
        s.consecutiveFailures = sqlite3_column_int(stmt, col++);
        s.dead           = sqlite3_column_int(stmt, col++) != 0;
        out.append(s);
    }
    return out;
}
