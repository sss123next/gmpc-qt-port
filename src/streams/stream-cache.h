#pragma once

/**
 * @file stream-cache.h
 * @brief Persistent SQLite cache for station metadata.
 *
 * Stores stations, facets (genres/countries/languages), and source-level
 * metadata (last sync time, git commit, etc.). Thread-safe via separate
 * QSqlDatabase connections per thread.
 */

#include <QObject>
#include <QString>
#include <QVector>
#include <QDateTime>
#include <optional>
#include <sqlite3.h>

// ── Data structures ──────────────────────────────────────────────────────────

/// One cached station entry.
struct CachedStation {
    QString stationuuid;      ///< radio-browser UUID (primary key)
    QString changeuuid;       ///< changes on edit — do NOT use as identifier
    QString name;
    QString url;              ///< original catalogue URL
    QString urlResolved;      ///< resolved stream URL (post-redirect)
    QString homepage;
    QString favicon;
    QString tags;             ///< CSV string (radio-browser format)
    QString countrycode;
    QString language;
    QString codec;
    int bitrate = 0;
    bool hls = false;
    bool lastcheckok = false;
    int clickcount = 0;
    int clicktrend = 0;
    int votes = 0;
    QString source;           ///< "radio-browser" / "junguler"

    // Cache-internal fields
    QDateTime lastCheckTime;
    QDateTime lastOkTime;
    int consecutiveFailures = 0;
    bool dead = false;
};

/// One node in the tree facet (genre, country, language).
struct CachedFacet {
    QString kind;            ///< "genre" / "country" / "language"
    QString value;           ///< e.g. "rock", "DE", "english"
    int stationCount = 0;
};

/// A saved online search and what it costs the tree to show it.
struct SavedSearch {
    int id = 0;
    QString query;
    QString service;         ///< "all" | one service name
    QDateTime updatedAt;
    int stationCount = 0;
};

/// Persistent cache statistics.
struct CacheStats {
    int totalStations = 0;
    int deadStations = 0;
    int facetCount[3] = {};        ///< genres, countries, languages
};

// ── StreamCache ───────────────────────────────────────────────────────────────

class StreamCache : public QObject {
    Q_OBJECT
public:
    /** @brief Construct but do not open. Call open() before any other method. */
    explicit StreamCache(QObject *parent = nullptr);
    ~StreamCache() override;

    /** @brief Open or create the database.
     *  @param dbPath  Absolute path to the SQLite file. If empty, uses default
     *                 path under QStandardPaths::CacheLocation/streams/streams.db.
     *  @returns true on success. */
    bool open(const QString &dbPath = {});
    /// Close and flush.
    void close();
    /// True after a successful open().
    bool isOpen() const { return open_; }
    /// The database file path (empty if not opened).
    QString dbPath() const { return dbPath_; }

    /** @brief True when the composite indexes of schema v3 are not built yet.
     *
     *  open() skips them on a database large enough for the build to show up
     *  as a freeze — 4.9 s per 1.3 M rows measured, and open() runs on the GUI
     *  thread from MainWindow.  The owner is expected to run upgradeSchema() on
     *  a worker thread; until it finishes, reads work exactly as they did
     *  before v3, so waiting costs speed and nothing else. */
    bool schemaUpgradePending() const { return schemaUpgradePending_; }

    /** @brief Builds the v3 indexes off the GUI thread (see schemaUpgradePending()).
     *
     *  Opens and closes @p dbPath on its own connection, so it never touches
     *  the handle another thread owns; WAL lets readers keep going while the
     *  indexes are written.  Idempotent, and a no-op once the database reports
     *  version 3. */
    static bool upgradeSchema(const QString &dbPath);

    // -- Batch writes (transactional) ----------------------------------------
    /// Upsert a batch of stations in a single transaction.
    void upsertStations(const QVector<CachedStation> &stations);
    /// Replace all facets of one kind (genre, country, language).
    void replaceFacets(const QString &kind, const QVector<CachedFacet> &facets);
    /// Store a key-value pair in source_meta (e.g. last_sync, junguler_commit).
    void setMeta(const QString &key, const QString &value);

    // -- Static write helpers (thread-safe, usable from any thread) ---------
    /** @brief Upsert stations on an externally-owned sqlite3 connection.
     *  The caller must open/close the connection; this method starts and
     *  commits its own transaction. */
    static void upsertStations(sqlite3 *db, const QVector<CachedStation> &stations);
    /// Replace facets of one kind on an externally-owned connection.
    static void replaceFacets(sqlite3 *db, const QString &kind,
                              const QVector<CachedFacet> &facets);
    /// Set a source_meta key on an externally-owned connection.
    static void setMeta(sqlite3 *db, const QString &key, const QString &value);

    // -- Static read helpers (usable from any thread) -----------------------
    /** @brief Читалки на externally-owned соединении — те же выборки, что
     *         экземплярные версии, и обязательно одной с ними формой SQL.
     *
     *  Экземплярные версии ходят в StreamCache::db_, а он открыт в GUI-потоке.
     *  SQLite собран с THREADSAFE=1 (проверено: sqlite3_threadsafe() == 1,
     *  sqlite 3.53.3), так что второй поток данные не испортит — но заплатит за
     *  тот же замок, то есть GUI встанет ровно тем ожиданием, от которого его и
     *  спасают.  Поэтому фоновый читатель открывает своё соединение: вместе с
     *  прагмами это 0.24 мс на файл в 808 МБ, тогда как сам запрос стоит
     *  18–314 мс (см. StreamBrowser::readStationsAsync).  WAL пускает читателя
     *  рядом с писателем.
     *
     *  @p db принадлежит вызывающему потоку — он его и закрывает. */
    static QVector<CachedFacet> facets(sqlite3 *db, const QString &kind);
    static QVector<SavedSearch> listSearches(sqlite3 *db);
    static QVector<CachedStation> stations(sqlite3 *db, const QString &kind,
                                          const QString &value,
                                          int limit = 0, int offset = 0);
    static QVector<CachedStation> searchStations(sqlite3 *db, const QString &kind,
                                                const QString &value,
                                                const QString &query,
                                                int limit, int offset);
    static QVector<CachedStation> searchResults(sqlite3 *db, int searchId);

    /// Retrieve a metadata value.
    QString meta(const QString &key, const QString &defaultValue = {}) const;

    // -- Reads --------------------------------------------------------------
    /// All facet values for a given kind (for populating tree roots).
    QVector<CachedFacet> facets(const QString &kind) const;

    /** @brief Stations matching a facet tag, with pagination.
     *  If tag is empty, returns non-dead stations.
     *  @param kind   "genre" matches tags field, "country" matches countrycode, etc.
     *  @param limit  Max rows (0 = no limit).
     *  @param offset Skip N rows.  A representative sample of a facet larger
     *                than the limit is a random offset, not a random order:
     *                only the ordered walk can stop at the limit, so ordering
     *                by a second key cost a full scan (see
     *                StreamBrowser::loadStationsForFacet). */
    QVector<CachedStation> stations(const QString &kind, const QString &value,
                                    int limit = 0, int offset = 0) const;

    /// Search stations by name substring (LIKE %query%).
    QVector<CachedStation> searchStations(const QString &query,
                                          int limit = 50, int offset = 0) const;

    /** @brief Search stations within a facet by name substring.
     *  Combines facet filter (country/language/genre) with name LIKE query.
     *  Returns at most @p limit results, across ALL stations in the facet,
     *  not just the pre-loaded subset. */
    QVector<CachedStation> searchStations(const QString &kind,
                                          const QString &value,
                                          const QString &query,
                                          int limit = 50,
                                          int offset = 0) const;

    /// Single station by UUID.
    std::optional<CachedStation> station(const QString &uuid) const;

    // -- Saved online searches ----------------------------------------------
    /** @brief Stores a search and its results, replacing what the same query
     *         held before.
     *
     *  A search is a snapshot, not a merge: repeating a query rewrites its
     *  rows, so a result that the service dropped stops showing up.  Rows are
     *  deduplicated by URL by the UNIQUE(search_id, url) constraint — the same
     *  stream listed by two services is one row.
     *  @returns the id of the stored search, or nullopt if nothing was written. */
    std::optional<int> saveSearch(const QString &query, const QString &service,
                                  const QVector<CachedStation> &results);
    /// Deletes a search; its results go with it (ON DELETE CASCADE).
    bool deleteSearch(int searchId);
    /// All saved searches, newest update first.
    QVector<SavedSearch> listSearches() const;
    /// Stations of one saved search, best known first.
    QVector<CachedStation> searchResults(int searchId) const;
    /// Id of the stored search with this exact query, 0 when there is none.
    int searchIdFor(const QString &query) const;

    /// Stations that need checking (lastCheckTime older than minAgeSec).
    QVector<CachedStation> stationsNeedingCheck(int minAgeSec,
                                                int maxCount) const;

    /// Mark a station's check result.
    void updateCheckResult(const QString &uuid, bool ok);
    /** @brief Record that a station was probed without reaching a verdict.
     *
     *  Bumps last_check_time only: lastcheckok and consecutive_failures keep
     *  their previous value, because the response was neither an HTTP success
     *  nor an HTTP failure (a bare ICY stream, for instance, answers with
     *  something that does not parse as HTTP at all). */
    void touchChecked(const QString &uuid);
    /// Mark a station as dead (consecutive_failures >= threshold).
    void markDead(const QString &uuid);
    /// Permanently remove stations dead longer than `days`.
    int purgeDead(int days = 30);

    /// Get aggregate stats.
    CacheStats stats() const;

    /// Quick check: is there at least one cached station?
    bool hasData() const;

    /// Force a WAL checkpoint (call after large batch writes to trim WAL).
    void walCheckpoint();

    /** @brief Delete all stations, facets, and metadata from the cache.
     *  The database file and schema remain intact.  Call reopen() to
     *  start fresh without closing/reopening the connection. */
    void clearAll();

    /** @brief Static overload for background-thread use.
     *  Drops + recreates schema, checkpoints and VACUUMs the database.
     *  @p db must be a dedicated worker connection (not shared with any
     *  other thread).  The caller owns the open/close lifecycle. */
    static void clearAll(sqlite3 *db);

    /** @brief Static overload for background-thread use.
     *  Forces a WAL checkpoint on an arbitrary connection. */
    static void walCheckpoint(sqlite3 *db);

    /** @brief Static overload for background-thread use.
     *
     *  Recalculates facet stationcounts using GROUP BY (country, language)
     *  and a single-pass hash map (genre) — 3 full scans instead of
     *  one-per-facet.  Much faster than the instance method for large
     *  databases.
     *
     *  @p progressFn  Optional callback(current_step, total_steps=3) called
     *                 before each kind's scan.  Must be thread-safe. */
    static void recountFacets(sqlite3 *db);

    /** @brief Static overload for background-thread use. */
    static CacheStats stats(sqlite3 *db);

    /** @brief Recalculate facet stationcount from actual station data.
     *
     *  After M3U scan or API refresh, the stationcount in the facets table
     *  may not reflect reality.  This method queries the stations table for
     *  each existing facet value, removes facets with 0 matching stations,
     *  and updates the count for the rest.
     *
     *  Call once after all station writes complete (e.g. in onRefreshComplete). */
    void recountFacets();

signals:
    /// Emitted after any write transaction completes.
    void cacheUpdated();

private:
    void migrateSchema();
    /// Разбирает текущий шаг @p stmt по позициям колонок stations.  Static:
    /// им пользуются и экземплярные читалки, и статические (см. выше).
    static QVector<CachedStation> readStationsRaw(sqlite3_stmt *stmt);

    bool open_ = false;
    QString dbPath_;
    /// open() нашёл базу старше v3 и оставил сборку индексов фоновой задаче.
    bool schemaUpgradePending_ = false;
    // We use raw sqlite3 directly (as CacheSqlite does) to avoid QSqlDatabase
    // thread-safety issues. For the validator thread, a second connection
    // will be opened on the same file.
    sqlite3 *db_ = nullptr;
};
