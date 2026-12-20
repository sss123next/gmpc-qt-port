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
#include "station-source.h"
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
#include <QPushButton>
#include <QLabel>
#include <QMenu>
#include <QAction>
#include <QSet>
#include <QSortFilterProxyModel>
#include <QMessageBox>
#include <QApplication>
#include <QClipboard>
#include <QDirIterator>
#include <QFileInfo>
#include <QCryptographicHash>
#include <QtConcurrent>
#include <QFutureWatcher>
#include <QDebug>
#include <QThreadPool>
#include <QMutex>
#include <QWaitCondition>
#include <QQueue>
#include <QLocale>
#include <QRandomGenerator>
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
protected:
    bool lessThan(const QModelIndex &left,
                  const QModelIndex &right) const override {
        // Numeric columns: compare as integers, not strings.
        if (left.column() == StreamBrowserStationModel::kBitrate
            || left.column() == StreamBrowserStationModel::kPopularity) {
            const int lv = sourceModel()->data(left, Qt::DisplayRole).toInt();
            const int rv = sourceModel()->data(right, Qt::DisplayRole).toInt();
            return lv < rv;
        }
        return QSortFilterProxyModel::lessThan(left, right);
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

/// Answer of an online service → cache row, tagged with the service that gave it.
static CachedStation apiStationToCached(const RadioBrowserApi::RawStation &rs,
                                        const QString &service)
{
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
    s.source       = service;
    return s;
}

/// Ответ онлайн-каталога → строка снимка, с меткой того каталога.
///
/// Отдельно от apiStationToCached, а не вместо него: тот отдаёт полную строку
/// таблицы stations (с clicktrend и votes), а здесь — строка снимка, где этих
/// двух колонок нет вовсе: searchResults() поднимает их нулями.  Писать их тут
/// было бы обещанием, которое снимок не исполняет.
static CachedStation sourceStationToCached(const SourceStation &s,
                                          const QString &service)
{
    CachedStation c;
    c.stationuuid  = s.id;
    c.name         = s.name;
    c.url          = s.url;
    c.urlResolved  = s.urlResolved.isEmpty() ? s.url : s.urlResolved;
    c.homepage     = s.homepage;
    c.favicon      = s.favicon;
    c.tags         = s.tags;
    c.countrycode  = s.countrycode;
    c.language     = s.language;
    c.codec        = s.codec;
    c.bitrate      = s.bitrate;
    c.hls          = s.hls;
    c.lastcheckok  = s.lastcheckok;
    // Порядок одного каталога: clickcount у radio-browser, listeners у SomaFM.
    // Сортировка по этой колонке осмысленна внутри каталога, не между ними.
    c.clickcount   = s.popularity;
    c.source       = service;
    return c;
}

// ── Construction ─────────────────────────────────────────────────────────────

StreamBrowser::StreamBrowser(Connection *conn, MpdCommands *cmds,
                           StreamCache *cache, RadioBrowserApi *api,
                           OnlineCatalogList *catalogs,
                           LocalM3uCatalog *m3u,
                           QWidget *parent)
    : BrowserWidget(parent)
    , conn_(conn)
    , cmds_(cmds)
    , cache_(cache)
    , api_(api)
    , catalogs_(catalogs)
    , m3u_(m3u)
{
    // Две нитки: пока одна читает, вторая принимает новый заказ, не дожидаясь,
    // пока доработает тот, что уже устарел.  Больше — значит отбирать CPU у
    // писателя, а он во время обновления как раз и занят.
    stationReads_ = new QThreadPool(this);
    stationReads_->setMaxThreadCount(2);

    setupUi();

    // Индексы v3 на большой базе строятся секунды, а StreamCache::open() — на
    // GUI-потоке из MainWindow, поэтому он их оставил этой задаче.  Общий пул,
    // своё соединение; всё время сборки вкладки продолжают читать (WAL), а
    // готовый индекс план SQLite берёт на следующем prepare — перезагружать
    // дерево или таблицу не нужно, ускорение наступает само.
    if (cache_ && cache_->schemaUpgradePending()) {
        const QString path = cache_->dbPath();
        // QFuture здесь не нужен: у задачи нет продолжения, ей нечего отменять
        // и некуда сообщать о конце.
        (void)QtConcurrent::run([path]() { StreamCache::upgradeSchema(path); });
    }
}

StreamBrowser::~StreamBrowser()
{
    // Читалка может быть в разгаре — самая дорогая стоит ~300 мс, и столько же
    // вкладка переживает саму себя.  Свой пул для того и свой: clear() по
    // глобальному снял бы очередь писателей M3U-скана.
    stationReads_->clear();
    stationReads_->waitForDone();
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
        // Enter под Online — это настоящий онлайн-поиск, а набор текста под ним
        // остаётся фильтром по уже загруженному снимку: на каждое нажатие
        // клавиши слать запрос в сервисы нельзя.
        if (currentFacetKind_ == QLatin1String("online")
            || currentFacetKind_ == QLatin1String("search")) {
            const QString query = stationSearch_->text().trimmed();
            if (!query.isEmpty())
                runOnlineSearch(query);
            return;
        }
        onSearchTextChanged(stationSearch_->text());
    });
    connect(stationSearch_, &QLineEdit::textChanged, this, [this](const QString &text) {
        onSearchTextChanged(text);
    });
    toolbar->addWidget(stationSearch_, 1);

    // Второе поле режет уже загруженный снимок.  Отдельное оно потому, что
    // строка выше содержит сам запрос: резать по нему ответ — потерять половину
    // станций, чьё имя слова запроса не содержит.  Нужно ровно одному узлу.
    snapshotFilter_ = new QLineEdit(this);
    snapshotFilter_->setPlaceholderText(tr("Filter these results…"));
    snapshotFilter_->setClearButtonEnabled(true);
    snapshotFilter_->setVisible(false);
    // Как и строка запроса: Enter работает всегда, реакция на каждое нажатие
    // включается глобальной настройкой search-as-you-type (setSearchAsType).
    connect(snapshotFilter_, &QLineEdit::returnPressed, this, [this]() {
        onSnapshotFilterChanged(snapshotFilter_->text());
    });
    connect(snapshotFilter_, &QLineEdit::textChanged, this,
            &StreamBrowser::onSnapshotFilterChanged);
    toolbar->addWidget(snapshotFilter_, 1);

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
    // Сохранённый поиск хочется обновить или выкинуть, не трогая остальное
    // дерево — отсюда меню на самом узле.
    treeView_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(treeView_, &QTreeView::customContextMenuRequested,
            this, &StreamBrowser::onTreeContextMenu);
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
            // Про то, что поиск не досчитался каталога, теперь знает сам
            // ответ: адаптер radio-browser слушает этот сигнал и перекладывает
            // его в отказ по своему запросу (SourceAnswer::ok).  Здесь
            // остаётся оптовый индекс — единственное, что ходит в API мимо
            // адаптера и потому судит об отказе по общему сигналу.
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

    // Load stats on the thread pool so the GUI thread is not blocked by the
    // COUNT queries.  Show a brief placeholder while the data is in flight.
    statusLabel_->setText(tr("Loading\u2026"));

    const QString dbPath = cache_->dbPath();
    if (dbPath.isEmpty()) {
        statusLabel_->setText(tr("No cache path"));
        return;
    }

    auto *watcher = new QFutureWatcher<CacheStats>(this);
    connect(watcher, &QFutureWatcher<CacheStats>::finished, this,
            [this, watcher]() {
                const CacheStats st = watcher->result();
                watcher->deleteLater();
                statusLabel_->setText(
                    tr("%1 stations (%2 dead) | %3 genres, %4 countries, %5 languages")
                    .arg(st.totalStations).arg(st.deadStations)
                    .arg(st.facetCount[0]).arg(st.facetCount[1]).arg(st.facetCount[2]));
            });
    watcher->setFuture(QtConcurrent::run([dbPath]() {
        sqlite3 *db = openWorkerDb(dbPath);
        if (!db) return CacheStats{};
        const CacheStats st = StreamCache::stats(db);
        sqlite3_close(db);
        return st;
    }));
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
        if (currentFacetKind_ == QLatin1String("search"))
            loadSearchResults(activeSearchId_);
        else if (query.isEmpty())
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
    setStationsDirect({});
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
    const QString kind = treeModel_->facetKind(srcIdx);
    const QString value = treeModel_->facetValue(srcIdx);

    // Genres / Countries / Languages — только контейнеры: станций у самого узла
    // нет, так что таблица остаётся прежней, как и до появления Online.
    if (kind.isEmpty()) return;

    currentFacetKind_ = kind;
    currentFacetValue_ = value;
    currentFacetTotal_ = treeModel_->facetStationCount(srcIdx);

    // Под Online и под его узлом строка обещает спросить сервисы, под фасетом —
    // спросить кэш.  Обещать резать готовый снимок ей незачем: для этого есть
    // второе поле, которое появляется ровно там, где резать есть чего.
    if (kind == QLatin1String("online") || kind == QLatin1String("search"))
        stationSearch_->setPlaceholderText(tr("Search the online directories…"));
    else
        stationSearch_->setPlaceholderText(tr("Search stations…"));

    snapshotFilter_->setVisible(kind == QLatin1String("search"));
    if (kind != QLatin1String("search"))
        snapshotFilter_->clear();   // текст от чужого снимка съел бы строки этому

    const QString query = stationSearch_->text().trimmed();

    if (kind == QLatin1String("online")) {
        // Корень Online — режим, а не список станций: показывать под ним нечего,
        // пока пользователь не ввёл запрос.
        activeSearchId_ = 0;
        setStationsDirect({});
        stationProxy_->setFilterFixedString({});
        statusLabel_->setText(
            tr("Type a query and press Enter — the result is saved under Online"));
        return;
    }

    if (kind == QLatin1String("search")) {
        activeSearchId_ = treeModel_->searchId(srcIdx);
        // Снимок уже лежит в БД: поле фильтра режет его на клиенте, иначе каждое
        // нажатие клавиши стоило бы запроса в онлайн-сервис.  Ставится явно, а не
        // «как-нибудь после clear()»: при выключенном search-as-you-type сигнал
        // textChanged никуда не подключён и фильтр остался бы от прежнего узла.
        stationProxy_->setFilterFixedString(snapshotFilter_->text());
        loadSearchResults(activeSearchId_);
        return;
    }

    activeSearchId_ = 0;

    // If there's an active search query, reload with filter
    if (!query.isEmpty()) {
        reloadStationsWithFilter(query);
    } else {
        loadStationsForFacet(kind, value, currentFacetTotal_);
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

    // Под Online эта строка — сам запрос, а не фильтр: по клавишам она не режет
    // ничего (готовый снимок режет snapshotFilter_), а по Enter уходит в сервисы
    // (returnPressed в setupUi), где уже работает порядок «сначала кэш».
    if (currentFacetKind_ == QLatin1String("online")
        || currentFacetKind_ == QLatin1String("search"))
        return;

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

/** @brief Cuts the snapshot already in the table down to @p text.
 *
 *  Двигается только прокси: строки достали из SQLite, когда открывали узел, а
 *  переспрашивать сервис на каждое нажатие — и медленно, и невежливо.  Снимок
 *  при этом остаётся целым: фильтр ничего не пишет и не удаляет. */
void StreamBrowser::onSnapshotFilterChanged(const QString &text)
{
    stationProxy_->setFilterFixedString(text);
    if (activeSearchId_ > 0)
        announceSearchStatus();
}

/** @brief Re-query the cache with facet filter + name LIKE, replace station model.
 *  Called on search-text change and facet selection when a query is active.
 *
 *  Главный путь отклика на клавишу: при «искать по мере ввода» сюда ведёт каждое
 *  нажатие, а запрос фасета с именем стоит 314 мс на базе в 1.3 млн станций — в
 *  GUI-потоке это очередь из Freeze'ов на слово.  Отсюда readStationsAsync();
 *  ответ, для которого поле успели переписать, выбрасывается по поколению. */
void StreamBrowser::reloadStationsWithFilter(const QString &query)
{
    if (!cache_ || !cache_->isOpen() || query.isEmpty()) return;
    if (currentFacetKind_.isEmpty() || currentFacetValue_.isEmpty()) return;

    // kind/value пишутся в запрос копией: к ответу currentFacet* могут уйти на
    // другой узел, а подпись обязана описывать те строки, что легли в таблицу.
    const QString kind = currentFacetKind_;
    const QString value = currentFacetValue_;
    readStationsAsync(
        [kind, value, query](sqlite3 *db) {
            return StreamCache::searchStations(db, kind, value, query,
                                               kStreamStationQueryLimit, 0);
        },
        [this, kind, value](const QVector<CachedStation> &rows) {
            stationModel_->setStations(rows);
            statusLabel_->setText(
                tr("Search in %1: %2 — %3 matching stations")
                .arg(kind).arg(value).arg(rows.size()));

            // Clear the proxy filter — stationModel already has only matching items.
            stationProxy_->setFilterFixedString({});
        });
}

// ══════════════════════════════════════════════════════════════════════════════
// ── Online search (the Online branch) ────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

void StreamBrowser::runOnlineSearch(const QString &query,
                                    std::function<void(bool, int)> done,
                                    SearchMode mode)
{
    const QString want = query.trimmed();
    if (want.isEmpty()) {
        if (done) done(false, 0);
        return;
    }
    if (!cache_ || !cache_->isOpen()) {
        statusLabel_->setText(tr("No cache — cannot store an online search"));
        if (done) done(false, 0);
        return;
    }

    // Тот же текст уже спрашивали — снимок лежит в SQLite, и платить за него
    // запросом незачем: с ответом до 10000 строк это самый дорогой запрос в
    // модуле.  В сеть ходят по ⟳ над узлом и по «Update all» (SearchMode::Network).
    // Проверяется до onlineSearching_: поднято читается из локальной базы, а
    // чужой поиск в этот момент мешает ровно столько же, сколько чтение.
    if (mode == SearchMode::CacheFirst) {
        const int known = cache_->searchIdFor(want);
        if (known > 0) {
            if (!treeModel_->indexForSearchId(known).isValid())
                treeModel_->reloadSearches();  // база помнит узел, а модель — ещё нет
            // Подпись «это прошлый ответ, а не свежий» относится к следующему
            // заказу снимка, а заказать его может и selectSearchNode() — через
            // onFacetSelected.  Заметка живёт ровно до этих двух строк:
            // loadSearchResults() забирает её себе, и пережить свой заказ не
            // может.  Число строк подставляет уже продолжение читалки.
            snapshotKeptQuery_ = want;
            const bool selected = selectSearchNode(known);
            if (!selected)
                loadSearchResults(known);      // узел под фильтром дерева — просто показываем
            snapshotKeptQuery_.clear();
            if (selected && activeSearchId_ == known) {
                // Узел был выбран и раньше: currentChanged не родился, читалки
                // не было — строки в таблице лежат те самые, а сказать «это
                // прошлый ответ» больше некому.
                announce(keptSnapshotText(want, activeSearchTotal_), 9000);
            }
            if (done) done(true, known);
            return;
        }
    }

    if (onlineSearching_) {
        // Очередь API считает ответом на каждый запрос; второй поиск поверх
        // первого перемешал бы их результаты в один снимок.
        statusLabel_->setText(tr("A search is already running"));
        if (done) done(false, 0);
        return;
    }

    struct SearchCtx {
        QVector<CachedStation> merged;
        QSet<QString> seen;   ///< дедуп по URL: один поток из двух каталогов — одна строка
        int pending = 0;
        int answered = 0;
        /// Из ответивших — те, что ответили отказом.  Снимок пишется, если
        /// хоть один каталог ответил по-настоящему.
        int silent = 0;
        /// Разосланы ли вопросы всем каталогам.  Отказ каталог вправе доставить
        /// синхронно (снимок пропущен или испорчен), и без этого флага первый же
        /// такой отказ решил бы, что ответы собраны: снимок из половины, а
        /// остальные дописывались бы в уже закрытый запрос.
        bool dispatched = false;
    };
    auto ctx = std::make_shared<SearchCtx>();

    auto finish = [this, want, done](const QVector<CachedStation> &rows,
                                     bool anyAnswered) {
        onlineSearching_ = false;
        if (!anyAnswered) {
            // Ни один сервис не ответил.  Старый снимок остаётся как лежал, узел
            // в дерево не добавляется — иначе «обновилось» выглядит успешнее,
            // чем было на самом деле.
            announce(tr("Online search failed — no service answered"), 8000);
            if (done) done(false, 0);
            return;
        }
        if (rows.isEmpty()) {
            // Пустого узла раньше не было — заводить его незачем.  Был — снимок
            // всё равно перечитали, значит показать «0» честнее, чем вчерашние
            // строки под запросом, который больше ничего не даёт.
            const int known = cache_->searchIdFor(want);
            if (known > 0) {
                cache_->saveSearch(want, QStringLiteral("all"), {});
                treeModel_->reloadSearches();
                if (activeSearchId_ == known) {
                    activeSearchTotal_ = 0;
                    snapshotFilter_->clear();
                    setStationsDirect({});
                    stationProxy_->setFilterFixedString({});
                }
            }
            statusLabel_->setText(tr("No results for \u201c%1\u201d").arg(want));
            if (done) done(false, known);
            return;
        }

        const auto id = cache_->saveSearch(want, QStringLiteral("all"), rows);
        treeModel_->reloadSearches();
        if (!id) {
            statusLabel_->setText(tr("Could not store the search results"));
            if (done) done(false, 0);
            return;
        }
        activeSearchId_ = *id;
        activeSearchTotal_ = rows.size();
        // Новый ответ — новый снимок: фильтр, оставшийся от прежнего, вырезал бы
        // из него строки, которых он не касается.  Прокси обнуляется явно: при
        // выключенном search-as-you-type clear() сигнал не раздаёт.
        snapshotFilter_->clear();
        stationProxy_->setFilterFixedString({});
        setStationsDirect(rows);
        statusLabel_->setText(
            tr("Online: %1 — %2 stations").arg(want).arg(rows.size()));
        selectSearchNode(*id);
        if (done) done(true, *id);
    };

    onlineSearching_ = true;
    statusLabel_->setText(tr("Searching \u201c%1\u201d\u2026").arg(want));

    // Вопросы уходят каждому включённому каталогу, и этот цикл не знает, кто в
    // нём стоит: добавленный в реестр каталог участвует в поиске сам, без
    // правки здесь одной строчки.  Порядок — порядок реестра; при равной
    // популярности он решает, чья строка в снимке окажется выше.
    const QVector<StationSource *> toAsk =
        catalogs_ ? catalogs_->enabled() : QVector<StationSource *>{};
    for (StationSource *src : toAsk) {
        if (!src)
            continue;
        const QString service = QString::fromLatin1(src->serviceName());
        ++ctx->pending;
        src->search(want, [this, ctx, finish, service](const SourceAnswer &answer) {
            for (const SourceStation &s : answer.stations) {
                const QString key = s.url.isEmpty() ? s.id : s.url;
                if (key.isEmpty() || ctx->seen.contains(key))
                    continue;
                ctx->seen.insert(key);
                ctx->merged.append(sourceStationToCached(s, service));
            }
            // «Каталог жив и ничего не нашёл» от «каталог не ответил» отличается
            // самим ответом: пустой список от живого — законная половина
            // снимка, отказ — новость, которую нельзя выдать за пустой результат.
            if (!answer.ok) {
                ++ctx->silent;
                qWarning().noquote() << QStringLiteral("streams search %1: %2")
                                        .arg(service, answer.error);
            }
            ++ctx->answered;
            if (!ctx->dispatched || ctx->answered < ctx->pending)
                return;
            // Снимок пишется, если ответил хоть кто-то: один живой каталог из
            // трёх — результат, а не провал.  Пока каталог был один, выбор был
            // другой: не ответил единственный — не писалось ничего.
            finish(ctx->merged, ctx->answered > ctx->silent);
        });
    }
    ctx->dispatched = true;

    if (ctx->pending == 0) {
        // Не «сервисы молчат», а «спрашивать некого»: их выключили в настройках
        // либо этот запуск вовсе пришёл без каталогов.  Сваливать это на сеть
        // значило бы послать пользователя не туда.
        onlineSearching_ = false;
        statusLabel_->setText(tr("No online catalog is switched on — check Streams "
                                 "in Preferences"));
        if (done) done(false, 0);
        return;
    }
    // Каталоги, ответившие синхронно, упустили бы finish выше: сравнение
    // произошло до того, как мы разослали вопросы остальным.
    if (ctx->answered >= ctx->pending)
        finish(ctx->merged, ctx->answered > ctx->silent);
}

QString StreamBrowser::savedSearchQuery(int searchId) const
{
    if (!cache_ || !cache_->isOpen() || searchId <= 0)
        return {};
    for (const SavedSearch &s : cache_->listSearches()) {
        if (s.id == searchId)
            return s.query;
    }
    return {};
}

/** @brief Подпись снимка, поднятого из базы: это прошлый ответ, а не свежий.
 *
 *  Отдельной функцией, потому что сказать её должны два места: продолжение
 *  читалки (снимок только что подняли) и runOnlineSearch, где узел был выбран
 *  и раньше — читалки не было, и сообщить об этом больше некому. */
QString StreamBrowser::keptSnapshotText(const QString &query, int rows)
{
    return tr("\u201c%1\u201d — %2 stations, kept from the last update. "
              "Choose \u21bb Update over the node to ask the services again")
        .arg(query).arg(rows);
}

void StreamBrowser::loadSearchResults(int searchId)
{
    activeSearchId_ = searchId;
    // Заметка забирается здесь, а не в продолжении: между заказом и ответом
    // окно успевает запросить другой снимок, и тогда подпись уехала бы не туда.
    const QString keptQuery = snapshotKeptQuery_;
    snapshotKeptQuery_.clear();

    if (!cache_ || !cache_->isOpen() || searchId <= 0) {
        activeSearchTotal_ = 0;
        setStationsDirect({});
        return;
    }

    // Снимок — самая большая из читалок (58 мс на 20000 строк), и она же
    // единственная, где ответ обязан сообразоваться не только с поколением
    // заказа, но и с тем, какой узел выбран сейчас: activeSearchId_ меняют и
    // мимо очереди (сетевой поиск пишет таблицу прямо из ответа сервиса).
    readStationsAsync(
        [searchId](sqlite3 *db) {
            return StreamCache::searchResults(db, searchId);
        },
        [this, searchId, keptQuery](const QVector<CachedStation> &rows) {
            if (activeSearchId_ != searchId)
                return;
            activeSearchTotal_ = rows.size();
            stationModel_->setStations(rows);
            if (!keptQuery.isEmpty())
                announce(keptSnapshotText(keptQuery, rows.size()), 9000);
            else
                announceSearchStatus();
        });
}

/** @brief Status line for the snapshot the table is showing: «n of m».
 *
 *  Знаменатель берётся из последнего прочитанного снимка, числитель — из
 *  прокси.  Перечитывать базу ради строки состояния означало бы поднимать
 *  10000 строк на каждую букву, набранную в поле фильтра. */
void StreamBrowser::announceSearchStatus()
{
    const QString want = savedSearchQuery(activeSearchId_);
    const int shown = stationProxy_->rowCount({});
    statusLabel_->setText(want.isEmpty()
        ? tr("Saved search — %1 stations").arg(shown)
        : (shown < activeSearchTotal_
              ? tr("Online: %1 — %2 of %3 stations")
                    .arg(want).arg(shown).arg(activeSearchTotal_)
              : tr("Online: %1 — %2 stations").arg(want).arg(shown)));
}

void StreamBrowser::refreshSearch(int searchId)
{
    const QString want = savedSearchQuery(searchId);
    if (want.isEmpty()) {
        statusLabel_->setText(tr("That saved search is gone"));
        treeModel_->reloadSearches();
        return;
    }
    // ⟳ над узлом — это и есть «спроси снова»: лежать в кэше здесь не аргумент.
    runOnlineSearch(want, {}, SearchMode::Network);
}

void StreamBrowser::refreshAllSearches()
{
    if (!cache_ || !cache_->isOpen())
        return;
    if (onlineSearching_ || !searchQueue_.isEmpty()) {
        statusLabel_->setText(tr("Saved searches are already being updated"));
        return;
    }
    for (const SavedSearch &s : cache_->listSearches())
        searchQueue_.append(s.id);
    if (searchQueue_.isEmpty()) {
        statusLabel_->setText(tr("No saved searches to update"));
        return;
    }

    // По одному и по очереди: параллельные обновления дрались бы за снимок, а
    // пауза между запросами уже лежит в радиусе действия очереди API.
    auto next = std::make_shared<std::function<void()>>();
    *next = [this, next]() {
        if (searchQueue_.isEmpty()) {
            announce(tr("Saved searches updated"), 4000);
            return;
        }
        const int id = searchQueue_.takeFirst();
        const QString want = savedSearchQuery(id);
        statusLabel_->setText(
            tr("Updating saved searches… %1 left").arg(searchQueue_.size() + 1));
        if (want.isEmpty()) {
            (*next)();   // узел успели удалить — идём дальше, цепочка не встанет
            return;
        }
        // Неудача одного запроса не останавливает остальные: done() зовётся и
        // когда сервис не ответил.  Network, а не кэш: «Update all» и значит
        // «переспроси», иначе цепочка молча перечитала бы старые снимки.
        runOnlineSearch(want, [next](bool, int) { (*next)(); },
                        SearchMode::Network);
    };
    (*next)();
}

void StreamBrowser::removeSearch(int searchId)
{
    if (!cache_ || searchId <= 0)
        return;
    if (!cache_->deleteSearch(searchId)) {
        statusLabel_->setText(tr("That saved search is gone"));
    } else if (activeSearchId_ == searchId) {
        activeSearchId_ = 0;
        currentFacetKind_.clear();
        currentFacetValue_.clear();
        setStationsDirect({});
        stationProxy_->setFilterFixedString({});
        statusLabel_->setText(tr("Saved search removed"));
    } else {
        statusLabel_->setText(tr("Saved search removed"));
    }
    treeModel_->reloadSearches();
}

bool StreamBrowser::selectSearchNode(int searchId)
{
    const QModelIndex src = treeModel_->indexForSearchId(searchId);
    if (!src.isValid())
        return false;
    const QModelIndex proxy = treeProxy_->mapFromSource(src);
    if (!proxy.isValid())
        return false;   // фильтр дерева сейчас режет этот узел — показывать нечего
    treeView_->expand(treeProxy_->mapFromSource(treeModel_->index(0, 0)));
    treeView_->setCurrentIndex(proxy);
    treeView_->scrollTo(proxy);
    // Узел был выбран и раньше — currentChanged не родится, но его снимок в
    // таблице уже лежит, так что на этот true можно положиться.
    return true;
}

void StreamBrowser::onTreeContextMenu(const QPoint &pos)
{
    const QModelIndex proxy = treeView_->indexAt(pos);
    if (!proxy.isValid())
        return;
    const QModelIndex src = treeProxy_->mapToSource(proxy);
    const QString kind = treeModel_->facetKind(src);

    QMenu menu(treeView_);
    QAction *choose = nullptr;
    QAction *remove = nullptr;
    QAction *all = nullptr;

    if (kind == QLatin1String("search")) {
        choose = menu.addAction(tr("\u21bb Update"));
        remove = menu.addAction(tr("\u2715 Delete"));
    } else if (kind == QLatin1String("online")) {
        all = menu.addAction(tr("\u21bb Update all"));
    } else {
        return;   // фасеты меню не просят
    }

    QAction *picked = menu.exec(treeView_->viewport()->mapToGlobal(pos));
    if (!picked)
        return;
    if (picked == choose)
        refreshSearch(treeModel_->searchId(src));
    else if (picked == remove)
        removeSearch(treeModel_->searchId(src));
    else if (picked == all)
        refreshAllSearches();
}

void StreamBrowser::setSearchAsType(bool on)
{
    // searchTextChangedConn_ was set in setupUi(); disconnect/reconnect
    // to toggle live filtering.  returnPressed always works regardless.
    // Обе строки подчиняются одной настройке: «искать по мере ввода» — это про
    // ввод, а не про то, какая из двух полей сейчас на виду.
    disconnect(stationSearch_, &QLineEdit::textChanged, this, nullptr);
    disconnect(snapshotFilter_, &QLineEdit::textChanged, this, nullptr);
    if (on) {
        connect(stationSearch_, &QLineEdit::textChanged, this, [this](const QString &text) {
            onSearchTextChanged(text);
        });
        connect(snapshotFilter_, &QLineEdit::textChanged, this,
                &StreamBrowser::onSnapshotFilterChanged);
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
    static const OnlineCatalogList kNone;
    addStreamRefreshChecks(*runner, catalogs_ ? *catalogs_ : kNone, m3u_);
    connect(runner, &PreflightRunner::finished, this, [this, runner]() {
        // Отчёт уходит на вкладку Services до решения о продолжении: отказ
        // тоже новость, и её должно быть видно, даже когда обновление не
        // началось.
        emit preflightFinished(runner->report().findings());
        confirmRefresh(runner->report());
        runner->deleteLater();
    });
    refreshBtn_->setText(tr("\u22ef Checking\u2026"));
    runner->start();
}

namespace {

/// Имена источников, попадающих под @p pred — для строк «пропущено: …».
template <typename Pred>
QStringList gateNames(const QVector<M3uSourceGate> &gates, Pred pred)
{
    QStringList out;
    for (const M3uSourceGate &g : gates)
        if (pred(g))
            out << g.clone.name;
    return out;
}

} // namespace

void StreamBrowser::confirmRefresh(const PreflightReport &report)
{
    refreshBtn_->setText(tr("\u21bb Refresh"));
    if (refreshing_)
        return;

    // Политика «отказ по источнику, не по всему»: источник в Ok или Degraded
    // идёт в дело, Fatal — вычёркивается.  Degraded для M3U — это «репозиторий
    // недоступен, зато клон лежит на диске»: сканируем то, что есть, и вторично
    // в сеть не лезем.
    const auto apiVerdict = report.verdictOf(radioBrowserCheckName());
    const auto gitVerdict = report.verdictOf(kCheckGit);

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

    // То же решение, только по каждому репозиторию каталога.
    m3uGates_.clear();
    if (m3u_) {
        for (const LocalM3uCatalog::Clone &c : m3u_->clones()) {
            const auto verdict = report.verdictOf(m3uRepoCheckName(c.name));
            M3uSourceGate gate;
            gate.clone = c;
            // Сканировать есть что, когда клон уже лежит на диске: git нужен
            // только чтобы подтянуть его, а не чтобы прочитать.  Без клона
            // источник живёт ровно до недоступности репозитория — клонять нечем.
            gate.scan = m3u_->isCloned(c)
                        || (verdict != PreflightVerdict::Fatal
                            && verdict != PreflightVerdict::Skipped);
            // Подтягивание из GitHub — только когда репозиторий отвечал.  При
            // Degraded он как раз не отвечал: обещать в диалоге «сканируем, как
            // лежит», и всё равно лезть за свежаком значит врать дважды и ждать
            // тайм-аут вдвойне.
            gate.git = gitVerdict == PreflightVerdict::Ok
                       && verdict == PreflightVerdict::Ok;
            m3uGates_.append(gate);
        }
    }

    const QStringList problems = report.problemLines();
    const QStringList scannable =
        gateNames(m3uGates_, [](const M3uSourceGate &g) { return g.scan; });
    const QStringList stale =
        gateNames(m3uGates_, [](const M3uSourceGate &g) { return g.scan && !g.git; });
    // Клоны, которых нет и которые собираемся клонировать: об объёме загрузки
    // надо сказать до согласия, а не после — гигабайты не качаются молча.
    QStringList missing;
    int toClone = 0;
    for (const M3uSourceGate &g : m3uGates_) {
        if (g.scan && g.git && m3u_ && !m3u_->isCloned(g.clone)) {
            missing << g.clone.name;
            ++toClone;
        }
    }

    // Нет решительно нечего обновлять — предлагать нечего.
    if (!apiAllowed_ && scannable.isEmpty()) {
        QMessageBox::warning(this, tr("Refresh Stream Database"),
                             tr("Nothing can be refreshed:\n\n%1")
                                 .arg(problems.join(QStringLiteral("\n"))));
        return;
    }

    QString msg;
    if (!problems.isEmpty()) {
        // Часть источников лежит — говорим о этом в том же окне, где просим
        // согласие: одно решение вместо двух, и видно, от чего отказываемся.
        msg = tr("Some sources are unavailable:\n\n%1\n\n").arg(problems.join(QStringLiteral("\n")));
        if (apiAllowed_ && !scannable.isEmpty())
            msg += tr("Refreshing anyway will still fetch the radio-browser index\n"
                      "and re-scan the M3U files.");
        else if (apiAllowed_)
            msg += tr("Refreshing anyway will still fetch the radio-browser index.");
        else
            msg += tr("Refreshing anyway will re-scan the local M3U catalog only.");
    } else {
        // Про оптовый индекс стоит сказать прямо: каталогов в поиске теперь
        // несколько, а обновляется оптом один — у остальных нет индекса,
        // отдаваемого целиком, и они отвечают на сами запросы.
        msg = tr("Refresh will re-fetch all stations and facets from\n"
                 "radio-browser.info — the one catalog with a bulk index —\n"
                 "and re-scan local M3U files.\n\n"
                 "The other online catalogs are asked when you search them.\n"
                 "Existing data will be replaced.");
    }
    // Предупреждение о размере нужно обоим ответам: разрешённый реестром
    // источник будет клонирован по этому «да» — в какой бы ветке он ни спрашивался.
    if (!missing.isEmpty())
        msg += tr("\n\nThe M3U catalog is missing for %1. Cloning it into\n%2\n"
                  "downloads about 2.4 GB and takes several minutes.")
                   .arg(missing.join(QStringLiteral(", ")), m3uBaseDir());
    msg += tr("\n\nContinue?");

    const auto btn = QMessageBox::question(
        this, tr("Refresh Stream Database"), msg,
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (btn != QMessageBox::Yes)
        return;

    if (toClone > 0) {
        // Скачивание спрашивается отдельно и после «да»: согласия на гигабайты
        // в общем «обновить?» нет, а отказ качать не отменяет обновления — то,
        // что уже лежит, сканируется в любом случае.
        const auto cloneBtn = QMessageBox::question(
            this, tr("Refresh Stream Database"),
            tr("Download the M3U catalog for %1?\n\n"
               "It is not on disk yet; cloning it into\n%2\n"
               "downloads about %3 GB and takes several minutes.")
                .arg(missing.join(QStringLiteral(", ")),
                     m3uBaseDir(),
                     QString::number(toClone * 2.4, 'f', 1)),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        const bool want = cloneBtn == QMessageBox::Yes;
        for (M3uSourceGate &g : m3uGates_)
            g.download = want;
        if (!want)
            announce(tr("M3U catalogs will not be downloaded — scanning what is on disk"),
                     8000);
    }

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
    const QStringList unscannable =
        gateNames(m3uGates_, [](const M3uSourceGate &g) { return !g.scan; });
    if (!unscannable.isEmpty())
        skipped << tr("M3U catalog (%1)").arg(unscannable.join(QStringLiteral(", ")));
    else if (!stale.isEmpty())
        skipped << tr("M3U update (%1)").arg(stale.join(QStringLiteral(", ")));
    announce(skipped.isEmpty() ? tr("Refreshing stream database…")
        : tr("Refreshing stream database… skipped: %1").arg(skipped.join(QStringLiteral(", "))));

    refreshCacheFromAllSources();
}

QString StreamBrowser::m3uBaseDir() const
{
    // The directory the clones live in — what cloneAsync would use if left alone.
    return m3u_ && !m3u_->baseDir().isEmpty()
        ? m3u_->baseDir() : LocalM3uCatalog::defaultBaseDir();
}

void StreamBrowser::onClearClicked()
{
    if (!cache_) return;

    const auto btn = QMessageBox::question(
        this, tr("Clear Stream Database"),
        tr("Delete all cached stations, facets, metadata, and saved online "
           "searches?\nStations will be re-fetched on the next refresh; saved "
           "searches will not."),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

    if (btn != QMessageBox::Yes)
        return;

    // Show clearing state before the background thread starts.
    setStationsDirect({});
    // clearAll() роняет и таблицу поисков: узлы, которые дерево пока показывает,
    // уже ничего не держат.
    activeSearchId_ = 0;
    searchQueue_.clear();
    currentFacetKind_.clear();
    currentFacetValue_.clear();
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
        // Load dead station count asynchronously — stats access is a SQLite read.
        QtConcurrent::run([this]() -> int {
            return cache_ ? cache_->stats().deadStations : 0;
        }).then(this, [this, checked, total](int dead) {
            statusLabel_->setText(
                tr("Checked %1 of %2 stations — %3 dead in cache")
                    .arg(checked).arg(total).arg(dead));
        });
    }
    QTimer::singleShot(8000, this, [this]() { updateStatusText(); });
}

// ── Private helpers ─────────────────────────────────────────────────────────

// ══════════════════════════════════════════════════════════════════════════════
// ── Фоновые читалки списка станций ───────────────────────────────────────────
// ══════════════════════════════════════════════════════════════════════════════

/** @brief Читает список станций вне GUI-потока (см. объявление в заголовке).
 *
 *  Соединение открывается под каждую читалку, а не держится общим: на файле в
 *  808 МБ это 0.24 мс (замер), зато у читалки нет состояния, переживающего
 *  вкладку, и две нитки пула не делят один handle.  Прагмы — те же, что у
 *  писателей этого файла, а WAL пускает читателя рядом с писателем.
 *
 *  Отмена — поколением, а не sqlite3_interrupt(): прерванный запрос всё равно
 *  ответил бы SQLITE_INTERRUPTED в нитке, которая сама никуда не торопится, а
 *  эффект один и тот же — ответ не показан.  Тем же способом проверяется и
 *  задача, которая ждала свободной нитки: бросить её до первого шага дешевле,
 *  чем читать 5000 строк в пустоту. */
void StreamBrowser::readStationsAsync(std::function<QVector<CachedStation>(struct sqlite3 *)> query,
                                      std::function<void(const QVector<CachedStation> &)> apply)
{
    if (!cache_ || !cache_->isOpen())
        return;
    const QString path = cache_->dbPath();
    if (path.isEmpty())
        return;

    const quint64 seq = stationReadSeq_.fetch_add(1, std::memory_order_relaxed) + 1;

    // Watcher — ребёнок вкладки: вместе с ней он теряет и своё соединение с
    // будущим, и продолжение, так что apply() не придёт в уничтоженное окно.
    auto *watcher = new QFutureWatcher<QVector<CachedStation>>(this);
    connect(watcher, &QFutureWatcher<QVector<CachedStation>>::finished, this,
            [this, watcher, seq, apply]() {
                watcher->deleteLater();
                if (stationReadSeq_.load(std::memory_order_relaxed) != seq)
                    return;   // тем временем заказали более свежее
                apply(watcher->result());
            });

    watcher->setFuture(QtConcurrent::run(stationReads_, [this, path, seq, query]() {
        if (stationReadSeq_.load(std::memory_order_relaxed) != seq)
            return QVector<CachedStation>{};
        sqlite3 *db = openWorkerDb(path);
        if (!db)
            return QVector<CachedStation>{};
        QVector<CachedStation> rows = query(db);
        sqlite3_close(db);
        return rows;
    }));
}

void StreamBrowser::setStationsDirect(const QVector<CachedStation> &rows)
{
    // Раз строки кладёт не читалка, любой её ответ в пути устарел: без этого
    // он прилетит позже и зальёт станции поверх пустой таблицы или чужого
    // снимка (корень Online, ответ сетевого поиска, удалённый узел).
    dropStationReads();
    stationModel_->setStations(rows);
}

void StreamBrowser::loadStationsForFacet(const QString &kind, const QString &value,
                                        int totalCount)
{
    if (!cache_ || !cache_->isOpen()) return;

    // Большому фасету нужен снимок, а не верхушка: top-N по clickcount всегда
    // смещён — у станций из M3U clickcount нулевой у всех, и наверх лезут
    // единицы из API.  Раньше снимок делался порядком по stationuuid как по
    // «≈ случайному» ключу; такой обход нельзя обрезать LIMIT'ом, и без фасета
    // он стоит 500 мс против 78 мс у окна OFFSET (а с индексом по uuid план
    // вообще скатывался к 2.6 с).  Окно поверх обычного порядка по clickcount
    // даёт тот же разброс и стоит 18 мс на стране, 78 мс без фасета, 296 мс на
    // жанре — CSV-фильтру индекс не подвластен, он задаёт лишь порядок обхода.
    const bool sampled = totalCount > kStreamStationQueryLimit;
    int offset = 0;
    if (sampled)
        offset = QRandomGenerator::global()->bounded(
            totalCount - kStreamStationQueryLimit + 1);

    readStationsAsync(
        [kind, value, offset, sampled](sqlite3 *db) {
            auto rows = StreamCache::stations(db, kind, value,
                                              kStreamStationQueryLimit, offset);
            if (rows.isEmpty() && sampled) {
                // stationcount из таблицы facets — число, пережившее последнее
                // обновление, а станции за это время могли умереть или уйти под
                // purge.  Окно за концом выборки отвечает пустотой — тогда в
                // начало.  Обе попытки в одной задаче: вторая на GUI-потоке
                // означала бы, что вкладка ждёт её столько же, сколько первой.
                rows = StreamCache::stations(db, kind, value,
                                             kStreamStationQueryLimit, 0);
            }
            return rows;
        },
        [this, kind, value, totalCount](const QVector<CachedStation> &rows) {
            stationModel_->setStations(rows);
            if (totalCount > kStreamStationQueryLimit) {
                statusLabel_->setText(
                    tr("%1: %2 — showing %3 of %4 stations (random sample)")
                    .arg(kind).arg(value).arg(rows.size()).arg(totalCount));
            } else {
                statusLabel_->setText(
                    tr("%1: %2 — %3 stations")
                    .arg(kind).arg(value).arg(rows.size()));
            }
        });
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
            for (const auto &rs : *collected)
                batch.append(apiStationToCached(rs, QLatin1String(kServiceRadioBrowser)));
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

    // ── M3U: git first for every source the pre-flight allowed (nothing else
    // in the app ever created those clones), then one parse wave over all of
    // them.  startM3uSources owns the whole M3U slot of the task counter. ────
    if (m3u_) {
        startM3uSources(onTaskDone);
        return;
    }

    startM3uScan({}, onTaskDone);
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
    if (m3u_ && !m3uGates_.isEmpty()) {
        const QStringList unscannable =
            gateNames(m3uGates_, [](const M3uSourceGate &g) { return !g.scan; });
        if (!unscannable.isEmpty()) {
            caveat += tr(" \u00b7 M3U skipped (%1)").arg(unscannable.join(QStringLiteral(", ")));
        } else {
            const QStringList stale =
                gateNames(m3uGates_, [](const M3uSourceGate &g) { return !g.git; });
            if (!stale.isEmpty())
                caveat += tr(" \u00b7 M3U not updated (%1)").arg(stale.join(QStringLiteral(", ")));
        }
    }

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
            // No deep scan: do housekeeping and load stats in background,
            // then update UI.
            const QString path = cache_->dbPath();
            QtConcurrent::run([path]() -> CacheStats {
                sqlite3 *db = openWorkerDb(path);
                if (!db) return {};
                StreamCache::walCheckpoint(db);
                StreamCache::recountFacets(db);
                const CacheStats st = StreamCache::stats(db);
                sqlite3_close(db);
                return st;
            }).then(this, [this, caveat](const CacheStats &st) {
                if (!cache_) return;
                treeModel_->refresh();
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
// ── M3U: sources — git per repository, then one parse wave over all of them ─
// ══════════════════════════════════════════════════════════════════════════════

/** @brief Bring every M3U repository the pre-flight allowed up to date.
 *
 *  One at a time, on purpose: a single LocalM3uCatalog reports the clone
 *  progress of whichever git is running, and three 2.4 GB downloads arriving at
 *  once would report as mush — to say nothing of the bandwidth they'd fight
 *  over.  A repository that fails costs only itself: whatever lies on disk is
 *  still scanned by startM3uScan(), which decides per source by HEAD.
 *
 *  Calls @p onTaskDone exactly once — this whole walk is one refresh task.
 */
void StreamBrowser::startM3uSources(std::function<void()> onTaskDone)
{
    struct Walk {
        QVector<LocalM3uCatalog::Clone> git;   ///< remotes that answered
        QVector<LocalM3uCatalog::Clone> scan;  ///< something to read from disk
        int i = 0;
    };
    auto walk = std::make_shared<Walk>();
    QStringList declined;
    for (const M3uSourceGate &g : m3uGates_) {
        if (g.scan)
            walk->scan.append(g.clone);
        if (!g.git)
            continue;
        // Качать — только по отдельному согласию, и спрашивается оно ровно там,
        // где клона ещё нет: подтягивание того, что лежит, никуда не денется.
        if (m3u_->isCloned(g.clone) || g.download)
            walk->git.append(g.clone);
        else
            declined << g.clone.name;
    }

    // Repositories that lie on disk but did not answer are scanned as they
    // stand.  Say so once for the lot: a refresh that never reached the network
    // must not look like one that did.
    const QStringList staleOnDisk = gateNames(m3uGates_,
        [](const M3uSourceGate &g) { return g.scan && !g.git; });
    if (!staleOnDisk.isEmpty())
        announce(tr("M3U catalog (%1) not updated — scanning what is on disk")
                     .arg(staleOnDisk.join(QStringLiteral(", "))));
    if (!declined.isEmpty())
        announce(tr("M3U catalog (%1) not downloaded — cloning was declined")
                     .arg(declined.join(QStringLiteral(", "))));

    auto step = std::make_shared<std::function<void()>>();
    *step = [this, walk, step, onTaskDone]() {
        if (walk->i >= walk->git.size()) {
            startM3uScan(walk->scan, onTaskDone);
            return;
        }

        const LocalM3uCatalog::Clone c = walk->git[walk->i];
        ++(walk->i);

        const bool present = m3u_->isCloned(c);
        if (present)
            statusLabel_->setText(tr("Updating the %1 catalog…").arg(c.name));
        else
            announce(tr("Cloning the %1 catalog…").arg(c.name));

        const auto after = [this, step, c](bool ok, const QString &msg) {
            if (!ok)
                announce(tr("%1 catalog: git failed — %2").arg(c.name, msg), 10000);
            else if (!m3u_->isCloned(c))
                // A pull in a directory that is not a working tree — an
                // interrupted clone leaves exactly that — reports success and
                // changes nothing.  Say so instead of claiming an update.
                announce(tr("%1 catalog is not a working tree — will re-clone next time")
                             .arg(c.name), 10000);
            (*step)();
        };
        if (present)
            m3u_->pullAsync(c, after);
        else
            m3u_->cloneAsync(c, after);
    };

    (*step)();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── M3U: Phase 1 — root genre files of every source that moved ──────────────
// ══════════════════════════════════════════════════════════════════════════════

void StreamBrowser::startM3uScan(const QVector<LocalM3uCatalog::Clone> &clones,
                                 std::function<void()> onTaskDone)
{
    if (!m3u_ || !cache_ || clones.isEmpty()) {
        if (onTaskDone) onTaskDone();
        return;
    }

    // ── Per-source git HEAD check ──────────────────────────────────
    // A repository whose HEAD had not moved since its last parse has nothing
    // new to offer, and with three of them that is the usual case; re-parsing
    // 1.2M playlist lines for nothing made a refresh twice as long as the
    // network part of it.  An unknown HEAD (no git, no clone) parses.
    QVector<LocalM3uCatalog::Clone> changed;
    for (const LocalM3uCatalog::Clone &c : clones) {
        const QString head = m3u_->headHash(c);
        if (!head.isEmpty() && head == cache_->meta(m3uHeadHashKey(c.name))
            && cache_->hasData()) {
            qInfo() << "M3U:" << c.name << "git HEAD unchanged — not re-parsed";
            continue;
        }
        if (head.isEmpty())
            qInfo() << "M3U:" << c.name << "git HEAD unknown — parsing";
        changed.append(c);
        pendingHeadHash_.insert(c.name, head);
    }

    if (changed.isEmpty()) {
        if (onTaskDone) onTaskDone();
        return;
    }
    qInfo() << "M3U: re-parsing" << changed.size() << "of" << clones.size() << "source(s)";

    // ── Phase 1: root genre files (~16 ms each, main thread) ───────
    // The only pass that knows genres: below the root the playlists are named
    // after countries and languages, not after what they sound like.
    statusLabel_->setText(tr("Parsing genre files…"));
    QVector<CachedStation> batch;
    for (const LocalM3uCatalog::Clone &c : changed) {
        M3uParseResult res = m3u_->scanRootGenreFiles(c);
        qInfo() << "M3U:" << c.name << "root genre files ->"
                << res.stations.size() << "stations";
        batch.reserve(batch.size() + res.stations.size());
        for (const RawStation &rs : res.stations)
            batch.append(rawToCached(rs));
    }

    // Write to SQLite and start deep scan on background thread.  The HEADs are
    // deliberately NOT recorded here: they go in only when the deep scan has
    // finished, or a quit mid-scan would leave the next refresh believing the
    // catalog is fully parsed when it holds nothing but the root files.
    const QString dbPath = cache_->dbPath();
    QtConcurrent::run([dbPath, batch = std::move(batch)]() {
        sqlite3 *db = openWorkerDb(dbPath);
        if (!db) return;
        if (!batch.isEmpty())
            StreamCache::upsertStations(db, batch);
        sqlite3_close(db);
    }).then(this, [this, onTaskDone, changed]() {
        statusLabel_->setText(
            tr("Genre stations loaded — scanning playlists in background…"));

        // Phase 2: Deep scan (background thread, not counted in tasks).
        startM3uDeepScan(changed);

        // Phase 1 done — signal the refresh orchestrator.
        if (onTaskDone) onTaskDone();
    });
}

/// Records the HEADs a completed scan promised, so the next refresh may skip
/// those sources.  Empty hashes (git silent) record nothing: that source parses
/// again next time, which is the price of not being able to ask what changed.
void StreamBrowser::flushM3uHeadHashes()
{
    if (!cache_ || pendingHeadHash_.isEmpty()) {
        pendingHeadHash_.clear();
        return;
    }
    for (auto it = pendingHeadHash_.cbegin(); it != pendingHeadHash_.cend(); ++it) {
        if (!it.value().isEmpty())
            cache_->setMeta(m3uHeadHashKey(it.key()), it.value());
    }
    pendingHeadHash_.clear();
}

// ══════════════════════════════════════════════════════════════════════════════
// ── M3U: Phase 2 — Deep scan (streaming, background, any file count/size) ──
// ══════════════════════════════════════════════════════════════════════════════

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
 *  and writes them to SQLite sequentially, eliminating lock contention.
 *
 *  @p sourceOf says which repository each playlist came from — the tag every
 *  station from that file carries.  Reads only, so all parsers share one map. */
static void processM3uFileGroup(const QStringList &filePaths,
                                 M3uWork *work,
                                 const QHash<QString, QByteArray> &sourceOf)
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
        const QByteArray source = sourceOf.value(fp);
        // A roll-up holds stations of every genre, so it names none of them;
        // genre files below the root are named after what they hold.
        const bool skipBase = LocalM3uCatalog::isRollUpPlaylist(fp);
        const QByteArray baseName =
            skipBase ? QByteArray() : QFileInfo(fp).completeBaseName().toUtf8().toLower();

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
                // Which repository a station came from is a property of the
                // clone it was parsed out of, not of the playlist line.
                s.source      = QString::fromUtf8(source);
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

void StreamBrowser::startM3uDeepScan(const QVector<LocalM3uCatalog::Clone> &clones)
{
    if (!m3u_ || !cache_ || clones.isEmpty()) {
        flushM3uHeadHashes();
        deepScanPending_ = false;
        return;
    }

    deepScanPending_ = true;
    statusLabel_->setText(tr("Scanning M3U files\u2026"));

    const QString dbPath = cache_->dbPath();

    // ── File list, and which repository each file belongs to ───────
    // One source per file: a station's tag is decided by the clone its playlist
    // lives in, and the same URL found in two of them is merged by the upsert
    // rather than dropped as a duplicate of the first one parsed.
    QHash<QString, QByteArray> sourceOf;
    QStringList files;
    for (const LocalM3uCatalog::Clone &c : clones) {
        const QStringList mine = m3u_->collectDeepScanFiles(c);
        const QByteArray tag = c.name.toUtf8();
        for (const QString &fp : mine) {
            if (sourceOf.contains(fp))
                continue;
            sourceOf.insert(fp, tag);
            files.append(fp);
        }
        qInfo() << "M3U deep scan:" << c.name << mine.size() << "file(s)";
    }

    if (files.isEmpty()) {
        qInfo() << "M3U deep scan: no files to process";
        flushM3uHeadHashes();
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
                           this, dbPath, groups, nGroups, sourceOf]() {
            const int n = countM3uLines(group);
            countTotal->fetch_add(n, std::memory_order_relaxed);

            if (--(*countRemaining) == 0) {
                const int total = countTotal->load();
                QMetaObject::invokeMethod(this, [this, dbPath, groups,
                                                 nGroups, total, sourceOf]() {
                    startM3uDeepScanPhase2(groups, nGroups, dbPath, total, sourceOf);
                }, Qt::QueuedConnection);
            }
        });
    }
}

void StreamBrowser::startM3uDeepScanPhase2(
    const QVector<QStringList> &groups,
    int nGroups,
    const QString &dbPath,
    int totalStations,
    const QHash<QString, QByteArray> &sourceOf)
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
        const auto parserFut = QtConcurrent::run([group, work, sourceOf]() {
            processM3uFileGroup(group, work.get(), sourceOf);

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

    // Only now may the sources be marked as parsed: the catalog is complete.
    flushM3uHeadHashes();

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

    // Load stats in the background to avoid blocking the GUI thread on COUNT
    // queries right after a large write.
    const QString dbPath = cache_->dbPath();
    QtConcurrent::run([dbPath]() -> CacheStats {
        sqlite3 *db = openWorkerDb(dbPath);
        if (!db) return {};
        const CacheStats st = StreamCache::stats(db);
        sqlite3_close(db);
        return st;
    }).then(this, [this](const CacheStats &st) {
        if (!cache_) return;
        announce(tr("M3U scan done \u2014 %1 stations total").arg(st.totalStations));
        emit cache_->cacheUpdated();
        updateStatusText();

        // If the orchestrator already finished (refreshing_ == false), the
        // button is already enabled; otherwise onRefreshComplete will do it.
        if (!refreshing_) {
            setBusyUi(false);
            refreshBtn_->setText(tr("\u21BB Refresh"));
        }
    });
}

#include "stream-browser.moc"
