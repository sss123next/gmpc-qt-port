/**
 * @file stream-browser.cpp
 * @brief Streams tab — browse, search, and queue internet radio stations.
 *
 * Three-phase M3U scanning:
 *   1. Aggregate files (fast, sync) — 1M+ stations in ~600 ms
 *   2. Root genre files (fast, sync) — genre metadata in ~16 ms
 *   3. Subdirectory deep scan (background, timer-chunked) — preserves all data
 * Git HEAD hash is stored in SQLite; re-parse skipped when unchanged.
 */

#include "stream-browser.h"
#include "stream-browser-model.h"
#include "stream-browser-station-model.h"
#include "stream-cache.h"
#include "stream-cache-validator.h"
#include "radio-browser-api.h"
#include "local-m3u-catalog.h"
#include "stream-constants.h"
#include "stream-preflight.h"
#include "core/config.h"
#include "core/mpd-commands.h"
#include "core/preflight.h"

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
#include <QDebug>
#include <QThreadPool>
#include <QMutex>
#include <QWaitCondition>
#include <QQueue>
#include <QLocale>
#include <atomic>

// ── Helper: open a sqlite3 connection for background writes ─────────────────
// Used by the single writer thread in the producer-consumer pipeline and by
// the housekeeping tasks (walCheckpoint + recountFacets).  WAL mode keeps
// reads non-blocking while the writer holds the write lock briefly.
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
class StreamTreeFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit StreamTreeFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
        setFilterRole(Qt::DisplayRole);
        setFilterKeyColumn(StreamBrowserModel::kName);
    }
protected:
    bool filterAcceptsRow(int sourceRow,
                          const QModelIndex &sourceParent) const override {
        if (!sourceParent.isValid())
            return true;
        const auto srcModel = sourceModel();
        const auto idx = srcModel->index(sourceRow, StreamBrowserModel::kName, sourceParent);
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
        if (left.column() == StreamBrowserModel::kStationCount) {
            const int lv = sourceModel()->data(left, Qt::DisplayRole).toInt();
            const int rv = sourceModel()->data(right, Qt::DisplayRole).toInt();
            return lv < rv;
        }
        // Default string comparison for the name column
        return QSortFilterProxyModel::lessThan(left, right);
    }
};

// ── Proxy for right-panel station table search ───────────────────────────────

class StreamStationFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit StreamStationFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
        setFilterKeyColumn(StreamBrowserStationModel::kName);
    }
};

// ── Helper: RawStation → CachedStation ──────────────────────────────────────

CachedStation StreamBrowser::rawToCached(const RawStation &rs)
{
    CachedStation s;
    // Deterministic UUID from URL hash (MD5 is ~2× faster than SHA1)
    const QByteArray urlHash = QCryptographicHash::hash(
        rs.url, QCryptographicHash::Md5);
    s.stationuuid = QStringLiteral("m3u-")
        + QString::fromLatin1(urlHash.toHex());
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

StreamBrowser::StreamBrowser(Connection *conn, MpdCommands *cmds,
                           StreamCache *cache, RadioBrowserApi *api,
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

StreamBrowser::~StreamBrowser()
{
}

// ── UI setup ────────────────────────────────────────────────────────────────

void StreamBrowser::setupUi()
{
    auto *mainLayout = new QVBoxLayout(this);
    mainLayout->setContentsMargins(0, 0, 0, 0);
    mainLayout->setSpacing(0);

    // ── Toolbar ────────────────────────────────────────────────────────
    auto *toolbar = new QHBoxLayout;

    treeSearch_ = new QLineEdit(this);
    treeSearch_->setPlaceholderText(tr("Filter categories…"));
    treeSearch_->setClearButtonEnabled(true);
    treeSearch_->setMaximumWidth(200);
    connect(treeSearch_, &QLineEdit::textChanged, this,
            [this](const QString &text) {
                treeProxy_->setFilterFixedString(text);
            });
    toolbar->addWidget(treeSearch_);

    stationSearch_ = new QLineEdit(this);
    stationSearch_->setPlaceholderText(tr("Search stations…"));
    stationSearch_->setClearButtonEnabled(true);
    // textChanged toggled by setSearchAsType(); returnPressed always works.
    connect(stationSearch_, &QLineEdit::returnPressed, this, [this]() {
        onSearchTextChanged(stationSearch_->text());
    });
    connect(stationSearch_, &QLineEdit::textChanged, this, [this](const QString &text) {
        onSearchTextChanged(text);
    });
    toolbar->addWidget(stationSearch_, 1);

    sourceCombo_ = new QComboBox(this);
    sourceCombo_->addItem(tr("All Sources"));
    sourceCombo_->addItem(QStringLiteral("Radio-Browser"));
    sourceCombo_->addItem(QStringLiteral("Local M3U"));
    sourceFilterValues_.clear();
    sourceFilterValues_ << QString{} << QStringLiteral("radio-browser")
                        << QStringLiteral("junguler");
    connect(sourceCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &StreamBrowser::onSourceFilterChanged);
    toolbar->addWidget(sourceCombo_);

    refreshBtn_ = new QPushButton(tr("↻ Refresh"), this);
    connect(refreshBtn_, &QPushButton::clicked,
            this, &StreamBrowser::onRefreshClicked);
    toolbar->addWidget(refreshBtn_);

    clearBtn_ = new QPushButton(tr("✕ Clear"), this);
    connect(clearBtn_, &QPushButton::clicked,
            this, &StreamBrowser::onClearClicked);
    toolbar->addWidget(clearBtn_);

    validateBtn_ = new QPushButton(tr("✓ Validate"), this);
    connect(validateBtn_, &QPushButton::clicked,
            this, &StreamBrowser::onValidateClicked);
    toolbar->addWidget(validateBtn_);

    mainLayout->addLayout(toolbar);

    // ── Splitter: tree (left) + station table (right) ─────────────────
    splitter_ = new QSplitter(Qt::Horizontal, this);

    treeModel_ = new StreamBrowserModel(cache_, this);
    treeProxy_ = new StreamTreeFilterProxy(this);
    treeProxy_->setSourceModel(treeModel_);

    stationModel_ = new StreamBrowserStationModel(this);
    stationProxy_ = new StreamStationFilterProxy(this);
    stationProxy_->setSourceModel(stationModel_);

    treeView_ = new QTreeView(this);
    treeView_->setModel(treeProxy_);
    treeView_->setAnimated(true);
    treeView_->setIndentation(16);
    treeView_->setExpandsOnDoubleClick(true);
    treeView_->setSortingEnabled(true);
    treeView_->header()->setStretchLastSection(false);
    treeView_->header()->setSectionResizeMode(
        StreamBrowserModel::kName, QHeaderView::Stretch);
    treeView_->header()->setSectionResizeMode(
        StreamBrowserModel::kStationCount, QHeaderView::ResizeToContents);
    // Default sort: alphabetically by name
    treeView_->sortByColumn(StreamBrowserModel::kName, Qt::AscendingOrder);
    connect(treeView_->selectionModel(), &QItemSelectionModel::currentChanged,
            this, &StreamBrowser::onFacetSelected);
    splitter_->addWidget(treeView_);

    stationView_ = new QTableView(this);
    stationView_->setModel(stationProxy_);
    stationView_->setSelectionBehavior(QAbstractItemView::SelectRows);
    stationView_->setSelectionMode(QAbstractItemView::ExtendedSelection);
    stationView_->setAlternatingRowColors(true);
    stationView_->setSortingEnabled(true);
    stationView_->verticalHeader()->hide();
    // Не `true`: `kName` уже стоит в `Stretch`, а Qt делит свободную ширину
    // между тянущимися секциями поровну — вместе с последней, которую он при
    // этом помечает как `Interactive`. Замер пробы на 7 колонках и вьюпорте
    // 894 px: Name и Status получают по 197 px, а `resizeSection(kStatus, 40)`
    // не делает ничего (значение пересчитывается на каждой раскладке), поэтому
    // столбец и выглядел неубираемым. Без флага избыток забирает Name, Status
    // тянется рукой, а сумма секций всё так же равна вьюпорту.
    stationView_->horizontalHeader()->setStretchLastSection(false);
    stationView_->horizontalHeader()->setSectionResizeMode(
        StreamBrowserStationModel::kName, QHeaderView::Stretch);
    stationView_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(stationView_, &QTableView::doubleClicked,
            this, &StreamBrowser::onStationDoubleClicked);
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
    validator_ = new StreamCacheValidator(cache_, this);
    connect(validator_, &StreamCacheValidator::progress,
            this, &StreamBrowser::onValidationProgress);
    connect(validator_, &StreamCacheValidator::finished,
            this, &StreamBrowser::onValidationFinished);
    connect(validator_, &StreamCacheValidator::networkUnavailable,
            this, [this]() {
        statusLabel_->setText(tr("Network unavailable — validation paused"));
        validateBtn_->setText(tr("✓ Retry"));
    });
    connect(validator_, &StreamCacheValidator::warning,
            this, [this](const QString &msg) {
        statusLabel_->setText(msg);
    });

    // ── Feedback from the sources ───────────────────────────────────────
    // Without these the API client and git talk to an empty room: a truncated
    // walk used to finish as a cheerful "Loaded — 15 000 stations".
    if (api_) {
        connect(api_, &RadioBrowserApi::apiError, this, [this](const QString &msg) {
            apiFetchFailed_ = true;
            qWarning() << "Streams refresh:" << msg;
            announce(tr("Radio-Browser error: %1").arg(msg), 8000);
            if (!refreshing_)
                QTimer::singleShot(8000, this, &StreamBrowser::updateStatusText);
        });
        connect(api_, &RadioBrowserApi::apiRetry, this, [this](const QString &msg) {
            ++apiRetries_;
            qInfo() << "Streams refresh:" << msg;
        });
    }
    if (m3u_) {
        // Git prints "Receiving objects: 42% (…)" — worth showing verbatim
        // across a 2.4 GB clone.
        connect(m3u_, &LocalM3uCatalog::progress, this,
                [this](const QString &msg) { statusLabel_->setText(msg); });
    }

    setEnabled(false);
    updateStatusText();
}

// ── Status text ─────────────────────────────────────────────────────────────

void StreamBrowser::updateStatusText()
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

// Milestone lines go to both places: the tab label carries the running
// counters, the window status bar is what a user on another tab can see.
void StreamBrowser::announce(const QString &text, int timeoutMs)
{
    statusLabel_->setText(text);
    emit statusMessage(text, timeoutMs);
}

void StreamBrowser::setBusyUi(bool busy)
{
    refreshBtn_->setEnabled(!busy);
    clearBtn_->setEnabled(!busy);
    // A running validation must stay cancellable even mid-refresh; once it
    // stops, onValidationFinished() puts the gate back up.
    validateBtn_->setEnabled(!busy || !validator_ || validator_->isRunning());
}

// ── BrowserWidget interface ─────────────────────────────────────────────────-

void StreamBrowser::onActivate()
{
    if (!dataLoaded_ && cache_ && cache_->hasData()) {
        treeModel_->refresh();
        dataLoaded_ = true;
    }
    updateStatusText();

    // Low Memory Mode: уходя со страницы мы сбросили строки станций (onDeactivate).
    // Поднять их по прежнему фасету: кэш лежит в SQLite, запрос стоит миллисекунды,
    // а пустая таблица под подписью «genre: rock — 5000 stations» выглядела бы
    // поломкой, а не бережливостью.
    if (Config::instance().lowMemoryMode() && stationModel_->rowCount({}) == 0
        && !currentFacetKind_.isEmpty() && !currentFacetValue_.isEmpty()) {
        const QString query = stationSearch_->text().trimmed();
        if (query.isEmpty())
            loadStationsForFacet(currentFacetKind_, currentFacetValue_,
                                 currentFacetTotal_);
        else
            reloadStationsWithFilter(query);
    }
}

void StreamBrowser::onDeactivate()
{
    if (!Config::instance().lowMemoryMode())
        return;

    // Правая панель — единственный большой держатель страницы: до
    // kStreamStationQueryLimit станций, у каждой свои QString. На другой вкладке
    // они не нужны никому: выбранный фасет и строка поиска помнятся, на возврате
    // строки перечитаются из кэша (onActivate).
    stationModel_->setStations({});
    // Дерево фасетов остаётся: сотни узлов против тысяч строк, а сброс стоил бы
    // раскрытого состояния левой панели.
}

void StreamBrowser::onConnectionChanged(bool connected)
{
    setEnabled(connected);
    if (connected && !dataLoaded_ && cache_ && cache_->hasData()) {
        treeModel_->refresh();
        dataLoaded_ = true;
    }
}

// ── Station intents ─────────────────────────────────────────────────────────

QVector<BrowserIntent> StreamBrowser::stationIntents() const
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

void StreamBrowser::onFacetSelected(const QModelIndex &proxyIndex)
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

    // Track current facet for search
    currentFacetKind_ = facetKind;
    currentFacetValue_ = kind;
    currentFacetTotal_ = treeModel_->facetStationCount(srcIdx);

    // If there's an active search query, reload with filter
    const QString query = stationSearch_->text().trimmed();
    if (!query.isEmpty()) {
        reloadStationsWithFilter(query);
    } else {
        loadStationsForFacet(facetKind, kind, currentFacetTotal_);
    }
}

void StreamBrowser::onStationDoubleClicked(const QModelIndex &index)
{
    if (!index.isValid()) return;
    const auto srcIdx = stationProxy_->mapToSource(index);
    const auto s = stationModel_->stationAt(srcIdx.row());
    if (s.url.isEmpty()) return;

    const QString targetUrl = s.urlResolved.isEmpty() ? s.url : s.urlResolved;
    if (cmds_ && !targetUrl.isEmpty())
        cmds_->activateUri(targetUrl);
}

void StreamBrowser::onSearchTextChanged(const QString &text)
{
    // Station search only — tree has its own search box (treeSearch_).
    // Do NOT touch treeProxy_ here.

    const QString query = text.trimmed();

    // If a facet is selected, reload from DB with the search filter.
    // This searches across ALL stations in the facet, not just the 5k pre-loaded.
    if (!currentFacetKind_.isEmpty() && !currentFacetValue_.isEmpty()) {
        if (!query.isEmpty()) {
            reloadStationsWithFilter(query);
        } else {
            loadStationsForFacet(currentFacetKind_, currentFacetValue_,
                                currentFacetTotal_);
        }
        return;
    }

    // No facet — fall back to client-side proxy filter on whatever is loaded.
    stationProxy_->setFilterFixedString(text);
}

/** @brief Re-query the cache with facet filter + name LIKE, replace station model.
 *  Called on search-text change and facet selection when a query is active. */
void StreamBrowser::reloadStationsWithFilter(const QString &query)
{
    if (!cache_ || !cache_->isOpen() || query.isEmpty()) return;
    if (currentFacetKind_.isEmpty() || currentFacetValue_.isEmpty()) return;

    const auto stations = cache_->searchStations(
        currentFacetKind_, currentFacetValue_, query,
        kStreamStationQueryLimit, 0);
    stationModel_->setStations(stations);

    statusLabel_->setText(
        tr("Search in %1: %2 — %3 matching stations")
        .arg(currentFacetKind_).arg(currentFacetValue_)
        .arg(stations.size()));

    // Clear the proxy filter — stationModel already has only matching items.
    stationProxy_->setFilterFixedString({});
}

void StreamBrowser::setSearchAsType(bool on)
{
    // searchTextChangedConn_ was set in setupUi(); disconnect/reconnect
    // to toggle live filtering.  returnPressed always works regardless.
    disconnect(stationSearch_, &QLineEdit::textChanged, this, nullptr);
    if (on) {
        connect(stationSearch_, &QLineEdit::textChanged, this, [this](const QString &text) {
            onSearchTextChanged(text);
        });
    }
}

void StreamBrowser::onRefreshClicked()
{
    if (refreshing_) return;
    if (!cache_) return;

    // Прежде чем обещать пользователю «обновило и молча не доделало» — 
    // спросить окружение: жив ли каждый источник, жив ли git.  Ответит
    // confirmRefresh().
    runRefreshPreflight();
}

void StreamBrowser::runRefreshPreflight()
{
    auto *runner = new PreflightRunner(this);
    const QString m3uRoot = m3u_ && !m3u_->rootDir().isEmpty()
        ? m3u_->rootDir() : LocalM3uCatalog::defaultRootDir();
    addStreamRefreshChecks(*runner, api_ ? api_->baseUrl() : QString(),
                           m3u_, m3u_ && m3u_->isCloned());
    connect(runner, &PreflightRunner::finished, this, [this, runner]() {
        confirmRefresh(runner->report());
        runner->deleteLater();
    });
    refreshBtn_->setText(tr("\u22ef Checking\u2026"));
    runner->start();
}

void StreamBrowser::confirmRefresh(const PreflightReport &report)
{
    refreshBtn_->setText(tr("\u21bb Refresh"));
    if (refreshing_)
        return;

    // Политика «отказ по источнику, не по всему»: источник в Ok или Degraded
    // идёт в дело, Fatal — вычёркивается.  Degraded для M3U — это «репозиторий
    // недоступен, зато клон лежит на диске»: сканируем то, что есть, и вторично
    // в сеть не лезем.
    const auto apiVerdict = report.verdictOf(kCheckRadioBrowserApi);
    const auto gitVerdict = report.verdictOf(kCheckGit);
    const auto m3uVerdict = report.verdictOf(kCheckM3uRepo);

    // В диалог идёт перевод, в лог — сырая деталь (URL → код ответа, путь
    // git, вывод команды): именно её приносят, когда «что-то не обновилось».
    for (const PreflightFinding &f : report.findings()) {
        qDebug().noquote() << QStringLiteral("preflight %1: %2%3")
                              .arg(f.name,
                                   f.problem.isEmpty() ? QStringLiteral("ok") : f.problem)
                              .arg(f.technical.isEmpty()
                                       ? QString()
                                       : QStringLiteral("  [%1]").arg(f.technical));
    }

    apiAllowed_ = api_ && apiVerdict != PreflightVerdict::Fatal
                  && apiVerdict != PreflightVerdict::Skipped;
    // Сканировать есть что, когда клон уже лежит на диске: git нужен только
    // чтобы подтянуть его, а не чтобы прочитать.  Без клона источник живёт
    // ровно до недоступности репозитория — клонять нечем.
    const bool cloneOnDisk = m3u_ && m3u_->isCloned();
    m3uScanAllowed_ = !m3u_ || cloneOnDisk
                      || (m3uVerdict != PreflightVerdict::Fatal
                          && m3uVerdict != PreflightVerdict::Skipped);
    // Подтягивание из GitHub — только когда репозиторий отвечал.  При Degraded
    // он как раз не отвечал: обещать в диалоге «сканируем, как лежит», и всё
    // равно лезть за свежаком значит врать дважды и ждать тайм-аут вдвойне.
    m3uGitAllowed_ = !m3u_ || (gitVerdict == PreflightVerdict::Ok
                               && m3uVerdict == PreflightVerdict::Ok);

    const QStringList problems = report.problemLines();

    // Нет решительно нечего обновлять — предлагать нечего.
    if (!apiAllowed_ && !m3uScanAllowed_) {
        QMessageBox::warning(this, tr("Refresh Stream Database"),
                             tr("Nothing can be refreshed:\n\n%1")
                                 .arg(problems.join(QStringLiteral("\n"))));
        return;
    }

    const bool m3uMissing = m3u_ && !m3u_->isCloned();
    QString msg;
    if (!problems.isEmpty()) {
        // Часть источников лежит — говорим о этом в том же окне, где просим
        // согласие: одно решение вместо двух, и видно, от чего отказываемся.
        msg = tr("Some sources are unavailable:\n\n%1\n\n").arg(problems.join(QStringLiteral("\n")));
        if (apiAllowed_ && m3uScanAllowed_)
            msg += tr("Refreshing anyway will update both remaining sources.");
        else if (apiAllowed_)
            msg += tr("Refreshing anyway will update radio-browser.info only.");
        else
            msg += tr("Refreshing anyway will re-scan the local M3U catalog only.");
        msg += tr("\n\nContinue?");
    } else {
        msg = tr("Refresh will re-fetch all stations and facets from\n"
                 "radio-browser.info and re-scan local M3U files.\n\n"
                 "Existing data will be replaced. Continue?");
        if (m3uMissing)
            msg += tr("\n\nThe M3U catalog is missing. Cloning it into\n%1\n"
                      "downloads about 2.4 GB and takes several minutes.")
                       .arg(m3uRootDir());
    }

    const auto btn = QMessageBox::question(
        this, tr("Refresh Stream Database"), msg,
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (btn != QMessageBox::Yes)
        return;

    m3uCloneApproved_ = m3uMissing && m3uGitAllowed_;
    apiTotalExpected_ = 0;
    apiRetries_ = 0;
    apiFetchFailed_ = false;

    // Clear stale API queue
    if (api_)
        api_->clearPending();

    refreshing_ = true;
    setBusyUi(true);
    refreshBtn_->setText(tr("⟳ Loading…"));

    QStringList skipped;
    if (!apiAllowed_)
        skipped << tr("radio-browser");
    if (!m3uScanAllowed_)
        skipped << tr("M3U catalog");
    else if (!m3uGitAllowed_)
        skipped << tr("M3U update");
    announce(skipped.isEmpty() ? tr("Refreshing stream database…")
        : tr("Refreshing stream database… skipped: %1").arg(skipped.join(QStringLiteral(", "))));

    refreshCacheFromAllSources();
}

QString StreamBrowser::m3uRootDir() const
{
    return m3u_ && !m3u_->rootDir().isEmpty()
        ? m3u_->rootDir() : LocalM3uCatalog::defaultRootDir();
}

void StreamBrowser::onClearClicked()
{
    if (!cache_) return;

    const auto btn = QMessageBox::question(
        this, tr("Clear Stream Database"),
        tr("Delete all cached stations, facets, and metadata?\n"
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
    *conn = connect(cache_, &StreamCache::cacheUpdated, this,
        [this, conn]() {
            disconnect(*conn);

            dataLoaded_ = false;
            treeModel_->refresh();
            updateStatusText();

            refreshBtn_->setEnabled(true);
            clearBtn_->setEnabled(true);

            if (!cache_->hasData())
                statusLabel_->setText(
                    tr("Stream database cleared \u2014 click Refresh to load"));
        });

    // Fire-and-forget: clearAll returns immediately; background DDL +
    // VACUUM runs on a worker thread; cacheUpdated fires on completion.
    cache_->clearAll();
}

void StreamBrowser::onValidateClicked()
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

void StreamBrowser::onValidationProgress(int checked, int total)
{
    statusLabel_->setText(tr("Validating: %1 / %2").arg(checked).arg(total));
}

void StreamBrowser::onValidationFinished(int checked, int total, bool ranToCompletion)
{
    if (!ranToCompletion) {
        // Запросы к станциям не уходили вовсе (сети нет) либо прогон сдался
        // после исчерпания повторов пробы.  Это не «проверка завершена», а
        // «проверка не началась»; networkUnavailable уже поднял «✓ Retry».
        if (refreshing_)
            validateBtn_->setEnabled(false);
        return;
    }

    validateBtn_->setText(tr("✓ Validate"));
    if (refreshing_)
        validateBtn_->setEnabled(false);   // it was only left up for Cancel

    if (checked == 0) {
        // Пустой пакет.  Раньше именно здесь писалось «Validation done — 1.5 M
        // stations»: в статус шёл размер базы, а не результат работы.
        statusLabel_->setText(
            tr("Nothing to check — no station is due for validation yet"));
    } else {
        const int dead = cache_ ? cache_->stats().deadStations : 0;
        statusLabel_->setText(tr("Checked %1 of %2 stations — %3 dead in cache")
                                  .arg(checked).arg(total).arg(dead));
    }
    QTimer::singleShot(8000, this, [this]() { updateStatusText(); });
}

void StreamBrowser::onSourceFilterChanged(int /*index*/)
{
    updateStatusText();
}

// ── Private helpers ─────────────────────────────────────────────────────────

void StreamBrowser::loadStationsForFacet(const QString &kind, const QString &value,
                                        int totalCount)
{
    if (!cache_ || !cache_->isOpen()) return;

    // For large facets, use random ordering (≈ uniform sample) instead of
    // top-N by clickcount (which is always 0 for M3U stations, biasing the
    // sample toward the few API stations that have any clickcount at all).
    const bool randomOrder = (totalCount > kStreamStationQueryLimit);
    QVector<CachedStation> stations = cache_->stations(kind, value,
        kStreamStationQueryLimit, 0, randomOrder);
    stationModel_->setStations(stations);

    if (totalCount > kStreamStationQueryLimit) {
        statusLabel_->setText(
            tr("%1: %2 — showing %3 of %4 stations (random sample)")
            .arg(kind).arg(value).arg(stations.size()).arg(totalCount));
    } else {
        statusLabel_->setText(
            tr("%1: %2 — %3 stations")
            .arg(kind).arg(value).arg(stations.size()));
    }
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Refresh orchestrator ─────────────────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

void StreamBrowser::refreshCacheFromAllSources()
{
    if (!cache_) {
        onRefreshComplete();
        return;
    }
    dataLoaded_ = true;

    // Count expected tasks: API stations + M3U fast scan.
    // Facets are NOT written from API data — they are recalculated from
    // the stations table by recountFacets() after all writes complete.
    // This avoids a race where API facet writes overwrite the correct
    // counts produced by recountFacets() after the deep scan.
    int tasksTotal = 0;
    if (api_ && apiAllowed_) tasksTotal += 1;  // stations
    tasksTotal++;  // M3U fast scan (its skip paths report immediately)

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
            QTimer::singleShot(0, this, &StreamBrowser::onRefreshComplete);
        }
    };

    statusLabel_->setText(tr("Refreshing stations…"));

    // ── Radio-Browser API — the whole index, paged.  Writes are offloaded to
    // QThreadPool via QtConcurrent::run; the main thread is never blocked by
    // SQLite I/O. ────────────────────────────────────────────────────────────
    if (api_ && apiAllowed_) {
        // One cheap request buys a denominator for the fetch counter.  It is
        // enqueued ahead of the walk and the queue is FIFO with one in-flight
        // request, so the answer lands before the first page.  A failure leaves
        // apiTotalExpected_ at 0 and the counter stays a bare number.
        api_->fetchStats([this](int total) {
            apiTotalExpected_ = total > 0
                ? qMin<qint64>(total, kStreamApiMaxStations) : 0;
        });

        RadioBrowserApi::SearchParams params;
        params.order = QStringLiteral("clickcount");
        params.reverse = true;  // clicked-first, so a truncated walk keeps the useful rows
        // params.hidebroken stays true: a dead URL costs a slot and never plays.
        statusLabel_->setText(tr("Fetching stations…"));

        // Pages accumulate rather than stream into SQLite: the live index is
        // ~53k stations (tens of MB), and having one writer at a time keeps
        // the WAL lock out of the picture.
        auto collected = std::make_shared<QVector<RadioBrowserApi::RawStation>>();
        api_->fetchAllStations(params, kStreamApiPageSize,
            [this, collected](QVector<RadioBrowserApi::RawStation> page) {
                collected->append(page);
                const qint64 got = collected->size();
                if (apiTotalExpected_ > 0) {
                    // The index grows between /stats and the last page, so the
                    // ratio can tip just over 100 %.
                    qint64 pct = got * 100 / apiTotalExpected_;
                    if (pct > 100)
                        pct = 100;
                    statusLabel_->setText(
                        tr("Fetching stations… %1 / %2 (%3%)")
                            .arg(QLocale().toString(got))
                            .arg(QLocale().toString(apiTotalExpected_))
                            .arg(pct));
                } else {
                    statusLabel_->setText(tr("Fetching stations… %1")
                        .arg(QLocale().toString(got)));
                }
            },
            [this, collected, onTaskDone]() {
            if (!cache_) { onTaskDone(); return; }

            // Convert to CachedStation on main thread (fast, no I/O).
            QVector<CachedStation> batch;
            batch.reserve(collected->size());
            for (const auto &rs : *collected) {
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
            collected->clear();

            // The bulk upsert is the one pause nobody can explain: tens of
            // thousands of rows in a single transaction, with no counter
            // moving.  Name it before it starts.
            statusLabel_->setText(
                tr("Writing %1 stations to database…").arg(QLocale().toString(batch.size())));

            // Write on background thread.
            const QString path = cache_->dbPath();
            QtConcurrent::run([path, batch = std::move(batch)]() {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return;
                StreamCache::upsertStations(db, batch);
                sqlite3_close(db);
            }).then(this, [onTaskDone]() {
                onTaskDone();
            });
            });
    }

    // ── M3U: git first (nothing else in the app ever created the clone),
    // then the file scan (Phases 1+2). ───────────────────────────────────────
    if (m3u_) {
        if (!m3uScanAllowed_) {
            announce(tr("M3U catalog source unavailable — skipped"));
            onTaskDone();
            return;
        }
        if (!m3u_->isCloned()) {
            if (!m3uCloneApproved_) {
                announce(tr("M3U catalog missing — skipped"));
                onTaskDone();
                return;
            }
            announce(tr("Cloning M3U catalog (2.4 GB)…"));
            m3u_->cloneAsync([this, onTaskDone](bool ok, const QString &) {
                if (!ok)
                    announce(tr("M3U clone failed — check network"), 10000);
                startM3uScan(onTaskDone);
            });
            return;
        }

        if (!m3uGitAllowed_) {
            // Git не ответил — но на диске уже лежит клон, и он годится
            // ровно так, как есть.  Притворяться, что подтянули свежачок,
            // не будем: об этом скажет итоговая строка.
            announce(tr("M3U catalog not updated — scanning what is on disk"));
            startM3uScan(onTaskDone);
            return;
        }

        statusLabel_->setText(tr("Updating M3U catalog…"));
        m3u_->pullAsync([this, onTaskDone](bool, const QString &) {
            // A failed pull still scans what is already on disk.
            startM3uScan(onTaskDone);
        });
        return;
    }

    startM3uScan(onTaskDone);
}

void StreamBrowser::onRefreshComplete()
{
    if (!refreshing_) return;
    refreshing_ = false;

    // A walk that gave up mid-way caches fewer rows than the server has, and
    // the number alone looks like a healthy result.  Say what happened.
    QString caveat;
    if (apiFetchFailed_)
        caveat += tr(" \u00b7 radio-browser fetch incomplete");
    if (apiRetries_ > 0)
        caveat += tr(" \u00b7 %1 request(s) retried").arg(apiRetries_);
    // Предпроверка отказала по источнику — итоговое число не должно притворяться
    // полным результатом.
    if (api_ && !apiAllowed_)
        caveat += tr(" \u00b7 radio-browser skipped");
    if (m3u_ && !m3uScanAllowed_)
        caveat += tr(" \u00b7 M3U skipped");
    else if (m3u_ && !m3uGitAllowed_)
        caveat += tr(" \u00b7 M3U not updated");

    treeModel_->refresh();

    if (cache_) {
        if (deepScanPending_) {
            // Deep scan is still running in background (producer-consumer).
            // It will do its own housekeeping (walCheckpoint + recountFacets)
            // and call onM3uDeepScanDone when finished.  Keep the button
            // disabled so the user knows something is still happening.
            const auto st = cache_->stats();
            announce(tr("Loaded \u2014 %1 stations (\u2750 deep scan in progress\u2026)%2")
                .arg(st.totalStations).arg(caveat));
            // refreshBtn_ stays disabled; onM3uDeepScanDone will re-enable it.
        } else {
            // No deep scan: do housekeeping in background, then update UI.
            const QString path = cache_->dbPath();
            QtConcurrent::run([path]() {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return;
                StreamCache::walCheckpoint(db);
                StreamCache::recountFacets(db);
                sqlite3_close(db);
            }).then(this, [this, caveat]() {
                if (!cache_) return;
                treeModel_->refresh();
                const auto st = cache_->stats();
                announce(tr("Loaded \u2014 %1 stations, %2 genres%3")
                    .arg(st.totalStations).arg(st.facetCount[0]).arg(caveat));
                emit cache_->cacheUpdated();
                updateStatusText();
                setBusyUi(false);
                refreshBtn_->setText(tr("\u21BB Refresh"));
            });
        }
    } else {
        announce(tr("Refresh complete"));
        setBusyUi(false);
        refreshBtn_->setText(tr("\u21BB Refresh"));
    }

    QTimer::singleShot(30000, this, [this]() {
        if (!refreshing_) updateStatusText();
    });
}

// ══════════════════════════════════════════════════════════════════════════════
// ── M3U: Phase 1 — Root genre files ─────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

void StreamBrowser::startM3uScan(std::function<void()> onTaskDone)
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
            StreamCache::upsertStations(db, batch);
        if (!headCopy.isEmpty())
            StreamCache::setMeta(db, QStringLiteral("m3u_head_hash"), headCopy);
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

// ── Producer-consumer shared types ──────────────────────────────────────────

/// One batch of parsed stations, enqueued by a parser and dequeued by the writer.
struct StationBatch {
    QVector<CachedStation> stations;
};

/// Shared state for the M3U producer-consumer pipeline.
struct M3uWork {
    QMutex mutex;
    QWaitCondition cond;       // writer waits here for batches
    QWaitCondition parserCond; // parsers wait here when queue is full (back-pressure)
    QQueue<StationBatch> queue;
    std::atomic<int> parsersRemaining{0};
    QObject *owner = nullptr;

    /// Maximum batches in flight before parsers block (back-pressure).
    /// At 5000 stations/batch × this depth = max queue memory.
    static constexpr int kMaxQueueDepth = 4;
};

/// Lightweight M3U line counter — reads file streamingly, counts URL lines.
/// Uses ~4 KB per file regardless of file size.  Much lighter than the old
/// countM3uStations() which loaded the full content via readAll().
static int countM3uLines(const QStringList &filePaths)
{
    int total = 0;
    for (const QString &fp : filePaths) {
        QFile f(fp);
        if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
            continue;
        while (!f.atEnd()) {
            const QByteArray line = f.readLine().trimmed();
            if (!line.isEmpty() && line[0] != '#')
                ++total;
        }
    }
    return total;
}

/// Fast codec guess from URL suffix (same logic as local-m3u-catalog).
static QByteArray guessCodecFromUrl(const QByteArray &url)
{
    if (url.contains(".mp3"))             return QByteArrayLiteral("MP3");
    if (url.contains(".aac") || url.contains(".m4a"))
                                           return QByteArrayLiteral("AAC");
    if (url.contains(".ogg") || url.contains(".vorbis"))
                                           return QByteArrayLiteral("OGG");
    if (url.contains(".flac"))            return QByteArrayLiteral("FLAC");
    if (url.contains(".opus"))            return QByteArrayLiteral("OPUS");
    if (url.contains(".wma"))             return QByteArrayLiteral("WMA");
    return QByteArrayLiteral("?");
}

/// Last segment of a URL (same logic as local-m3u-catalog).
static QByteArray extractUrlFileName(const QByteArray &url)
{
    int lastSlash = url.lastIndexOf('/');
    if (lastSlash >= 0 && lastSlash + 1 < url.size())
        return url.mid(lastSlash + 1);
    return url;
}

/** @brief Parse one group of M3U files and push batched stations to a shared
 *         work queue for the single writer thread.
 *
 *  Takes @p work (producer-consumer shared state), fills batches of
 *  CachedStation, and enqueues them.  The writer thread pops batches
 *  and writes them to SQLite sequentially, eliminating lock contention. */
static void processM3uFileGroup(const QStringList &filePaths,
                                 M3uWork *work)
{
    constexpr int kBatchSize = 50000;
    QVector<CachedStation> batch;
    batch.reserve(kBatchSize);

    auto flush = [&]() {
        if (batch.isEmpty()) return;
        {
            QMutexLocker lock(&work->mutex);
            // Wait if queue is too deep (back-pressure prevents OOM)
            while (work->queue.size() >= M3uWork::kMaxQueueDepth)
                work->parserCond.wait(&work->mutex);
            work->queue.enqueue({std::move(batch)});
            work->cond.wakeOne();  // wake the writer
        }
        batch.clear();
        batch.reserve(kBatchSize);
    };

    for (const QString &fp : filePaths) {
        const QByteArray baseName =
            QFileInfo(fp).completeBaseName().toUtf8().toLower();
        const bool skipBase = baseName.startsWith("---")
                           || baseName.startsWith("+");

        // ── Streaming path for aggregate files (---*.m3u) ──────────────
        // These are the memory hogs (200+ MB each).  Read line-by-line
        // instead of readAll() to stay within 1 GB RSS.  Also skip the
        // per-file seenInFile QSet — aggregate files are centrally
        // maintained and have negligible internal duplicates.
        if (skipBase) {
            QFile f(fp);
            if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
                continue;

            QByteArray currentName;
            int currentBitrate = 0;
            bool hasExtinf = false;

            while (!f.atEnd()) {
                const QByteArray line = f.readLine().trimmed();
                if (line.isEmpty()) continue;

                if (line[0] == '#') {
                    // ── #EXTINF line ──────────────────────────────
                    if (line.startsWith("#EXTINF:")) {
                        int comma = line.indexOf(',', 8);
                        if (comma >= 0) {
                            currentName = line.mid(comma + 1).trimmed();
                            hasExtinf = true;
                        }
                        // tvg-bitrate
                        int tvgPos = line.indexOf("tvg-bitrate", 8);
                        if (tvgPos >= 0) {
                            currentBitrate = 0;
                            const QByteArray after = line.mid(tvgPos + 11);
                            for (char c : after) {
                                if (c >= '0' && c <= '9')
                                    currentBitrate = currentBitrate * 10 + (c - '0');
                                else if (c != '=' && c != '"' && c != ' ')
                                    break;
                            }
                        }
                    }
                    continue;  // other # lines — ignore
                }

                // ── URL line ──────────────────────────────────────
                const QByteArray url = line;
                if (url.isEmpty()) continue;

                // source detection
                const bool isRp = url.contains("radioparadise.com");
                const QByteArray source = isRp ? QByteArrayLiteral("radioparadise")
                                               : QByteArrayLiteral("junguler");

                const QByteArray urlHash = QCryptographicHash::hash(
                    url, QCryptographicHash::Md5);
                CachedStation s;
                s.stationuuid = QStringLiteral("m3u-")
                    + QString::fromLatin1(urlHash.toHex());
                s.name        = QString::fromUtf8(
                    hasExtinf && !currentName.isEmpty()
                        ? currentName
                        : extractUrlFileName(url));
                s.url         = QString::fromUtf8(url);
                s.urlResolved = s.url;
                // genre intentionally left empty for aggregate files
                s.codec       = guessCodecFromUrl(url);
                s.bitrate     = currentBitrate;
                s.source      = QString::fromUtf8(source);
                batch.append(s);

                hasExtinf = false;
                currentName.clear();
                currentBitrate = 0;

                if (batch.size() >= kBatchSize)
                    flush();
            }
            f.close();
            continue;
        }

        // ── Non-aggregate files: readAll() + seenInFile ─────────────
        // These are small genre files (few MB each).  The seenInFile
        // dedup uses very little memory here.
        QFile f(fp);
        if (!f.open(QIODevice::ReadOnly))
            continue;
        const QByteArray content = f.readAll();
        f.close();

        QSet<QByteArray> seenInFile;

        LocalM3uCatalog::parseContent(content,
            [&](RawStation &rs) {
                if (seenInFile.contains(rs.url))
                    return;
                seenInFile.insert(rs.url);

                if (!skipBase)
                    rs.genre = baseName;

                const QByteArray urlHash = QCryptographicHash::hash(
                    rs.url, QCryptographicHash::Md5);
                CachedStation s;
                s.stationuuid = QStringLiteral("m3u-")
                    + QString::fromLatin1(urlHash.toHex());
                s.name        = QString::fromUtf8(rs.name);
                s.url         = QString::fromUtf8(rs.url);
                s.urlResolved = s.url;
                s.tags        = QString::fromUtf8(rs.genre);
                s.codec       = QString::fromUtf8(rs.codec);
                s.bitrate     = rs.bitrate;
                s.source      = QString::fromUtf8(rs.source);
                batch.append(s);

                if (batch.size() >= kBatchSize)
                    flush();
            });
    }

    // Flush remaining batch
    flush();
}

/** @brief Single writer thread for the producer-consumer M3U pipeline.
 *
 *  Opens ONE sqlite3 connection, pops batches from @p work->queue,
 *  writes them sequentially, reports progress every kReportInterval
 *  stations, and runs housekeeping (walCheckpoint + recountFacets)
 *  when all parsers are done. */
static void m3uWriterThread(const QString &dbPath,
                             M3uWork *work,
                             std::function<void(qint64)> reportProgress)
{
    sqlite3 *db = openWorkerDb(dbPath);
    if (!db) return;

    // ── Bulk-load pragmas ─────────────────────────────────────────
    // Disable synchronous I/O and journalling for maximum write speed
    // during the initial load.  On crash, the DB survives in whatever
    // state it reached; the next refresh will clearAll() anyway.
    sqlite3_exec(db, "PRAGMA synchronous=OFF", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA journal_mode=OFF", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA cache_size=-200000", nullptr, nullptr, nullptr);  // 200 MB

    // Drop indexes before bulk load — index maintenance per INSERT is
    // expensive and we rebuild them in one go at the end.
    sqlite3_exec(db,
        "DROP INDEX IF EXISTS idx_stations_tags;"
        "DROP INDEX IF EXISTS idx_stations_name;"
        "DROP INDEX IF EXISTS idx_stations_dead;"
        "DROP INDEX IF EXISTS idx_stations_lastcheck;"
        "DROP INDEX IF EXISTS idx_stations_source;",
        nullptr, nullptr, nullptr);

    qint64 written = 0;
    qint64 nextReportAt = 5000;

    while (true) {
        StationBatch batch;
        {
            QMutexLocker lock(&work->mutex);
            // Wait while queue is empty but parsers still active
            while (work->queue.isEmpty() && work->parsersRemaining > 0)
                work->cond.wait(&work->mutex);

            if (work->queue.isEmpty() && work->parsersRemaining == 0)
                break;  // all done

            batch = work->queue.dequeue();
            work->parserCond.wakeAll();  // back-pressure: queue has room now
        }

        // Write outside the mutex — sqlite3 is not re-entrant w.r.t. our mutex
        StreamCache::upsertStations(db, batch.stations);
        written += batch.stations.size();

        // Periodic progress report
        if (reportProgress && written >= nextReportAt) {
            reportProgress(written);
            nextReportAt += 5000;
        }
    }

    // Final report
    if (reportProgress)
        reportProgress(written);

    // ── Rebuild indexes ──────────────────────────────────────────
    sqlite3_exec(db,
        "CREATE INDEX IF NOT EXISTS idx_stations_tags ON stations(tags);"
        "CREATE INDEX IF NOT EXISTS idx_stations_name ON stations(name);"
        "CREATE INDEX IF NOT EXISTS idx_stations_dead ON stations(dead);"
        "CREATE INDEX IF NOT EXISTS idx_stations_lastcheck ON stations(last_check_time);"
        "CREATE INDEX IF NOT EXISTS idx_stations_source ON stations(source);",
        nullptr, nullptr, nullptr);

    // ── Restore normal DB pragmas ────────────────────────────────
    sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA wal_checkpoint(TRUNCATE)", nullptr, nullptr, nullptr);

    qint64 finalDbCount = 0;
    {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM stations",
                               -1, &stmt, nullptr) == SQLITE_OK) {
            if (sqlite3_step(stmt) == SQLITE_ROW)
                finalDbCount = sqlite3_column_int64(stmt, 0);
            sqlite3_finalize(stmt);
        }
    }
    qInfo() << "M3U writer: wrote" << written << "upserts, DB has"
            << finalDbCount << "stations after dedup";
    StreamCache::recountFacets(db);
    sqlite3_close(db);

    // Signal completion on the main thread.
    QObject *owner = work->owner;
    QMetaObject::invokeMethod(owner, [owner, written]() {
        auto *browser = qobject_cast<StreamBrowser*>(owner);
        if (!browser) return;
        browser->onM3uDeepScanDone(written);
    }, Qt::QueuedConnection);
}

void StreamBrowser::startM3uDeepScan()
{
    if (!m3u_ || !cache_ || m3u_->rootDir().isEmpty() || !QDir(m3u_->rootDir()).exists()) {
        deepScanPending_ = false;
        return;
    }

    deepScanPending_ = true;
    statusLabel_->setText(tr("Scanning M3U files\u2026"));

    const QString rootDir = m3u_->rootDir();
    const QString dbPath = cache_->dbPath();

    // ── Build file list ────────────────────────────────────────────
    QStringList files;

    if (m3u_->hasAggregateFiles()) {
        for (const char *name : kAggregateFiles) {
            const QString path = rootDir + QLatin1Char('/')
                               + QString::fromLatin1(name);
            if (QFileInfo::exists(path))
                files.append(path);
        }
        qInfo() << "M3U deep scan:" << files.size() << "aggregate file(s)";
    } else {
        QDirIterator it(rootDir, {QStringLiteral("*.m3u")},
                        QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString fp = it.next();
            const QFileInfo fi(fp);
            if (fi.absolutePath() == QDir(rootDir).absolutePath())
                continue;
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

    // ── Split files into groups (one per CPU core) ────────────────
    const int nCores = qBound(1, QThreadPool::globalInstance()->maxThreadCount(), 8);
    const int groupSize = qMax(1, (files.size() + nCores - 1) / nCores);

    QVector<QStringList> groups;
    groups.reserve(nCores);
    for (int i = 0; i < files.size(); i += groupSize)
        groups.append(files.mid(i, groupSize));

    const int nGroups = groups.size();
    qInfo() << "M3U deep scan:" << files.size() << "files in" << nGroups << "groups ("
            << nCores << "cores)";

    // ── Parallel pre-count (lightweight line counter, no readAll) ──
    // Each group counts URL lines in its files on QThreadPool.  The last
    // task to finish launches the producer-consumer pipeline.
    auto countRemaining = std::make_shared<std::atomic<int>>(nGroups);
    auto countTotal = std::make_shared<std::atomic<int>>(0);

    for (int i = 0; i < nGroups; ++i) {
        const QStringList group = groups[i];
        QtConcurrent::run([group, countRemaining, countTotal,
                           this, dbPath, groups, nGroups]() {
            const int n = countM3uLines(group);
            countTotal->fetch_add(n, std::memory_order_relaxed);

            if (--(*countRemaining) == 0) {
                const int total = countTotal->load();
                QMetaObject::invokeMethod(this, [this, dbPath, groups,
                                                 nGroups, total]() {
                    startM3uDeepScanPhase2(groups, nGroups, dbPath, total);
                }, Qt::QueuedConnection);
            }
        });
    }
}

void StreamBrowser::startM3uDeepScanPhase2(
    const QVector<QStringList> &groups,
    int nGroups,
    const QString &dbPath,
    int totalStations)
{
    if (!cache_) return;

    Q_UNUSED(nGroups);

    qInfo() << "M3U deep scan: starting producer-consumer with" << nGroups << "parser threads";

    // ── Phase 2: producer-consumer pipeline ──────────────────────
    //
    //   N parser threads (one per group)   → read M3U files, parse,
    //     build CachedStation batches, push to shared queue.
    //
    //   1 writer thread                    → pop batches from queue,
    //     write to SQLite sequentially (single connection, no lock
    //     contention).  Runs housekeeping when all parsers finish.
    //
    // This eliminates the «бешенный i/o» caused by N concurrent
    // SQLite writers thrashing the WAL lock.

    auto work = std::make_shared<M3uWork>();
    work->parsersRemaining = nGroups;
    work->owner = this;

    // Progress callback: marshal to main thread for UI updates.
    auto reportProgress = [this, totalStations](qint64 current) {
        QMetaObject::invokeMethod(this, [this, current, totalStations]() {
            statusLabel_->setText(
                tr("Scanning M3U files\u2026 %1 / %2 stations")
                .arg(QLocale().toString(current))
                .arg(QLocale().toString(static_cast<qint64>(totalStations))));
        }, Qt::QueuedConnection);
    };

    // ── Start writer thread ──────────────────────────────────────
    const auto writerFut = QtConcurrent::run([dbPath, work, reportProgress]() {
        m3uWriterThread(dbPath, work.get(), reportProgress);
    });
    Q_UNUSED(writerFut);

    // ── Start parser threads ────────────────────────────────────
    for (int i = 0; i < nGroups; ++i) {
        const QStringList group = groups[i];
        const auto parserFut = QtConcurrent::run([group, work]() {
            processM3uFileGroup(group, work.get());

            // Signal this parser is done
            if (--work->parsersRemaining == 0) {
                QMutexLocker lock(&work->mutex);
                work->cond.wakeOne();  // wake writer for final drain
            }
        });
        Q_UNUSED(parserFut);
    }
}

/** @brief Called on the main thread when the M3U deep scan pipeline completes.
 *  Updates the UI and signals the cache. */
void StreamBrowser::onM3uDeepScanDone(qint64 stationsWritten)
{
    if (!cache_) return;
    qInfo() << "M3U deep scan: done," << stationsWritten << "stations written";

    deepScanPending_ = false;
    // Force the main-thread SQLite connection to see latest data.
    // The writer already checkpointed on its own connection before
    // signalling us, but a PRAGMA on the reader connection ensures
    // any cached pages are refreshed.
    cache_->walCheckpoint();

    // refreshing_ stays true until onRefreshComplete is called, but
    // if the API fetch also finished, onRefreshComplete was already
    // called — in that case the button is already enabled and we
    // just update the tree.
    treeModel_->refresh();
    const auto st = cache_->stats();
    announce(tr("M3U scan done \u2014 %1 stations total").arg(st.totalStations));
    emit cache_->cacheUpdated();
    updateStatusText();

    // If the orchestrator already finished (refreshing_ == false), the
    // button is already enabled; otherwise onRefreshComplete will do it.
    if (!refreshing_) {
        setBusyUi(false);
        refreshBtn_->setText(tr("↻ Refresh"));
    }
}

#include "stream-browser.moc"
