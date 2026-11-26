/**
 * @file radio-browser.cpp
 * @brief Radio Browser tab — browse, search, and queue internet radio stations.
 *
 * Three-phase M3U scanning:
 *   1. Aggregate files (fast, sync) — 1M+ stations in ~600 ms
 *   2. Root genre files (fast, sync) — genre metadata in ~16 ms
 *   3. Subdirectory deep scan (background, timer-chunked) — preserves all data
 * Git HEAD hash is stored in SQLite; re-parse skipped when unchanged.
 */

#include "radio-browser.h"
#include "radio-browser-model.h"
#include "radio-browser-station-model.h"
#include "radio-cache.h"
#include "radio-cache-validator.h"
#include "radio-browser-api.h"
#include "local-m3u-catalog.h"
#include "radio-constants.h"
#include "core/mpd-commands.h"

#include <QVBoxLayout>
#include <QDateTime>
#include <QUuid>
#include <QTimer>
#include <QHBoxLayout>
#include <QSplitter>
#include <QTreeView>
#include <QTableView>
#include <QHeaderView>
#include <QLineEdit>
#include <QComboBox>
#include <QPushButton>
#include <QLabel>
#include <QMenu>
#include <QSortFilterProxyModel>
#include <QMessageBox>
#include <QApplication>
#include <QClipboard>
#include <QDirIterator>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QtConcurrent>
#include <QThreadPool>

// ── Helper: open a sqlite3 connection for background-thread writes ──────────
// Each background task opens its own connection to the same database file;
// WAL mode allows concurrent readers + one writer without conflicts.
// Returns null if the database file does not exist or cannot be opened.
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
    sqlite3_busy_timeout(db, 5000);  // Wait up to 5 s for concurrent writer
    return db;
}

// ── Proxy for left-panel tree search ─────────────────────────────────────────

/// Filters tree nodes by facet name.
class RadioTreeFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit RadioTreeFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
        setFilterRole(Qt::DisplayRole);
        setFilterKeyColumn(RadioBrowserModel::kName);
    }
protected:
    bool filterAcceptsRow(int sourceRow,
                          const QModelIndex &sourceParent) const override {
        if (!sourceParent.isValid())
            return true;
        const auto srcModel = sourceModel();
        const auto idx = srcModel->index(sourceRow, RadioBrowserModel::kName, sourceParent);
        if (!idx.isValid()) return false;
        return srcModel->data(idx, Qt::DisplayRole).toString()
               .contains(filterRegularExpression());
    }

    bool lessThan(const QModelIndex &left,
                  const QModelIndex &right) const override {
        // Keep the three root items (Genres, Countries, Languages) in
        // their fixed order regardless of sort column or sort direction.
        // The proxy inverts lessThan for descending sort, so we must
        // compensate: for descending we return row_a > row_b so that
        // the proxy's !inversion keeps the natural order intact.
        if (!left.parent().isValid() && !right.parent().isValid()) {
            if (sortOrder() == Qt::AscendingOrder)
                return left.row() < right.row();
            else
                return left.row() > right.row();
        }

        // Facet children: sort by name (col 0) or station count (col 1).
        if (left.column() == RadioBrowserModel::kStationCount) {
            const int lv = sourceModel()->data(left, Qt::DisplayRole).toInt();
            const int rv = sourceModel()->data(right, Qt::DisplayRole).toInt();
            return lv < rv;
        }
        // Default string comparison for the name column
        return QSortFilterProxyModel::lessThan(left, right);
    }
};

// ── Proxy for right-panel station table search ───────────────────────────────

class RadioStationFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit RadioStationFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
        setFilterKeyColumn(RadioBrowserStationModel::kName);
    }
};

// ── Helper: RawStation → CachedStation ──────────────────────────────────────

CachedStation RadioBrowser::rawToCached(const RawStation &rs)
{
    CachedStation s;
    // Deterministic UUID from URL hash
    const QByteArray urlHash = QCryptographicHash::hash(
        rs.url, QCryptographicHash::Sha1);
    s.stationuuid = QStringLiteral("m3u-")
        + QString::fromLatin1(urlHash.toHex().left(32));
    s.name        = QString::fromUtf8(rs.name);
    s.url         = QString::fromUtf8(rs.url);
    s.urlResolved = s.url;
    s.tags        = QString::fromUtf8(rs.genre);
    s.codec       = QString::fromUtf8(rs.codec);
    s.bitrate     = rs.bitrate;
    s.source      = QString::fromUtf8(rs.source);
    return s;
}

// ── Construction ─────────────────────────────────────────────────────────────

RadioBrowser::RadioBrowser(Connection *conn, MpdCommands *cmds,
                           RadioCache *cache, RadioBrowserApi *api,
                           LocalM3uCatalog *m3u,
                           QWidget *parent)
    : BrowserWidget(parent)
    , conn_(conn)
    , cmds_(cmds)
    , cache_(cache)
    , api_(api)
    , m3u_(m3u)
{
    setupUi();
}

RadioBrowser::~RadioBrowser()
{
}

// ── UI setup ────────────────────────────────────────────────────────────────

void RadioBrowser::setupUi()
{
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // ── Toolbar ────────────────────────────────────────────────────────
    auto *toolbar = new QHBoxLayout;

    searchEdit_ = new QLineEdit(this);
    searchEdit_->setPlaceholderText(tr("Search stations…"));
    searchEdit_->setClearButtonEnabled(true);
    connect(searchEdit_, &QLineEdit::textChanged,
            this, &RadioBrowser::onSearchTextChanged);
    toolbar->addWidget(searchEdit_, 1);

    sourceCombo_ = new QComboBox(this);
    sourceCombo_->addItem(tr("All Sources"));
    sourceCombo_->addItem(QStringLiteral("Radio-Browser"));
    sourceCombo_->addItem(QStringLiteral("Local M3U"));
    sourceFilterValues_.clear();
    sourceFilterValues_ << QString{} << QStringLiteral("radio-browser")
                        << QStringLiteral("junguler");
    connect(sourceCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &RadioBrowser::onSourceFilterChanged);
    toolbar->addWidget(sourceCombo_);

    refreshBtn_ = new QPushButton(tr("↻ Refresh"), this);
    connect(refreshBtn_, &QPushButton::clicked,
            this, &RadioBrowser::onRefreshClicked);
    toolbar->addWidget(refreshBtn_);

    clearBtn_ = new QPushButton(tr("✕ Clear"), this);
    connect(clearBtn_, &QPushButton::clicked,
            this, &RadioBrowser::onClearClicked);
    toolbar->addWidget(clearBtn_);

    validateBtn_ = new QPushButton(tr("✓ Validate"), this);
    connect(validateBtn_, &QPushButton::clicked,
            this, &RadioBrowser::onValidateClicked);
    toolbar->addWidget(validateBtn_);

    mainLayout->addLayout(toolbar);

    // ── Splitter: tree (left) + station table (right) ─────────────────
    splitter_ = new QSplitter(Qt::Horizontal, this);

    treeModel_ = new RadioBrowserModel(cache_, this);
    treeProxy_ = new RadioTreeFilterProxy(this);
    treeProxy_->setSourceModel(treeModel_);

    stationModel_ = new RadioBrowserStationModel(this);
    stationProxy_ = new RadioStationFilterProxy(this);
    stationProxy_->setSourceModel(stationModel_);

    treeView_ = new QTreeView(this);
    treeView_->setModel(treeProxy_);
    treeView_->setAnimated(true);
    treeView_->setIndentation(16);
    treeView_->setExpandsOnDoubleClick(true);
    treeView_->setSortingEnabled(true);
    treeView_->header()->setStretchLastSection(false);
    treeView_->header()->setSectionResizeMode(
        RadioBrowserModel::kName, QHeaderView::Stretch);
    treeView_->header()->setSectionResizeMode(
        RadioBrowserModel::kStationCount, QHeaderView::ResizeToContents);
    // Default sort: alphabetically by name
    treeView_->sortByColumn(RadioBrowserModel::kName, Qt::AscendingOrder);
    connect(treeView_->selectionModel(), &QItemSelectionModel::currentChanged,
            this, &RadioBrowser::onFacetSelected);
    splitter_->addWidget(treeView_);

    stationView_ = new QTableView(this);
    stationView_->setModel(stationProxy_);
    stationView_->setSelectionBehavior(QAbstractItemView::SelectRows);
    stationView_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    stationView_->setAlternatingRowColors(true);
    stationView_->setSortingEnabled(true);
    stationView_->verticalHeader()->hide();
    stationView_->horizontalHeader()->setStretchLastSection(true);
    stationView_->horizontalHeader()->setSectionResizeMode(
        RadioBrowserStationModel::kName, QHeaderView::Stretch);
    stationView_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(stationView_, &QTableView::doubleClicked,
            this, &RadioBrowser::onStationDoubleClicked);
    splitter_->addWidget(stationView_);

    splitter_->setStretchFactor(0, 1);
    splitter_->setStretchFactor(1, 3);
    splitter_->setSizes({250, 600});
    mainLayout->addWidget(splitter_, 1);

    // ── Status label ──────────────────────────────────────────────────
    statusLabel_ = new QLabel(this);
    statusLabel_->setIndent(4);
    mainLayout->addWidget(statusLabel_);

    // ── Validator ─────────────────────────────────────────────────────
    validator_ = new RadioCacheValidator(cache_, this);
    connect(validator_, &RadioCacheValidator::progress,
            this, &RadioBrowser::onValidationProgress);
    connect(validator_, &RadioCacheValidator::finished,
            this, &RadioBrowser::onValidationFinished);
    connect(validator_, &RadioCacheValidator::networkUnavailable,
            this, [this]() {
        statusLabel_->setText(tr("Network unavailable — validation paused"));
        validateBtn_->setText(tr("✓ Retry"));
    });
    connect(validator_, &RadioCacheValidator::warning,
            this, [this](const QString &msg) {
        statusLabel_->setText(msg);
    });

    setEnabled(false);
    updateStatusText();
}

// ── Status text ─────────────────────────────────────────────────────────────

void RadioBrowser::updateStatusText()
{
    if (!cache_ || !cache_->isOpen()) {
        statusLabel_->setText(tr("No cache — connect and refresh"));
        return;
    }
    if (!cache_->hasData()) {
        statusLabel_->setText(tr("No stations — click Refresh to load"));
        return;
    }
    const auto st = cache_->stats();
    statusLabel_->setText(
        tr("%1 stations (%2 dead) | %3 genres, %4 countries, %5 languages")
        .arg(st.totalStations).arg(st.deadStations)
        .arg(st.facetCount[0]).arg(st.facetCount[1]).arg(st.facetCount[2]));
}

// ── BrowserWidget interface ─────────────────────────────────────────────────-

void RadioBrowser::onActivate()
{
    if (!dataLoaded_ && cache_ && cache_->hasData()) {
        treeModel_->refresh();
        dataLoaded_ = true;
    }
    updateStatusText();
}

void RadioBrowser::onDeactivate()
{
}

void RadioBrowser::onConnectionChanged(bool connected)
{
    setEnabled(connected);
    if (connected && !dataLoaded_ && cache_ && cache_->hasData()) {
        treeModel_->refresh();
        dataLoaded_ = true;
    }
}

// ── Station intents ─────────────────────────────────────────────────────────

QVector<BrowserIntent> RadioBrowser::stationIntents() const
{
    QVector<BrowserIntent> intents;
    const auto selRows = uniqueSelectedRows(stationView_);
    for (const auto &idx : selRows) {
        const auto srcIdx = stationProxy_->mapToSource(idx);
        const auto s = stationModel_->stationAt(srcIdx.row());
        BrowserIntent intent;
        intent.kind = BrowserIntent::Kind::Song;
        intent.uri  = s.urlResolved.isEmpty() ? s.url : s.urlResolved;
        intents.append(intent);
    }
    return intents;
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Slots ────────────────────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

void RadioBrowser::onFacetSelected(const QModelIndex &proxyIndex)
{
    if (!proxyIndex.isValid()) return;

    const auto srcIdx = treeProxy_->mapToSource(proxyIndex);
    const auto kind = treeModel_->facetValue(srcIdx);
    if (kind.isEmpty()) return;

    QString facetKind;
    const auto parentIdx = treeModel_->parent(srcIdx);
    const int parentId = parentIdx.isValid()
        ? static_cast<int>(parentIdx.internalId()) : -1;

    switch (parentId) {
    case 0: facetKind = QStringLiteral("genre"); break;
    case 1: facetKind = QStringLiteral("country"); break;
    case 2: facetKind = QStringLiteral("language"); break;
    default: return;
    }

    loadStationsForFacet(facetKind, kind);
}

void RadioBrowser::onStationDoubleClicked(const QModelIndex &index)
{
    if (!index.isValid()) return;
    const auto srcIdx = stationProxy_->mapToSource(index);
    const auto s = stationModel_->stationAt(srcIdx.row());
    if (s.url.isEmpty()) return;

    const QString targetUrl = s.urlResolved.isEmpty() ? s.url : s.urlResolved;
    if (cmds_ && !targetUrl.isEmpty())
        cmds_->activateUri(targetUrl);
}

void RadioBrowser::onSearchTextChanged(const QString &text)
{
    treeProxy_->setFilterFixedString(text);
    stationProxy_->setFilterFixedString(text);
}

void RadioBrowser::onRefreshClicked()
{
    if (refreshing_) return;
    if (!cache_) return;

    // Confirm refresh when the cache already holds data.
    if (cache_->hasData()) {
        const auto btn = QMessageBox::question(
            this, tr("Refresh Radio Database"),
            tr("Refresh will re-fetch all stations and facets from\n"
               "radio-browser.info and re-scan local M3U files.\n\n"
               "Existing data will be replaced. Continue?"),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (btn != QMessageBox::Yes)
            return;
    }

    // Clear stale API queue
    if (api_)
        api_->clearPending();

    refreshing_ = true;
    refreshBtn_->setEnabled(false);
    refreshBtn_->setText(tr("⟳ Loading…"));

    refreshCacheFromAllSources();
}

void RadioBrowser::onClearClicked()
{
    if (!cache_) return;

    const auto btn = QMessageBox::question(
        this, tr("Clear Radio Database"),
        tr("Delete all cached radio stations, facets, and metadata?\n"
           "Data will be re-fetched on the next refresh."),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

    if (btn != QMessageBox::Yes)
        return;

    // Show clearing state before the background thread starts.
    stationModel_->setStations({});
    statusLabel_->setText(tr("Clearing database\u2026"));
    refreshBtn_->setEnabled(false);
    clearBtn_->setEnabled(false);

    // On completion, rebuild the UI from the now-empty cache.
    const auto conn = std::make_shared<QMetaObject::Connection>();
    *conn = connect(cache_, &RadioCache::cacheUpdated, this,
        [this, conn]() {
            disconnect(*conn);

            dataLoaded_ = false;
            treeModel_->refresh();
            updateStatusText();

            refreshBtn_->setEnabled(true);
            clearBtn_->setEnabled(true);

            if (!cache_->hasData())
                statusLabel_->setText(
                    tr("Radio database cleared \u2014 click Refresh to load"));
        });

    // Fire-and-forget: clearAll returns immediately; background DDL +
    // VACUUM runs on a worker thread; cacheUpdated fires on completion.
    cache_->clearAll();
}

void RadioBrowser::onValidateClicked()
{
    if (validator_->isPaused()) {
        validator_->resume();
        validateBtn_->setText(tr("✕ Cancel"));
        return;
    }
    if (validator_->isRunning()) {
        validator_->cancel();
        validateBtn_->setText(tr("✓ Validate"));
        return;
    }

    validateBtn_->setText(tr("✕ Cancel"));
    validator_->start();
}

void RadioBrowser::onValidationProgress(int checked, int total)
{
    statusLabel_->setText(tr("Validating: %1 / %2").arg(checked).arg(total));
}

void RadioBrowser::onValidationFinished()
{
    validateBtn_->setText(tr("✓ Validate"));
    if (cache_) {
        const auto st = cache_->stats();
        statusLabel_->setText(
            tr("Validation done — %1 stations, %2 dead")
            .arg(st.totalStations).arg(st.deadStations));
    } else {
        statusLabel_->setText(tr("Validation done"));
    }
    QTimer::singleShot(8000, this, [this]() { updateStatusText(); });
}

void RadioBrowser::onSourceFilterChanged(int /*index*/)
{
    updateStatusText();
}

// ── Private helpers ─────────────────────────────────────────────────────────

void RadioBrowser::loadStationsForFacet(const QString &kind, const QString &value)
{
    if (!cache_ || !cache_->isOpen()) return;

    QVector<CachedStation> stations = cache_->stations(kind, value,
        kRadioStationQueryLimit, 0);
    stationModel_->setStations(stations);

    statusLabel_->setText(
        tr("%1: %2 — %3 stations")
        .arg(kind).arg(value).arg(stations.size()));
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Refresh orchestrator ─────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

void RadioBrowser::refreshCacheFromAllSources()
{
    if (!cache_) {
        onRefreshComplete();
        return;
    }
    dataLoaded_ = true;

    // Count expected tasks (API calls)
    int tasksTotal = 0;
    if (api_) tasksTotal += 4;  // tags, countries, languages, stations
    tasksTotal++;  // M3U fast scan

    struct RefreshState {
        int remaining;
    };
    auto st = std::make_shared<RefreshState>();
    st->remaining = tasksTotal;

    auto onTaskDone = [this, st]() {
        st->remaining--;
        if (st->remaining > 0) {
            statusLabel_->setText(
                tr("Refreshing… %1 task(s) remaining").arg(st->remaining));
        }
        if (st->remaining <= 0) {
            QTimer::singleShot(0, this, &RadioBrowser::onRefreshComplete);
        }
    };

    statusLabel_->setText(tr("Refreshing radio stations…"));

    // ── Radio-Browser API — writes are offloaded to QThreadPool via
    // QtConcurrent::run; the main thread is never blocked by SQLite I/O. ────
    if (api_) {
        statusLabel_->setText(tr("Fetching tags…"));
        api_->fetchTags([this, onTaskDone](QVector<CachedFacet> genres) {
            const QString path = cache_ ? cache_->dbPath() : QString();
            if (path.isEmpty()) { onTaskDone(); return; }
            QtConcurrent::run([path, genres = std::move(genres)]() {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return;
                RadioCache::replaceFacets(db, QStringLiteral("genre"), genres);
                RadioCache::setMeta(db, QStringLiteral("last_genre_sync"),
                    QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
                sqlite3_close(db);
            }).then(this, [onTaskDone]() {
                onTaskDone();
            });
        });

        api_->fetchCountries([this, onTaskDone](QVector<CachedFacet> countries) {
            const QString path = cache_ ? cache_->dbPath() : QString();
            if (path.isEmpty()) { onTaskDone(); return; }
            QtConcurrent::run([path, countries = std::move(countries)]() {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return;
                RadioCache::replaceFacets(db, QStringLiteral("country"), countries);
                sqlite3_close(db);
            }).then(this, [onTaskDone]() {
                onTaskDone();
            });
        });

        api_->fetchLanguages([this, onTaskDone](QVector<CachedFacet> languages) {
            const QString path = cache_ ? cache_->dbPath() : QString();
            if (path.isEmpty()) { onTaskDone(); return; }
            QtConcurrent::run([path, languages = std::move(languages)]() {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return;
                RadioCache::replaceFacets(db, QStringLiteral("language"), languages);
                sqlite3_close(db);
            }).then(this, [onTaskDone]() {
                onTaskDone();
            });
        });

        RadioBrowserApi::SearchParams params;
        params.limit = 200;
        params.order = QStringLiteral("clickcount");
        params.reverse = true;
        statusLabel_->setText(tr("Fetching stations…"));
        api_->searchStations(params,
            [this, onTaskDone](QVector<RadioBrowserApi::RawStation> rawStations) {
            if (!cache_) { onTaskDone(); return; }

            // Convert to CachedStation on main thread (fast, no I/O).
            QVector<CachedStation> batch;
            batch.reserve(rawStations.size());
            for (const auto &rs : rawStations) {
                CachedStation s;
                s.stationuuid  = rs.stationuuid;
                s.changeuuid   = rs.changeuuid;
                s.name         = rs.name;
                s.url          = rs.url;
                s.urlResolved  = rs.urlResolved;
                s.homepage     = rs.homepage;
                s.favicon      = rs.favicon;
                s.tags         = rs.tags;
                s.countrycode  = rs.countrycode;
                s.language     = rs.language;
                s.codec        = rs.codec;
                s.bitrate      = rs.bitrate;
                s.hls          = rs.hls;
                s.lastcheckok  = rs.lastcheckok;
                s.clickcount   = rs.clickcount;
                s.clicktrend   = rs.clicktrend;
                s.votes        = rs.votes;
                s.source       = QStringLiteral("radio-browser");
                batch.append(s);
            }

            // Write on background thread.
            const QString path = cache_->dbPath();
            QtConcurrent::run([path, batch = std::move(batch)]() {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return;
                RadioCache::upsertStations(db, batch);
                sqlite3_close(db);
            }).then(this, [onTaskDone]() {
                onTaskDone();
            });
        });
    }

    // ── M3U fast scan (Phases 1+2) ────────────────────────────────
    startM3uScan(onTaskDone);
}

void RadioBrowser::onRefreshComplete()
{
    if (!refreshing_) return;
    refreshing_ = false;

    treeModel_->refresh();
    refreshBtn_->setEnabled(true);
    refreshBtn_->setText(tr("↻ Refresh"));

    if (cache_) {
        const auto st = cache_->stats();
        statusLabel_->setText(
            tr("Loaded — %1 stations, %2 genres")
            .arg(st.totalStations).arg(st.facetCount[0]));

        // If a deep scan is running in background it will do housekeeping
        // (walCheckpoint + recountFacets) when it finishes.  Otherwise we
        // do it now.
        if (!deepScanPending_) {
            cache_->walCheckpoint();
            cache_->recountFacets();
            emit cache_->cacheUpdated();
        }
    } else {
        statusLabel_->setText(tr("Refresh complete"));
    }

    QTimer::singleShot(30000, this, [this]() {
        if (!refreshing_) updateStatusText();
    });
}

// ══════════════════════════════════════════════════════════════════════════════
// ── M3U: Phase 1 — Root genre files ─────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

void RadioBrowser::startM3uScan(std::function<void()> onTaskDone)
{
    if (!m3u_ || !cache_) {
        if (onTaskDone) onTaskDone();
        return;
    }

    // ── Git hash check ─────────────────────────────────────────────
    const QString headHash = m3u_->getHeadHash();
    const QString storedHash = cache_->meta(QStringLiteral("m3u_head_hash"));
    if (!headHash.isEmpty() && headHash == storedHash && cache_->hasData()) {
        qInfo() << "M3U: git HEAD unchanged — skipping re-parse";
        if (onTaskDone) onTaskDone();
        return;
    }

    // ── Phase 1: Root genre files (~16 ms, fast enough for main thread) ──
    statusLabel_->setText(tr("Parsing genre files…"));
    auto rootResult = m3u_->scanRootGenreFiles();
    qInfo() << "M3U: root genre files ->" << rootResult.stations.size() << "stations";

    // Convert to CachedStation on main thread.
    QVector<CachedStation> batch;
    if (!rootResult.stations.isEmpty()) {
        batch.reserve(rootResult.stations.size());
        for (const auto &rs : rootResult.stations)
            batch.append(rawToCached(rs));
    }

    // Write to SQLite and start deep scan on background thread.
    const QString dbPath = cache_->dbPath();
    const QString headCopy = headHash;
    QSet<QByteArray> seenUrls = std::move(rootResult.seenUrls);

    QtConcurrent::run([dbPath, batch = std::move(batch), headCopy]() {
        sqlite3 *db = openWorkerDb(dbPath);
        if (!db) return;
        if (!batch.isEmpty())
            RadioCache::upsertStations(db, batch);
        if (!headCopy.isEmpty())
            RadioCache::setMeta(db, QStringLiteral("m3u_head_hash"), headCopy);
        sqlite3_close(db);
    }).then(this, [this, onTaskDone, seenUrls = std::move(seenUrls)]() {
        statusLabel_->setText(
            tr("Genre stations loaded — scanning subdirectories in background…"));

        // Phase 2: Deep scan (background thread, not counted in tasks).
        startM3uDeepScan();

        // Phase 1 done — signal the refresh orchestrator.
        if (onTaskDone) onTaskDone();
    });
}

// ══════════════════════════════════════════════════════════════════════════════
// ── M3U: Phase 2 — Deep scan (streaming, background, any file count/size) ──
// ══════════════════════════════════════════════════════════════════════════════

/// Known aggregate-file basenames (checked by hasAggregateFiles).
static const char *kAggregateFiles[] = {
    "---everything-full-repo.m3u",
    "---everything-full-repo2.m3u",
    "---everything-lite-repo.m3u",
    "---everything-checked-repo.m3u",
};

/** @brief Stream-parse a list of @p filePaths, write stations in batches.
 *
 *  Opens a single worker DB connection and keeps it for the whole batch.
 *  No cross-file dedup set — SQLite's ON CONFLICT(stationuuid) DO NOTHING
 *  handles duplicates.  A small per-file dedup set avoids intra-file
 *  duplicates (rare in aggregate files, more common in hand-curated dirs).
 *
 *  The function first does a fast pre-count pass (parse without SQLite I/O)
 *  to determine the total number of stations, then processes all files
 *  with batched writes.  @p progressFn(current, total) is called from the
 *  worker thread after each batch flush.  Must dispatch to the main thread
 *  if UI is involved.
 *
 *  @returns total unique stations written.
 *
 *  @note  Safe for any number/size of files: peak memory = O(largest single
 *         file content + batch reserve ≈ a few MB). */
static int streamParseM3uFiles(const QStringList &filePaths,
                                const QString &dbPath,
                                std::function<void(int, int)> progressFn = nullptr)
{
    constexpr int kBatchSize = 5000;

    // ── Phase 1: pre-count total stations (fast, no SQLite) ─────────
    // parseContent with a counting callback is extremely cheap — mostly
    // memchr + a few byte comparisons per station, no heap allocation.
    int totalStations = 0;
    for (const QString &fp : filePaths) {
        QFile f(fp);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray content = f.readAll();
        f.close();
        LocalM3uCatalog::parseContent(content,
            [&totalStations](RawStation &) { ++totalStations; });
    }

    if (totalStations == 0)
        return 0;

    // ── Phase 2: process with known total ──────────────────────────
    QVector<CachedStation> batch;
    batch.reserve(kBatchSize);

    sqlite3 *db = openWorkerDb(dbPath);
    if (!db) return 0;

    int total = 0;

    auto flush = [&]() {
        if (batch.isEmpty()) return;
        RadioCache::upsertStations(db, batch);
        batch.clear();
        batch.reserve(kBatchSize);

        if (progressFn)
            progressFn(total, totalStations);
    };

    // Report before the first batch too, so the user sees "0 / N"
    // right away rather than after 5000 stations.
    if (progressFn)
        progressFn(0, totalStations);

    for (const QString &fp : filePaths) {
        QFile f(fp);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray content = f.readAll();
        f.close();

        // Per-file dedup (tiny for genre files, useful for hand-curated dirs)
        QSet<QByteArray> seenInFile;
        const QByteArray baseName =
            QFileInfo(fp).completeBaseName().toUtf8().toLower();
        const bool skipBase = baseName.startsWith("---")
                           || baseName.startsWith("+");

        LocalM3uCatalog::parseContent(content,
            [&](RawStation &rs) {
                if (seenInFile.contains(rs.url))
                    return;
                seenInFile.insert(rs.url);

                if (!skipBase)
                    rs.genre = baseName;

                const QByteArray urlHash = QCryptographicHash::hash(
                    rs.url, QCryptographicHash::Sha1);
                CachedStation s;
                s.stationuuid = QStringLiteral("m3u-")
                    + QString::fromLatin1(urlHash.toHex().left(32));
                s.name        = QString::fromUtf8(rs.name);
                s.url         = QString::fromUtf8(rs.url);
                s.urlResolved = s.url;
                s.tags        = QString::fromUtf8(rs.genre);
                s.codec       = QString::fromUtf8(rs.codec);
                s.bitrate     = rs.bitrate;
                s.source      = QString::fromUtf8(rs.source);
                batch.append(s);
                ++total;

                if (batch.size() >= kBatchSize)
                    flush();
            });
    }

    flush();
    sqlite3_close(db);
    return total;
}

void RadioBrowser::startM3uDeepScan()
{
    if (!m3u_ || !cache_ || m3u_->rootDir().isEmpty() || !QDir(m3u_->rootDir()).exists()) {
        deepScanPending_ = false;
        return;
    }

    deepScanPending_ = true;
    statusLabel_->setText(tr("Scanning M3U files…"));

    const QString rootDir = m3u_->rootDir();
    const QString dbPath = cache_->dbPath();

    // ── Build file list ────────────────────────────────────────────
    // Two paths: aggregate files (fast, few files, all stations) vs
    // subdirectory walk (slow, many files, only when no aggregates).

    QStringList files;

    if (m3u_->hasAggregateFiles()) {
        // Fast path: 4-5 files, each containing every station in the repo.
        for (const char *name : kAggregateFiles) {
            const QString path = rootDir + QLatin1Char('/')
                               + QString::fromLatin1(name);
            if (QFileInfo::exists(path))
                files.append(path);
        }
        qInfo() << "M3U deep scan:" << files.size() << "aggregate file(s)";
    } else {
        // Slow path: walk subdirectories for .m3u files.
        QDirIterator it(rootDir, {QStringLiteral("*.m3u")},
                        QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString fp = it.next();
            const QFileInfo fi(fp);
            if (fi.absolutePath() == QDir(rootDir).absolutePath())
                continue;  // skip root-level files (handled by Phase 1)
            const QString baseName = fi.completeBaseName();
            if (baseName.startsWith(QStringLiteral("---")) ||
                baseName.startsWith(QLatin1Char('+')))
                continue;
            files.append(fp);
        }
    }

    if (files.isEmpty()) {
        qInfo() << "M3U deep scan: no files to process";
        deepScanPending_ = false;
        return;
    }

    // ── Background stream-parse + batch-write (single-threaded) ───
    // Memory-safe for any file count/size: streaming parser + batched
    // writes keeps peak memory ≈ a few MB.  No cross-file dedup set —
    // SQLite ON CONFLICT handles duplicates at the DB level.
    //
    // Progress is reported every ~5000 stations via invokeMethod on
    // the main thread — only the status label changes, no data redraw.
    //
    // TODO: add mappedReduced parallelism once the heap-corruption race
    // with concurrent sqlite3 connections on a bloated WAL database is
    // diagnosed.  Current theory: opening multiple connections to a
    // multi-GB file with 1.7M freepages triggers a race in SQLite's
    // WAL-index initialisation under heavy concurrency.

    auto progressFn = [this](int current, int total) {
        QMetaObject::invokeMethod(this, [this, current, total]() {
            statusLabel_->setText(
                tr("Scanning M3U files… %1 / %2")
                .arg(QLocale().toString(current))
                .arg(QLocale().toString(total)));
        }, Qt::QueuedConnection);
    };

    QtConcurrent::run([files = std::move(files), dbPath,
                       progressFn = std::move(progressFn)]() {
        int n = streamParseM3uFiles(files, dbPath, progressFn);
        qInfo() << "M3U deep scan:" << n << "unique stations written";

        // Housekeeping on the same worker thread — never blocks the GUI.
        sqlite3 *db = openWorkerDb(dbPath);
        if (db) {
            RadioCache::walCheckpoint(db);
            RadioCache::recountFacets(db);
            sqlite3_close(db);
        }
    }).then(this, [this]() {
        if (!cache_) return;

        qInfo() << "M3U deep scan: done";

        deepScanPending_ = false;

        const auto st = cache_->stats();
        statusLabel_->setText(
            tr("M3U scan done — %1 stations total").arg(st.totalStations));
        emit cache_->cacheUpdated();
        updateStatusText();
    });
}

#include "radio-browser.moc"
