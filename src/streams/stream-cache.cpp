/**
 * @file stream-cache.cpp
 * @brief Persistent SQLite cache for station metadata.
 *
 * Schema versioning: current version is 1. On open(), if schema_version
 * is absent or lower, migration runs.
 */

#include "stream-cache.h"

#include "tools/log.h"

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
    // На каждое соединение своё: этот поток удаляет таблицы поиска (clearAll),
    // а каскад без включённых внешних ключей не работает.
    sqlite3_exec(db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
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

/** @brief v2: сохранённые онлайн-поиски.
 *
 *  Запрос и его результаты живут отдельно: запрос — строка с именем сервиса и
 *  временем обновления (её показывает дерево), результаты — снимок на момент
 *  поиска.  Вторичный поиск по тому же тексту заменяет снимок, а не дополняет:
 *  станцию, которую сервис перестал выдавать, нельзя показывать вечно.
 *
 *  Метки времени — UTC (datetime('now')), сравнивать их надо с
 *  QDateTime::currentDateTimeUtc().
 */
static const char *kSchemaV2 = R"(
CREATE TABLE IF NOT EXISTS searches (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    query        TEXT NOT NULL,
    service      TEXT NOT NULL DEFAULT 'all',
    created_at   TEXT NOT NULL DEFAULT (datetime('now')),
    updated_at   TEXT NOT NULL DEFAULT (datetime('now')),
    UNIQUE(query)
);

CREATE TABLE IF NOT EXISTS search_stations (
    id           INTEGER PRIMARY KEY AUTOINCREMENT,
    search_id    INTEGER NOT NULL REFERENCES searches(id) ON DELETE CASCADE,
    stationuuid  TEXT NOT NULL DEFAULT '',
    name         TEXT NOT NULL DEFAULT '',
    url          TEXT NOT NULL DEFAULT '',
    url_resolved TEXT NOT NULL DEFAULT '',
    homepage     TEXT NOT NULL DEFAULT '',
    favicon      TEXT NOT NULL DEFAULT '',
    tags         TEXT NOT NULL DEFAULT '',
    countrycode  TEXT NOT NULL DEFAULT '',
    language     TEXT NOT NULL DEFAULT '',
    codec        TEXT NOT NULL DEFAULT '',
    bitrate      INTEGER NOT NULL DEFAULT 0,
    hls          INTEGER NOT NULL DEFAULT 0,
    clickcount   INTEGER NOT NULL DEFAULT 0,
    source       TEXT NOT NULL DEFAULT 'radio-browser',
    -- Один и тот же поток, выданный двумя сервисами — одна строка поиска.
    UNIQUE(search_id, url)
);

CREATE INDEX IF NOT EXISTS idx_search_stations_search_id
    ON search_stations(search_id);
)";

/** @brief v3: индексы под чтение вкладки Streams. Ни одного нового поля.
 *
 *  Каждый построен так, чтобы одним обходом отдать и фильтр, и порядок
 *  сортировки: тогда `LIMIT 5000` обрывает обход, а не откладывается до
 *  «отсортировано всё».  Прежний план для фасета — полный обход 1.2 млн
 *  строк плюс `USE TEMP B-TREE FOR ORDER BY`.
 *
 *  Измерено на 1.3 млн станций (716 МБ, SQLite 3.53.3, Qt 6.12), чтение
 *  5000 строк: фасет по стране 2216 мс → 11 мс, по языку 2298 → 8, без
 *  фасета 2156 → 11, поиск по имени с LIMIT 50 479 → 0.3, пачка валидатора
 *  729 → 1.9.
 *
 *  Индексы на `(dead, …)`, а не на одной колонке, потому что любой запрос
 *  вкладки начинается с `dead = 0`: одиночный idx_stations_dead помогает
 *  ровно настолько, насколько помогает любой фильтр, после которого строки
 *  всё равно перебирают вслепую.
 *
 *  LOWER(countrycode) = LOWER(?) индекса не даёт никогда: LOWER от колонки
 *  planner с ключом индекса не сопоставляет.  Запись
 *  `countrycode = ? COLLATE NOCASE` остаётся сравнением колоночного ключа, и
 *  план получается настоящим двухколоночным seek:
 *  `SEARCH stations USING INDEX idx_alive_country (dead=? AND countrycode=?)`.
 *
 *  idx_alive_genre — единственная уступка: жанр лежит CSV-строкой, и
 *  «',' || tags || ',' LIKE ?» не сворачивается в равенство.  Индекс хотя бы
 *  идёт по убывающему clickcount, поэтому LIMIT останавливает обход на
 *  набранном — 331 мс вместо 2152 на «rock» (7% строк).
 *
 *  Сборка стоит 4.9 с на 1.3 млн строк (0.75/0.75/1.10/1.06 с на индекс +
 *  1.2 с ANALYZE; база растёт с 716 МБ до 808 МБ), поэтому она и выполняется
 *  вне open() — см. runSchemaV3().
 */
static const char *kSchemaV3 = R"(
CREATE INDEX IF NOT EXISTS idx_alive_country ON stations(dead, countrycode COLLATE NOCASE, clickcount DESC);
CREATE INDEX IF NOT EXISTS idx_alive_lang    ON stations(dead, language    COLLATE NOCASE, clickcount DESC);
CREATE INDEX IF NOT EXISTS idx_alive_genre   ON stations(dead, clickcount DESC, tags);
CREATE INDEX IF NOT EXISTS idx_alive_check   ON stations(dead, lastcheckok, last_check_time);
ANALYZE;
)";

/** @brief Метки времени прежних версий — к форме, с которой их сравнивает SQL.
 *
 *  stationsNeedingCheck() и purgeDead() сравнивают last_check_time и
 *  last_ok_time с datetime('now') как строки.  Версии до этой правки писали
 *  туда toString(Qt::ISODate) = «2026-11-30T05:32:02Z»; «T» больше пробела,
 *  поэтому такая строка лексически «новее» любого «now» этих суток — станция
 *  не попадала в выборку валидатора до полуночи и никогда не чистилась по
 *  сроку давности.  Текущие писатели это исправили (datetime('now')), запись
 *  нужна для строк, оставленных старыми версиями.
 *
 *  Одна инструкция, а не две: иначе по таблице 1.3 млн проходов вместо
 *  одного.  Цена — 0.67 с на 65 тысяч испорченных строк, тоже вне open().
 */
static const char *kSchemaV3TimeFix = R"(
UPDATE stations
   SET last_check_time = CASE WHEN last_check_time LIKE '____-__-__T%'
                              THEN substr(last_check_time, 1, 10) || ' ' || substr(last_check_time, 12, 8)
                              ELSE last_check_time END,
       last_ok_time    = CASE WHEN last_ok_time LIKE '____-__-__T%'
                              THEN substr(last_ok_time, 1, 10) || ' ' || substr(last_ok_time, 12, 8)
                              ELSE last_ok_time END
 WHERE last_check_time LIKE '____-__-__T%'
    OR last_ok_time    LIKE '____-__-__T%';
)";

/** @brief Строк, при которых v3 строится прямо в open().
 *
 *  Сборка линейна по числу строк: 3.7 мкс на строку (4.9 с с ANALYZE на
 *  1.3 млн, измерено).  50000 — это ~190 мс один раз при запуске, то есть за
 *  порог попадает и живой каталог radio-browser (~38 тысяч станций): обычный
 *  пользователь платит свои 0.2 с один раз и ни одного чтения без индексов
 *  не видит.  Откладывается только то, ради чего вся правка и затеяна, — база
 *  на сотни тысяч строк, где open() стал бы тем самым freeze: он вызывается
 *  из MainWindow на GUI-потоке. */
static const int kInlineSchemaUpgradeRows = 50000;

/** @brief True when stations has more than @p limit rows.
 *
 *  OFFSET внутри подзапроса обрывает обход, так что проба стоит десятки
 *  миллисекунд на 50000 строк и не зависит от размера базы дальше — полный
 *  обход ей не грозит ни на какой базе. */
static bool moreRowsThan(sqlite3 *db, int limit)
{
    sqlite3_stmt *stmt = nullptr;
    const QString sql = QStringLiteral(
        "SELECT (SELECT 1 FROM stations LIMIT 1 OFFSET %1) IS NOT NULL").arg(limit);
    if (sqlite3_prepare_v2(db, sql.toUtf8().constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    const bool more = sqlite3_step(stmt) == SQLITE_ROW && sqlite3_column_int(stmt, 0) == 1;
    sqlite3_finalize(stmt);
    return more;
}

/** @brief Переход v3 целиком: индексы, ANALYZE, чистка меток, версия.
 *
 *  Операторы идут отдельными autocommit-транзакциями, а не одной: писатель из
 *  GUI-потока (обновление каталога, вердикт валидатора) должен иметь возможность
 *  вставиться между ними, а не ждать 6.8 с на sqlite3_busy_timeout.
 *
 *  Идемпотентна: CREATE INDEX IF NOT EXISTS, а WHERE чистки меток после
 *  первого прохода не находит ничего.  Версия поднимается только когда
 *  прошёл весь набор, — сорванная на SQLITE_BUSY миграция повторится целиком.
 */
static bool runSchemaV3(sqlite3 *db)
{
    char *err = nullptr;
    bool ok = true;
    for (const char *sql : {kSchemaV3, kSchemaV3TimeFix}) {
        if (sqlite3_exec(db, sql, nullptr, nullptr, &err) != SQLITE_OK) {
            qWarning() << "StreamCache: v3 migration failed:" << err;
            sqlite3_free(err);
            ok = false;
        }
    }
    if (!ok)
        return false;

    err = nullptr;
    if (sqlite3_exec(db,
            "DELETE FROM schema_version;"
            "INSERT INTO schema_version (version) VALUES (3);",
            nullptr, nullptr, &err) != SQLITE_OK) {
        qWarning() << "StreamCache: v3 version bump failed:" << err;
        sqlite3_free(err);
        return false;
    }
    return true;
}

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

/** @brief Предикат фасета для выборок вида `WHERE dead = 0 AND <фасет>`.
 *
 *  Общая у StreamCache::stations() и StreamCache::searchStations(): обе
 *  выборки обязаны писать фасет одной формой, иначе та из них, что написана
 *  иначе, теряет индекс.  LOWER(col) = LOWER(?) индекса не даёт никогда —
 *  выражение от колонки planner с ключом idx_alive_* не сопоставляет, и план
 *  получается «обход таблицы + temp b-tree».  COLLATE на стороне значения
 *  оставляет сравнение колоночным:
 *  `SEARCH stations USING INDEX idx_alive_country (dead=? AND countrycode=?)`.
 *
 *  Genre живёт CSV-строкой, поэтому здесь (и только здесь) остаётся LIKE: он
 *  не сворачивается в равенство, и индексу достаётся лишь порядок обхода.
 */
void appendFacetPredicate(QString &sql, QVector<QString> &binds,
                          const QString &kind, const QString &value)
{
    if (kind.isEmpty() || value.isEmpty())
        return;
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
        sql += QStringLiteral(" AND countrycode = ? COLLATE NOCASE");
        binds.append(value);
    } else if (kind == QStringLiteral("language")) {
        sql += QStringLiteral(" AND language = ? COLLATE NOCASE");
        binds.append(value);
    }
}

/// Длина «2026-11-30 05:32:02» — канонической формы времени в этой базе.
/// Всё, что короче (в том числе «» = «никогда не проверяли»), меткой не является.
constexpr int kSqlUtcLength = 19;

/** @brief Разбирает метку времени SQLite (`datetime('now')`) как UTC.
 *
 *  SQLite считает время в UTC и не пишет ни часового пояса, ни смещения, —
 *  сравнивать его надо с QDateTime::currentDateTimeUtc(), а не с локальным.
 *
 *  QDateTime::fromString здесь не при чём не из-за вкуса, а из-за измерений
 *  (Qt 6.12, sqlite 3.53.3, 1.3 млн станций): 148 мкс на вызов с Qt::ISODate и
 *  393 мкс с явным форматом «yyyy-MM-dd HH:mm:ss».  Меток две на строку,
 *  строк — до kStreamStationQueryLimit, итого ~1.5 с из ~2.0 с, которые стоит
 *  открытие фасета, — причём ни одна из этих меток в таблице станций не
 *  показывается.  Разбор по фиксированным позициям стоит 0.44 мкс. */
QDateTime sqlUtcToDateTime(const QString &text)
{
    if (text.size() < kSqlUtcLength)
        return {};
    bool ok = false;
    const int year   = text.mid(0, 4).toInt(&ok);
    const int month  = ok ? text.mid(5, 2).toInt(&ok) : 0;
    const int day    = ok ? text.mid(8, 2).toInt(&ok) : 0;
    const int hour   = ok ? text.mid(11, 2).toInt(&ok) : 0;
    const int minute = ok ? text.mid(14, 2).toInt(&ok) : 0;
    const int second = ok ? text.mid(17, 2).toInt(&ok) : 0;
    if (!ok)
        return {};
    // Разделители не проверяются намеренно: на позициях 0..18 совпадают
    // «2026-11-30 05:32:02» (пишет SQLite) и «2026-11-30T05:32:02Z» (писал Qt
    // до того, как время стало общим для чтения и записи — см. kSqlUtcLength);
    // хвост «.zzzZ» просто отбрасывается.
    return QDateTime(QDate(year, month, day), QTime(hour, minute, second), Qt::UTC);
}

/** @brief Метка времени в той же форме, что пишет SQLite своим `datetime('now')`.
 *
 *  Форма должна быть общей для чтения и записи: выборка валидатора
 *  (StreamCache::stationsNeedingCheck) сравнивает last_check_time с
 *  datetime('now') как со строкой, а `toString(Qt::ISODate)` даёт
 *  «2026-11-30T05:32:02Z» — лексически это больше любого «2026-11-30 05:32:02»
 *  тех же суток («T» > пробела).  Проверенную станцию такой хвост делал
 *  «свежей» до конца календарных суток независимо от
 *  kStreamValidatorMinAgeSec, а в ORDER BY last_check_time ASC она навсегда
 *  уходила в конец очереди.
 *
 *  Форматирование, в отличие от разбора, дорогое место не занимает: 0.67 мкс. */
QString sqlUtcToString(const QDateTime &dt)
{
    if (!dt.isValid())
        return {};
    return dt.toUTC().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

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

    // Log database file size before opening
    QFileInfo dbInfo(dbPath_);
    if (dbInfo.exists()) {
        LOG_INFO("[STREAM-CACHE] opening database: {} ({} MB, {} rows exist)",
                 dbPath_, dbInfo.size() / (1024 * 1024),
                 dbInfo.size());
    } else {
        LOG_INFO("[STREAM-CACHE] creating new database: {}", dbPath_);
    }

    if (sqlite3_open(dbPath_.toUtf8().constData(), &db_) != SQLITE_OK) {
        LOG_ERROR("[STREAM-CACHE] FAILED to open {}: {}", dbPath_,
                  sqlite3_errmsg(db_));
        qWarning() << "StreamCache: failed to open" << dbPath_;
        db_ = nullptr;
        return false;
    }

    // Performance pragmas
    sqlite3_exec(db_, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db_, "PRAGMA cache_size=-2048", nullptr, nullptr, nullptr);  // 2 MB
    sqlite3_busy_timeout(db_, 5000);  // Wait up to 5 s for concurrent writer
    // Внешние ключи включаются на соединение, а не на базу: без этого
    // ON DELETE CASCADE у search_stations — просто украшение в DDL, и удалённый
    // поиск оставлял бы свои станции в базе навечно.
    sqlite3_exec(db_, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);

    migrateSchema();
    open_ = true;

    // Log station count after open
    int stationCount = 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM stations", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            stationCount = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    int deadCount = 0;
    if (sqlite3_prepare_v2(db_, "SELECT COUNT(*) FROM stations WHERE dead=1", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            deadCount = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    LOG_INFO("[STREAM-CACHE] opened {}: {} stations ({} dead, {} alive)",
             dbPath_, stationCount, deadCount, stationCount - deadCount);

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

    if (version < 1) {
        // Run v1 schema
        char *err = nullptr;
        if (sqlite3_exec(db_, kSchemaV1, nullptr, nullptr, &err) != SQLITE_OK) {
            qWarning() << "StreamCache: schema migration failed:" << err;
            sqlite3_free(err);
        }
    }

    if (version < 2) {
        char *err = nullptr;
        if (sqlite3_exec(db_, kSchemaV2, nullptr, nullptr, &err) != SQLITE_OK) {
            qWarning() << "StreamCache: v2 schema migration failed:" << err;
            sqlite3_free(err);
        }
        // Одна строка с текущей версией: каталог читают по MAX(version), а
        // хранить историю переходов в самой базе незачем — её история в коде.
        if (sqlite3_exec(db_,
                "DELETE FROM schema_version;"
                "INSERT INTO schema_version (version) VALUES (2);",
                nullptr, nullptr, &err) != SQLITE_OK) {
            qWarning() << "StreamCache: schema version bump failed:" << err;
            sqlite3_free(err);
        }
    }

    // v3 — поля те же, только индексы да чистка меток.  На наполненной базе их
    // сборка стоит секунды, а open() вызывается из MainWindow на GUI-потоке,
    // поэтому такая база получает их из фоновой задачи (upgradeSchema()).
    // Откладывается скорость, не правильность: до сборки чтение работает ровно
    // как работало до v3.
    if (version < 3) {
        if (moreRowsThan(db_, kInlineSchemaUpgradeRows))
            schemaUpgradePending_ = true;
        else
            runSchemaV3(db_);
    }

    // Data fix, not a schema change: «radioparadise» used to be a source of its
    // own although it is just another host inside the same M3U clone, and no
    // filter ever keyed on it.  Idempotent — after the first run the WHERE
    // matches nothing and idx_stations_source makes that a cheap seek.
    char *err = nullptr;
    if (sqlite3_exec(db_,
            "UPDATE stations SET source = 'junguler' WHERE source = 'radioparadise'",
            nullptr, nullptr, &err) != SQLITE_OK) {
        qWarning() << "StreamCache: source consolidation failed:" << err;
        sqlite3_free(err);
    }

    // Re-keying, not a schema change either: the HEAD hash used to be one value
    // for the one catalog there was, and now every repository in kM3uSources
    // has its own m3u_head_hash_<name>.  The old row has to become junguler's —
    // without this the first run after the upgrade finds no hash, decides the
    // catalog was never parsed and walks 1.2M playlist lines again.  The NOT
    // EXISTS keeps this idempotent: once the new key exists the old row (if it
    // survived) must not overwrite it.
    if (sqlite3_exec(db_,
            "UPDATE source_meta SET key = 'm3u_head_hash_junguler'"
            " WHERE key = 'm3u_head_hash'"
            "   AND NOT EXISTS (SELECT 1 FROM source_meta"
            "                   WHERE key = 'm3u_head_hash_junguler')",
            nullptr, nullptr, &err) != SQLITE_OK) {
        qWarning() << "StreamCache: head-hash re-key failed:" << err;
        sqlite3_free(err);
    }
    if (sqlite3_exec(db_, "DELETE FROM source_meta WHERE key = 'm3u_head_hash'",
                     nullptr, nullptr, &err) != SQLITE_OK) {
        qWarning() << "StreamCache: stale head-hash key removal failed:" << err;
        sqlite3_free(err);
    }
}

bool StreamCache::upgradeSchema(const QString &dbPath)
{
    // Своё соединение: этот вызов живёт на QThreadPool, а db_ принадлежит
    // GUI-потоку.  WAL пускает читающего рядом со строящим индекс, поэтому
    // вкладки продолжают выбирать станции всё время сборки.
    sqlite3 *db = openWorkerDb(dbPath);
    if (!db) {
        qWarning() << "StreamCache: cannot open" << dbPath << "for the v3 upgrade";
        return false;
    }

    int version = 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
            "SELECT version FROM schema_version ORDER BY version DESC LIMIT 1",
            -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW)
            version = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }
    if (version >= 3) {
        // Кто-то уже построил (или open() построил сам, если база под порогом).
        sqlite3_close(db);
        return true;
    }

    const bool ok = runSchemaV3(db);
    sqlite3_close(db);
    qInfo() << "StreamCache: v3 indexes" << (ok ? "built" : "FAILED") << "for" << dbPath;
    return ok;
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
    //
    // Станция из нескольких M3U-каталогов приходит сюда несколько раз: один
    // и тот же URL клонируется в разные репозитории, а stationuuid считается
    // из URL — значит ветка DO UPDATE и есть то слияние, которое не теряет
    // поле, принесённое одним источником и пустое у другого.  «Пусто» для
    // codec — и «?», для bitrate — 0: их печатают оба парсера, когда репозиторий
    // ничего не сказал.  source не заменяется, а дополняется: ?23 — это
    // «%<источник>%», и совпадение означает «этот источник уже записан»,
    // иначе каждая повторная scan-прогон дописывал бы тег заново.  Совпадение
    // по подстроке, поэтому имена реестра не должны быть подстроками друг
    // друга (kM3uSources).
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
            changeuuid  = CASE WHEN excluded.changeuuid  = '' THEN stations.changeuuid  ELSE excluded.changeuuid END,
            name        = CASE WHEN excluded.name        = '' THEN stations.name        ELSE excluded.name END,
            url         = excluded.url,
            url_resolved = excluded.url_resolved,
            homepage    = CASE WHEN excluded.homepage    = '' THEN stations.homepage    ELSE excluded.homepage END,
            favicon     = CASE WHEN excluded.favicon     = '' THEN stations.favicon     ELSE excluded.favicon END,
            -- Список жанров дополняется, а не заменяется, но и не растёт на
            -- каждом прогоне: станции одного URL дают свои теги разные каталоги
            -- («rock» из одного, «indie» из другого), и повторный прогон приносит
            -- тот же набор заново.  Проверка — «весь excluded.tags уже стоит в
            -- строке целой цепочкой элементов» (запятые по краям не дают «rock»
            -- совпасть с «petrock»); иначе вторая scan-прогон удваивала список.
            -- Набор, который вошёл в строку лишь частично, дописывается целиком:
            -- потерять «classic» ради чистоты списка хуже, чем повторный «rock»
            -- (recountFacets считает жанр по одному разу на станцию).
            tags        = CASE WHEN excluded.tags = '' THEN stations.tags
                               WHEN stations.tags = '' THEN excluded.tags
                               WHEN instr(',' || stations.tags || ',',
                                          ',' || excluded.tags || ',') > 0
                                   THEN stations.tags
                               ELSE stations.tags || ',' || excluded.tags END,
            countrycode = CASE WHEN excluded.countrycode = '' THEN stations.countrycode ELSE excluded.countrycode END,
            language    = CASE WHEN excluded.language    = '' THEN stations.language    ELSE excluded.language END,
            codec       = CASE WHEN excluded.codec = '' OR excluded.codec = '?' THEN stations.codec ELSE excluded.codec END,
            bitrate     = CASE WHEN excluded.bitrate = 0 THEN stations.bitrate ELSE excluded.bitrate END,
            hls         = excluded.hls,
            clickcount  = excluded.clickcount,
            clicktrend  = excluded.clicktrend,
            votes       = excluded.votes,
            source      = CASE WHEN excluded.source = '' THEN stations.source
                               WHEN stations.source LIKE ?23 THEN stations.source
                               WHEN stations.source = '' THEN excluded.source
                               ELSE stations.source || ',' || excluded.source END,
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
        // ?23 — «%<источник>%» для проверки «источник уже в списке» (см. SQL).
        const QByteArray sourcePattern =
            QByteArrayLiteral("%") + toUtf8(s.source) + QByteArrayLiteral("%");
        sqlite3_bind_text(stmt, 23, sourcePattern.constData(), -1, SQLITE_TRANSIENT);
        // '' означает «никогда не проверяли».  Подставлять сюда current time
        // нельзя: выборка валидатора (StreamCache::stationsNeedingCheck) берёт
        // станцию по возрасту last_check_time, и свежая метка времени прятала
        // бы весь только что загруженный каталог от первой же проверки.
        // Колонки NOT NULL, поэтому именно '' , а не NULL — constData() у
        // пустого QByteArray указывает на терминирующий ноль, а не на nullptr.
        const QByteArray checkTime = toUtf8(sqlUtcToString(s.lastCheckTime));
        const QByteArray okTime    = toUtf8(sqlUtcToString(s.lastOkTime));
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
    LOG_INFO("[STREAM-CACHE] upsertStations: {} stations", stations.size());
    upsertStations(db_, stations);
    emit cacheUpdated();
}

void StreamCache::replaceFacets(const QString &kind, const QVector<CachedFacet> &facets)
{
    LOG_INFO("[STREAM-CACHE] replaceFacets ({}): {} facets", kind, facets.size());
    replaceFacets(db_, kind, facets);
    emit cacheUpdated();
}

void StreamCache::setMeta(const QString &key, const QString &value)
{
    LOG_INFO("[STREAM-CACHE] setMeta: {} = {}", key, value);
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
    return facets(db_, kind);
}

QVector<CachedFacet> StreamCache::facets(sqlite3 *db, const QString &kind)
{
    QVector<CachedFacet> out;
    if (!db) return out;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db,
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
                                            int limit, int offset) const
{
    return stations(db_, kind, value, limit, offset);
}

QVector<CachedStation> StreamCache::stations(sqlite3 *db, const QString &kind,
                                            const QString &value, int limit, int offset)
{
    QVector<CachedStation> out;
    if (!db) return out;

    // Build query based on kind
    QString sql = QStringLiteral("SELECT * FROM stations WHERE dead = 0");
    QVector<QString> binds;

    appendFacetPredicate(sql, binds, kind, value);

    // Порядок всегда один — по убывающему clickcount: он совпадает с порядком
    // ключей idx_alive_country / _lang / _genre, поэтому LIMIT обрывает обход,
    // а не ждёт, пока отсортировано всё.  Прежний «случайный» порядок по
    // stationuuid обрезке не поддаётся: без фасета снимок в 5000 станций стоит
    // 78 мс окном OFFSET против 500 мс таким порядком, а стоит добавить индекс
    // на (dead, stationuuid) — и план скатывается к обходу всех живых строк за
    // 2.6 с.  Окно вместо порядка держит цену одинаковой при любом фасете;
    // живёт оно в StreamBrowser::loadStationsForFacet().
    sql += QStringLiteral(" ORDER BY clickcount DESC");

    if (limit > 0)
        sql += QStringLiteral(" LIMIT ?");
    if (offset > 0)
        sql += QStringLiteral(" OFFSET ?");

    // Prepare and bind
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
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
    return searchStations(db_, kind, value, query, limit, offset);
}

QVector<CachedStation> StreamCache::searchStations(sqlite3 *db, const QString &kind,
                                                   const QString &value,
                                                   const QString &query,
                                                   int limit, int offset)
{
    QVector<CachedStation> out;
    if (!db || query.isEmpty()) return out;

    // Build query: facet filter + name LIKE
    QString sql = QStringLiteral("SELECT * FROM stations WHERE dead = 0 AND name LIKE ?");
    QVector<QString> binds;
    const QString like = QStringLiteral("%") + query + QStringLiteral("%");
    binds.append(like);

    appendFacetPredicate(sql, binds, kind, value);

    sql += QStringLiteral(" ORDER BY clickcount DESC LIMIT ? OFFSET ?");

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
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

// ── Saved online searches ────────────────────────────────────────────────────

std::optional<int> StreamCache::saveSearch(const QString &query,
                                           const QString &service,
                                           const QVector<CachedStation> &results)
{
    if (!db_ || query.trimmed().isEmpty()) return std::nullopt;

    sqlite3_exec(db_, "BEGIN TRANSACTION", nullptr, nullptr, nullptr);

    // Текст запроса и есть ключ: тот же текст обновляет снимок, а не заводит
    // в дереве второй узел с тем же названием.
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, R"(
            INSERT INTO searches (query, service) VALUES (?1, ?2)
            ON CONFLICT(query) DO UPDATE SET
                service = excluded.service,
                updated_at = datetime('now'))",
            -1, &stmt, nullptr) != SQLITE_OK) {
        sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
        return std::nullopt;
    }
    sqlite3_bind_text(stmt, 1, toUtf8(query).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, toUtf8(service).constData(), -1, SQLITE_TRANSIENT);
    const bool upserted = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);

    int id = 0;
    if (upserted && sqlite3_prepare_v2(
            db_, "SELECT id FROM searches WHERE query = ?", -1, &stmt, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(stmt, 1, toUtf8(query).constData(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(stmt) == SQLITE_ROW)
            id = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }

    bool ok = upserted && id > 0;
    if (ok) {
        // Снимок заменяется целиком: станцию, которую сервис перестал выдавать,
        // нельзя показывать как результат вчерашнего поиска.
        if (sqlite3_prepare_v2(
                db_, "DELETE FROM search_stations WHERE search_id = ?",
                -1, &stmt, nullptr) == SQLITE_OK) {
            sqlite3_bind_int(stmt, 1, id);
            ok = (sqlite3_step(stmt) == SQLITE_DONE);
            sqlite3_finalize(stmt);
        } else {
            ok = false;
        }
    }

    if (ok && !results.isEmpty()) {
        // OR IGNORE по UNIQUE(search_id, url): один и тот же поток, выданный
        // двумя сервисами (или дважды в одном ответе), — одна строка.
        if (sqlite3_prepare_v2(db_, R"(
                INSERT OR IGNORE INTO search_stations
                    (search_id, stationuuid, name, url, url_resolved,
                     homepage, favicon, tags, countrycode, language,
                     codec, bitrate, hls, clickcount, source)
                VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10,
                        ?11, ?12, ?13, ?14, ?15))",
                -1, &stmt, nullptr) == SQLITE_OK) {
            for (const CachedStation &s : results) {
                sqlite3_bind_int(stmt, 1, id);
                sqlite3_bind_text(stmt, 2, toUtf8(s.stationuuid).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 3, toUtf8(s.name).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 4, toUtf8(s.url).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 5, toUtf8(s.urlResolved).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 6, toUtf8(s.homepage).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 7, toUtf8(s.favicon).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 8, toUtf8(s.tags).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 9, toUtf8(s.countrycode).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 10, toUtf8(s.language).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(stmt, 11, toUtf8(s.codec).constData(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int(stmt, 12, s.bitrate);
                sqlite3_bind_int(stmt, 13, s.hls ? 1 : 0);
                sqlite3_bind_int(stmt, 14, s.clickcount);
                sqlite3_bind_text(stmt, 15, toUtf8(s.source).constData(), -1, SQLITE_TRANSIENT);
                if (sqlite3_step(stmt) != SQLITE_DONE)
                    qWarning() << "StreamCache: search result skipped:" << s.url;
                sqlite3_reset(stmt);
                sqlite3_clear_bindings(stmt);
            }
        } else {
            ok = false;
        }
        sqlite3_finalize(stmt);
    }

    sqlite3_exec(db_, ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
    if (ok)
        emit cacheUpdated();
    return ok ? std::optional{id} : std::nullopt;
}

bool StreamCache::deleteSearch(int searchId)
{
    if (!db_ || searchId <= 0) return false;

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM searches WHERE id = ?",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_int(stmt, 1, searchId);
    const bool done = (sqlite3_step(stmt) == SQLITE_DONE);
    sqlite3_finalize(stmt);
    if (!done)
        return false;

    // Станции уходят каскадом (ON DELETE CASCADE), а он действует только при
    // включённых внешних ключах — см. PRAGMA foreign_keys в open().
    const bool removed = sqlite3_changes(db_) > 0;
    if (removed)
        emit cacheUpdated();
    return removed;
}

int StreamCache::searchIdFor(const QString &query) const
{
    if (!db_ || query.isEmpty()) return 0;
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT id FROM searches WHERE query = ?",
                           -1, &stmt, nullptr) != SQLITE_OK)
        return 0;
    sqlite3_bind_text(stmt, 1, toUtf8(query).constData(), -1, SQLITE_TRANSIENT);
    const int id = (sqlite3_step(stmt) == SQLITE_ROW) ? sqlite3_column_int(stmt, 0) : 0;
    sqlite3_finalize(stmt);
    return id;
}

QVector<SavedSearch> StreamCache::listSearches() const
{
    return listSearches(db_);
}

QVector<SavedSearch> StreamCache::listSearches(sqlite3 *db)
{
    QVector<SavedSearch> out;
    if (!db) return out;

    // LEFT JOIN: поиск без результатов — узел дерева, который надо показать,
    // а не строка, которую надо спрятать (пользователь ведь его создавал).
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, R"(
            SELECT s.id, s.query, s.service, s.updated_at,
                   (SELECT count(*) FROM search_stations ss
                     WHERE ss.search_id = s.id)
              FROM searches s
             ORDER BY s.updated_at DESC, s.id DESC)",
            -1, &stmt, nullptr) != SQLITE_OK)
        return out;

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        auto txt = [&](int c) -> QString {
            const auto *p = sqlite3_column_text(stmt, c);
            return p ? QString::fromUtf8(reinterpret_cast<const char *>(p)) : QString();
        };
        SavedSearch s;
        s.id = sqlite3_column_int(stmt, 0);
        s.query = txt(1);
        s.service = txt(2);
        s.updatedAt = sqlUtcToDateTime(txt(3));
        s.stationCount = sqlite3_column_int(stmt, 4);
        out.append(s);
    }
    sqlite3_finalize(stmt);
    return out;
}

QVector<CachedStation> StreamCache::searchResults(int searchId) const
{
    return searchResults(db_, searchId);
}

QVector<CachedStation> StreamCache::searchResults(sqlite3 *db, int searchId)
{
    QVector<CachedStation> out;
    if (!db || searchId <= 0) return out;

    // Колонки перечислены в том же порядке, что у stations: readStationsRaw
    // читает по позиции.  В сохранённом поиске нет ни истории проверок, ни
    // голосов — те поля, чего в снимке не было, заполняются пустотой, а не
    // выдуманным значением.
    const QString sql = QStringLiteral(
        "SELECT stationuuid, '' AS changeuuid, name, url, url_resolved,"
        " homepage, favicon, tags, countrycode, language, codec, bitrate, hls,"
        " 0 AS lastcheckok, clickcount, 0 AS clicktrend, 0 AS votes, source,"
        " '' AS last_check_time, '' AS last_ok_time,"
        " 0 AS consecutive_failures, 0 AS dead"
        " FROM search_stations WHERE search_id = ?1 ORDER BY clickcount DESC");

    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK)
        return out;
    sqlite3_bind_int(stmt, 1, searchId);
    out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);
    return out;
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

    if (sqlite3_prepare_v2(db_, toUtf8(sql).constData(), -1, &stmt, nullptr) != SQLITE_OK) {
        LOG_ERROR("[STREAM-CACHE] stationsNeedingCheck: SQL prepare failed");
        return out;
    }

    const QString ago = QStringLiteral("-") + QString::number(minAgeSec) + QStringLiteral(" seconds");
    sqlite3_bind_text(stmt, 1, toUtf8(ago).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, maxCount);

    out = readStationsRaw(stmt);
    sqlite3_finalize(stmt);

    LOG_INFO("[STREAM-CACHE] stationsNeedingCheck: {} stations need checking (limit {})",
             out.size(), maxCount);
    return out;
}

// ── Cache maintenance ───────────────────────────────────────────────────────

void StreamCache::updateCheckResult(const QString &uuid, bool ok)
{
    if (!db_) {
        LOG_WARN("[STREAM-CACHE] updateCheckResult({}, {}): database not open",
                 uuid, ok);
        return;
    }

    LOG_INFO("[STREAM-CACHE] updateCheckResult: {} \u2192 {}", uuid, ok ? "alive" : "dead");

    // Время считает сама база.  datetime('now') — та же форма строки, с которой
    // это поле сравнивает stationsNeedingCheck; метка вида «…T…Z», которую
    // раньше приносил Qt, лексически оказывалась свежее любого «now» тех же
    // суток, и проверенная станция не попадала в следующую выборку до полуночи.
    sqlite3_stmt *stmt = nullptr;

    if (ok) {
        if (sqlite3_prepare_v2(db_,
                "UPDATE stations SET lastcheckok = 1, last_check_time = datetime('now'), "
                "last_ok_time = datetime('now'), consecutive_failures = 0 WHERE stationuuid = ?",
                -1, &stmt, nullptr) != SQLITE_OK) return;
    } else {
        if (sqlite3_prepare_v2(db_,
                "UPDATE stations SET lastcheckok = 0, last_check_time = datetime('now'), "
                "consecutive_failures = consecutive_failures + 1 WHERE stationuuid = ?",
                -1, &stmt, nullptr) != SQLITE_OK) return;
    }

    sqlite3_bind_text(stmt, 1, toUtf8(uuid).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void StreamCache::touchChecked(const QString &uuid)
{
    if (!db_) return;

    // Только отметка времени: lastcheckok и consecutive_failures остаются
    // как были — вердикта на этот ответ не было.
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
            "UPDATE stations SET last_check_time = datetime('now') WHERE stationuuid = ?",
            -1, &stmt, nullptr) != SQLITE_OK) return;

    sqlite3_bind_text(stmt, 1, toUtf8(uuid).constData(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}

void StreamCache::markDead(const QString &uuid)
{
    if (!db_) {
        LOG_WARN("[STREAM-CACHE] markDead({}): database not open", uuid);
        return;
    }

    LOG_INFO("[STREAM-CACHE] markDead: {}", uuid);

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
    if (!db_) {
        LOG_WARN("[STREAM-CACHE] purgeDead: database not open");
        return 0;
    }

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

    if (removed > 0)
        LOG_INFO("[STREAM-CACHE] purgeDead: removed {} dead stations (older than {} days)",
                 removed, days);
    return removed;
}

CacheStats StreamCache::stats() const
{
    return stats(db_);
}

CacheStats StreamCache::stats(sqlite3 *db)
{
    CacheStats st = {};
    if (!db) return st;

    sqlite3_stmt *stmt = nullptr;

    // Total
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stations", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) st.totalStations = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }

    // Dead
    if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stations WHERE dead = 1", -1, &stmt, nullptr) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) st.deadStations = sqlite3_column_int(stmt, 0);
        sqlite3_finalize(stmt);
    }

    // No per-source counters: a station that several catalogs know carries a
    // list in `source`, so counting rows by equality on that column has no
    // meaning — and nothing displayed the numbers anyway.

    // Facet counts
    struct { int *ptr; const char *k; } kinds[] = {
        { &st.facetCount[0], "genre" },
        { &st.facetCount[1], "country" },
        { &st.facetCount[2], "language" },
    };
    for (const auto &k : kinds) {
        const QString sql = QStringLiteral("SELECT COUNT(*) FROM facets WHERE kind = ?");
        if (sqlite3_prepare_v2(db, toUtf8(sql).constData(), -1, &stmt, nullptr) == SQLITE_OK) {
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
    if (!db_) {
        LOG_WARN("[STREAM-CACHE] walCheckpoint: database not open");
        return;
    }
    LOG_INFO("[STREAM-CACHE] WAL checkpoint");
    sqlite3_exec(db_, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);
}

void StreamCache::walCheckpoint(sqlite3 *db)
{
    if (!db) return;
    LOG_INFO("[STREAM-CACHE] WAL checkpoint (worker)");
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
            // One station, one vote per genre: the merge in upsertStations
            // concatenates the tag lists of every catalog that knows the URL,
            // so "rock" can be written twice by two clones.  Counting both
            // would make the tree promise more stations than the list shows.
            QSet<QString> counted;
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto *val = sqlite3_column_text(stmt, 0);
                if (val) {
                    const QString tags = QString::fromUtf8(
                        reinterpret_cast<const char*>(val));
                    const auto parts = tags.split(QStringLiteral(","),
                                                  Qt::SkipEmptyParts);
                    counted.clear();
                    for (const auto &tag : parts) {
                        const QString t = tag.trimmed();
                        if (t.isEmpty() || counted.contains(t))
                            continue;
                        counted.insert(t);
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
    LOG_INFO("[STREAM-CACHE] recountFacets...");
    // Delegate to the static optimised version on the main-thread handle.
    // For large databases consider calling the static version on a
    // worker connection to avoid blocking the GUI.
    recountFacets(db_);
    LOG_INFO("[STREAM-CACHE] recountFacets done");
}

void StreamCache::clearAll()
{
    if (!db_) {
        LOG_WARN("[STREAM-CACHE] clearAll: database not open");
        return;
    }

    LOG_INFO("[STREAM-CACHE] clearAll: clearing entire database in background...");

    // Schedule background DDL + VACUUM so the GUI never blocks.
    const QString path = dbPath_;
    QtConcurrent::run([path]() {
        sqlite3 *db = openWorkerDb(path);
        if (!db) return;
        StreamCache::clearAll(db);
        sqlite3_close(db);
    }).then(this, [this, path]() {
        LOG_INFO("[STREAM-CACHE] clearAll: database cleared and vacuumed ({})", path);
        emit cacheUpdated();
    });
}

void StreamCache::clearAll(sqlite3 *db)
{
    if (!db) return;

    LOG_INFO("[STREAM-CACHE] clearAll (worker): dropping all tables...");

    // DROP TABLE is orders of magnitude faster than DELETE for large tables
    // (DDL vs DML — no per-row MVCC, no index maintenance).
    // Сохранённые поиски — тоже кэш: «очистить базу» значит остаться без них,
    // иначе в дереве висели бы запросы, ссылающиеся на удалённые строки.
    // Дочерняя таблица первой — при включённых внешних ключях родителю с
    // потомками DROP пришлось бы делать каскадный DELETE.
    sqlite3_exec(db, "DROP TABLE IF EXISTS search_stations", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS searches", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS stations", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS facets", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS source_meta", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DROP TABLE IF EXISTS schema_version", nullptr, nullptr, nullptr);

    // Recreate schema
    sqlite3_exec(db, kSchemaV1, nullptr, nullptr, nullptr);
    sqlite3_exec(db, kSchemaV2, nullptr, nullptr, nullptr);
    sqlite3_exec(db, "DELETE FROM schema_version;"
                     "INSERT INTO schema_version (version) VALUES (2);",
                 nullptr, nullptr, nullptr);

    // Flush WAL
    sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);

    // VACUUM to reclaim disk space from dropped tables / freelist bloat.
    // SQLite never shrinks the file on DROP; for a multi-GB database that
    // has been cleared many times, this can save gigabytes of disk.
    sqlite3_exec(db, "VACUUM", nullptr, nullptr, nullptr);
}

// ── Internal helper ─────────────────────────────────────────────────────────

QVector<CachedStation> StreamCache::readStationsRaw(sqlite3_stmt *stmt)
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
        s.lastCheckTime  = sqlUtcToDateTime(txt(col++));
        s.lastOkTime     = sqlUtcToDateTime(txt(col++));
        s.consecutiveFailures = sqlite3_column_int(stmt, col++);
        s.dead           = sqlite3_column_int(stmt, col++) != 0;
        out.append(s);
    }
    return out;
}
