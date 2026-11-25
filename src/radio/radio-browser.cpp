/**
 * @file radio-browser.cpp
 * @brief Radio Browser tab — browse, search, and queue internet radio stations.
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

// ── Proxy for left-panel tree search ─────────────────────────────────────────

/// Filters tree nodes by facet name.
class RadioTreeFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit RadioTreeFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
        setFilterRole(Qt::DisplayRole);
    }
protected:
    bool filterAcceptsRow(int sourceRow,
                          const QModelIndex &sourceParent) const override {
        // Always show root items when there's no filter
        if (!sourceParent.isValid())
            return true;

        const auto srcModel = sourceModel();
        const auto idx = srcModel->index(sourceRow, 0, sourceParent);
        if (!idx.isValid()) return false;

        // Show matching facets
        return srcModel->data(idx, Qt::DisplayRole).toString().contains(filterRegularExpression());
    }
};

// ── Proxy for right-panel station table search ───────────────────────────────

/// Filters station rows by name.
class RadioStationFilterProxy : public QSortFilterProxyModel {
    Q_OBJECT
public:
    explicit RadioStationFilterProxy(QObject *parent = nullptr)
        : QSortFilterProxyModel(parent) {
        setFilterCaseSensitivity(Qt::CaseInsensitive);
        setFilterKeyColumn(RadioBrowserStationModel::kName);
    }
};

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

RadioBrowser::~RadioBrowser() = default;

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
    sourceFilterValues_ << QString{} << QStringLiteral("radio-browser") << QStringLiteral("junguler");
    connect(sourceCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &RadioBrowser::onSourceFilterChanged);
    toolbar->addWidget(sourceCombo_);

    refreshBtn_ = new QPushButton(tr("↻ Refresh"), this);
    connect(refreshBtn_, &QPushButton::clicked,
            this, &RadioBrowser::onRefreshClicked);
    toolbar->addWidget(refreshBtn_);

    validateBtn_ = new QPushButton(tr("✓ Validate"), this);
    connect(validateBtn_, &QPushButton::clicked,
            this, &RadioBrowser::onValidateClicked);
    toolbar->addWidget(validateBtn_);

    mainLayout->addLayout(toolbar);

    // ── Splitter: tree (left) + station table (right) ─────────────────
    splitter_ = new QSplitter(Qt::Horizontal, this);

    // Models
    treeModel_ = new RadioBrowserModel(cache_, this);
    treeProxy_ = new RadioTreeFilterProxy(this);
    treeProxy_->setSourceModel(treeModel_);

    stationModel_ = new RadioBrowserStationModel(this);
    stationProxy_ = new RadioStationFilterProxy(this);
    stationProxy_->setSourceModel(stationModel_);

    // Left: facet tree
    treeView_ = new QTreeView(this);
    treeView_->setModel(treeProxy_);
    treeView_->setHeaderHidden(true);
    treeView_->setAnimated(true);
    treeView_->setIndentation(16);
    treeView_->setExpandsOnDoubleClick(true);
    connect(treeView_->selectionModel(), &QItemSelectionModel::currentChanged,
            this, &RadioBrowser::onFacetSelected);
    splitter_->addWidget(treeView_);

    // Right: station table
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

    // Initial state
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
    // Nothing to release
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

// ── Slots ───────────────────────────────────────────────────────────────────

void RadioBrowser::onFacetSelected(const QModelIndex &proxyIndex)
{
    if (!proxyIndex.isValid()) return;

    const auto srcIdx = treeProxy_->mapToSource(proxyIndex);
    const auto kind = treeModel_->facetValue(srcIdx);
    if (kind.isEmpty()) return;  // root selected

    // Determine which kind this is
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
    // Filter both tree and station table
    treeProxy_->setFilterFixedString(text);
    stationProxy_->setFilterFixedString(text);
}

void RadioBrowser::onRefreshClicked()
{
    refreshBtn_->setEnabled(false);
    refreshBtn_->setText(tr("⟳ Loading…"));
    statusLabel_->setText(tr("Refreshing radio stations…"));
    refreshCacheFromAllSources();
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
    // Re-emergency set text clears after 8 seconds
    QTimer::singleShot(8000, this, [this]() { updateStatusText(); });
}

void RadioBrowser::onSourceFilterChanged(int index)
{
    if (index < 0 || index >= sourceFilterValues_.size()) return;

    // Reload the current facet with the new source filter
    // (This is simplified: in a full implementation, we'd re-query the cache.)
    // For now, just update the status.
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

void RadioBrowser::refreshCacheFromAllSources()
{
    if (!cache_) return;
    dataLoaded_ = true;

    // Track async completion: 4 API requests + 1 M3U scan = 5 total
    // If no API, skip its tasks.
    struct AsyncState {
        int total = 0;
        int done = 0;
        bool finished = false;
    };
    auto state = std::make_shared<AsyncState>();

    auto onTaskDone = [this, state]() {
        state->done++;
        if (state->done >= state->total && !state->finished) {
            state->finished = true;
            treeModel_->refresh();
            refreshBtn_->setEnabled(true);
            refreshBtn_->setText(tr("↻ Refresh"));
            if (cache_) {
                const auto st = cache_->stats();
                statusLabel_->setText(
                    tr("Loaded — %1 stations, %2 genres")
                    .arg(st.totalStations).arg(st.facetCount[0]));
                emit cache_->cacheUpdated();
            }
        }
    };

    // Start counting
    if (api_) state->total = 4;  // tags, countries, languages, stations
    state->total++;  // M3U

    // ── Radio-Browser API ──────────────────────────────────────────
    if (api_) {
        api_->fetchTags([this, onTaskDone](QVector<CachedFacet> genres) {
            if (cache_) {
                cache_->replaceFacets(QStringLiteral("genre"), genres);
                cache_->setMeta(QStringLiteral("last_genre_sync"),
                    QDateTime::currentDateTimeUtc().toString(Qt::ISODate));
            }
            onTaskDone();
        });

        api_->fetchCountries([this, onTaskDone](QVector<CachedFacet> countries) {
            if (cache_)
                cache_->replaceFacets(QStringLiteral("country"), countries);
            onTaskDone();
        });

        api_->fetchLanguages([this, onTaskDone](QVector<CachedFacet> languages) {
            if (cache_)
                cache_->replaceFacets(QStringLiteral("language"), languages);
            onTaskDone();
        });

        RadioBrowserApi::SearchParams params;
        params.limit = 200;
        params.order = QStringLiteral("clickcount");
        params.reverse = true;
        api_->searchStations(params,
            [this, onTaskDone](QVector<RadioBrowserApi::RawStation> rawStations) {
            if (cache_) {
                QVector<CachedStation> batch;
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
                cache_->upsertStations(batch);
            }
            onTaskDone();
        });
    }

    // ── Local M3U catalog (synchronous) ─────────────────────────────
    if (m3u_) {
        if (!m3u_->ensureClone()) {
            qWarning() << "M3U clone failed — skipping";
            onTaskDone();
        } else {
            const auto m3uStations = m3u_->scanAll();
            if (!m3uStations.isEmpty() && cache_) {
                QVector<CachedStation> batch;
                for (const auto &ms : m3uStations) {
                    CachedStation s;
                    s.stationuuid = QStringLiteral("m3u-")
                        + QUuid::createUuid().toString(QUuid::WithoutBraces);
                    s.name        = ms.name;
                    s.url         = ms.url;
                    s.urlResolved = ms.url;
                    s.tags        = ms.genre;
                    s.codec       = ms.codec;
                    s.bitrate     = ms.bitrate;
                    s.source      = ms.source;
                    batch.append(s);
                }
                cache_->upsertStations(batch);
            }
            onTaskDone();
        }
    } else {
        onTaskDone();  // No M3U scanner
    }
}

#include "radio-browser.moc"
