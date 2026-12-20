/**
 * @file stream-browser-model.cpp
 * @brief Tree model for the streams facet navigation.
 */

#include "stream-browser-model.h"
#include "stream-cache.h"
#include "stream-constants.h"

#include <QApplication>
#include <QBrush>
#include <QIcon>
#include <QPalette>
#include <QtConcurrent>
#include <QTimer>
#include <sqlite3.h>

namespace {

using NodeType = StreamBrowserModel::NodeType;

/// Иконки корней и сохранённых запросов — из freedesktop, без своей картинки в
/// репозитории. Темы, которая их не знает, это не касается: пустой QIcon
/// дерево не ломает, а битая иконка — портит.
QIcon iconForNode(NodeType type)
{
    switch (type) {
    case NodeType::RootOnline:    return QIcon::fromTheme(QStringLiteral("applications-internet"));
    case NodeType::RootGenres:    return QIcon::fromTheme(QStringLiteral("audio-x-generic"));
    case NodeType::RootCountries: return QIcon::fromTheme(QStringLiteral("flag"));
    case NodeType::RootLanguages: return QIcon::fromTheme(QStringLiteral("preferences-desktop-locale"));
    case NodeType::SavedSearch:   return QIcon::fromTheme(QStringLiteral("edit-find"));
    default:                      return {};   // грани: 800 жанровых ёлочек ни к чему
    }
}

/// True when a saved search has not been re-fetched for @c kStreamSearchStaleHours.
/// Время из БД помечено UTC (см. sqlUtcToDateTime), поэтому сравнивается с
/// currentDateTimeUtc(); с локальным сравнением «устарело» наступило бы на
/// несколько часов раньше или позже — по часовому поясу машины.
bool isStale(const StreamBrowserModel::TreeNode &node)
{
    if (node.type != NodeType::SavedSearch || !node.updatedAt.isValid())
        return false;
    const qint64 ageHours
        = node.updatedAt.secsTo(QDateTime::currentDateTimeUtc()) / 3600;
    return ageHours > kStreamSearchStaleHours;
}

} // anonymous namespace

// ── Worker-thread sqlite3 helper ────────────────────────────────────────────

/// Open a worker-thread sqlite3 connection (same pattern as openWorkerDb in stream-cache.cpp).
static sqlite3 *openWorkerDb(const QString &path)
{
    if (path.isEmpty()) return nullptr;
    sqlite3 *db = nullptr;
    if (sqlite3_open(path.toUtf8().constData(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return nullptr;
    }
    sqlite3_exec(db, "PRAGMA journal_mode=WAL", nullptr, nullptr, nullptr);
    sqlite3_exec(db, "PRAGMA synchronous=NORMAL", nullptr, nullptr, nullptr);
    sqlite3_busy_timeout(db, 5000);
    sqlite3_exec(db, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
    return db;
}

// ── Construction ─────────────────────────────────────────────────────────────

StreamBrowserModel::StreamBrowserModel(StreamCache *cache, QObject *parent)
    : QAbstractItemModel(parent)
    , cache_(cache)
{
    for (int i = 0; i < kRootCount; ++i)
        childBegin_[i] = childEnd_[i] = 0;
    // Start with empty roots; the async build will populate them.
    for (int row = 0; row < kRootCount; ++row)
        nodes_.append({static_cast<NodeType>(row), {}, 0, false, 0, {}});
    // Defer async loading to the next event-loop iteration so the caller
    // (StreamBrowser constructor) returns before the model resets again.
    QTimer::singleShot(0, this, [this]() { startAsyncBuild(); });
}

// ── Root bookkeeping ─────────────────────────────────────────────────────────

int StreamBrowserModel::rootRowForType(NodeType type)
{
    switch (type) {
    case NodeType::SavedSearch:   return static_cast<int>(NodeType::RootOnline);
    case NodeType::FacetGenre:    return static_cast<int>(NodeType::RootGenres);
    case NodeType::FacetCountry:  return static_cast<int>(NodeType::RootCountries);
    case NodeType::FacetLanguage: return static_cast<int>(NodeType::RootLanguages);
    case NodeType::RootOnline:
    case NodeType::RootGenres:
    case NodeType::RootCountries:
    case NodeType::RootLanguages: break;
    }
    return -1;
}

bool StreamBrowserModel::typeBelongsToRoot(NodeType child, int rootRow)
{
    return rootRowForType(child) == rootRow;
}

// ── QAbstractItemModel interface ─────────────────────────────────────────────

QModelIndex StreamBrowserModel::index(int row, int column,
                                      const QModelIndex &parent) const
{
    if (!hasIndex(row, column, parent))
        return {};

    if (!parent.isValid()) {
        // Top-level roots
        if (row >= 0 && row < kRootCount)
            return createIndex(row, column, quintptr(row));
        return {};
    }

    // Parent is a root → its child
    const int parentRow = static_cast<int>(parent.internalId());
    if (parentRow < 0 || parentRow >= kRootCount)
        return {};

    const int begin = childBegin_[parentRow];
    const int end = childEnd_[parentRow];
    if (begin >= end || begin >= nodes_.size())
        return {};
    const int pos = begin + row;
    if (pos >= end || pos >= nodes_.size())
        return {};

    return createIndex(row, column, quintptr(pos));
}

QModelIndex StreamBrowserModel::parent(const QModelIndex &child) const
{
    if (!child.isValid())
        return {};

    const int id = static_cast<int>(child.internalId());
    if (id < kRootCount || id >= nodes_.size())
        return {};  // root-level item

    // buildNodes() appends the roots in enum order, so a root's row equals its type.
    const int parentRow = rootRowForType(nodes_[id].type);
    if (parentRow >= 0 && parentRow < kRootCount)
        return createIndex(parentRow, 0, quintptr(parentRow));
    return {};
}

int StreamBrowserModel::rowCount(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return kRootCount;

    const int id = static_cast<int>(parent.internalId());
    if (id < 0 || id >= kRootCount)
        return 0;  // leaf items have no children

    // Stale ranges during refresh() may point beyond nodes_ — clamp to zero.
    if (childBegin_[id] >= nodes_.size() || childEnd_[id] > nodes_.size())
        return 0;
    return childEnd_[id] - childBegin_[id];
}

int StreamBrowserModel::columnCount(const QModelIndex &) const
{
    return kColumnCount;  // name + station count
}

QVariant StreamBrowserModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.column() >= kColumnCount)
        return {};

    const int id = static_cast<int>(index.internalId());
    if (id < 0 || id >= nodes_.size())
        return {};

    const auto &node = nodes_[id];

    switch (role) {
    case Qt::DisplayRole: {
        if (id < kRootCount) {
            if (index.column() != kName)
                return {};
            switch (node.type) {
            case NodeType::RootOnline:    return tr("Online");
            case NodeType::RootGenres:    return tr("Genres");
            case NodeType::RootCountries: return tr("Countries");
            case NodeType::RootLanguages: return tr("Languages");
            default: return {};
            }
        }
        if (index.column() == kName)
            return node.value;
        if (index.column() == kStationCount)
            return node.stationCount;
        return {};
    }
    case Qt::ToolTipRole: {
        if (id < kRootCount || index.column() != kName)
            return {};
        if (node.type == NodeType::SavedSearch) {
            const QString when = node.updatedAt.isValid()
                ? node.updatedAt.toString(QStringLiteral("yyyy-MM-dd hh:mm"))
                : tr("never");
            return tr("%1 — %2 stations, last fetched %3")
                .arg(node.value).arg(node.stationCount).arg(when)
                + (isStale(node)
                       ? QStringLiteral("\n")
                         + tr("not refreshed for over %1 hours").arg(kStreamSearchStaleHours)
                       : QString());
        }
        return tr("%1 — %2 stations").arg(node.value).arg(node.stationCount);
    }
    case Qt::DecorationRole: {
        if (index.column() != kName)
            return {};
        return iconForNode(node.type);
    }
    case Qt::ForegroundRole: {
        if (index.column() != kName)
            return {};
        // Свой цвет — у всей онлайн-ветки, от корня до подузла: её содержимое
        // прилетело из сети и устаревает, в отличие от граней, которые лежат в
        // кэше. Цвет взят из палитры: тёмная тема не обязана любить синьку из
        // макета, а Link в ней — тот же намёк «это не локальное».
        if (node.type != NodeType::RootOnline && node.type != NodeType::SavedSearch)
            return {};
        if (isStale(node))
            return QBrush(qApp->palette().color(QPalette::Disabled, QPalette::Text));
        return QBrush(qApp->palette().color(QPalette::Link));
    }
    default:
        break;
    }

    return {};
}

QVariant StreamBrowserModel::headerData(int section, Qt::Orientation orientation,
                                        int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    if (section == kName)        return tr("Category");
    if (section == kStationCount) return tr("Stations");
    return {};
}

// ── Public API ───────────────────────────────────────────────────────────────

void StreamBrowserModel::refresh()
{
    // Cancel any in-flight build
    if (buildWatcher_) {
        buildWatcher_->cancel();
        buildWatcher_->deleteLater();
        buildWatcher_ = nullptr;
    }

    // Clear model immediately — tree shows empty roots, tab switch is instant.
    // Deliberately without any SQL: the reads below would stall the tab switch.
    beginResetModel();
    nodes_.clear();
    for (int row = 0; row < kRootCount; ++row)
        nodes_.append({static_cast<NodeType>(row), {}, 0, false, 0, {}});
    for (int i = 0; i < kRootCount; ++i)
        childBegin_[i] = childEnd_[i] = 0;   // no children until async build
    endResetModel();

    startAsyncBuild();
}

void StreamBrowserModel::reloadSearches()
{
    if (!cache_ || !cache_->isOpen())
        return;

    // Load searches via a worker connection so the main-thread db_ handle is
    // never blocked by concurrent writers in another thread.
    const QString dbPath = cache_->dbPath();
    if (dbPath.isEmpty())
        return;

    sqlite3 *db = openWorkerDb(dbPath);
    if (!db) {
        // Fall back to the instance method (may block, but data is still fresh).
        const QVector<TreeNode> stale = searchNodes();
        if (!stale.isEmpty())
            applySearchNodes(stale);
        return;
    }

    QVector<TreeNode> fresh;
    for (const SavedSearch &s : StreamCache::listSearches(db))
        fresh.append({NodeType::SavedSearch, s.query, s.stationCount,
                      true, s.id, s.updatedAt});
    sqlite3_close(db);

    applySearchNodes(fresh);
}

void StreamBrowserModel::applySearchNodes(const QVector<TreeNode> &fresh)
{
    // buildNodes() puts the searches first among the children, right after the
    // roots, so they are one contiguous block and rows 0..n of the Online root.
    const int start = kRootCount;
    int oldCount = 0;
    while (start + oldCount < nodes_.size()
           && nodes_[start + oldCount].type == NodeType::SavedSearch)
        ++oldCount;

    bool same = (oldCount == fresh.size());
    for (int i = 0; same && i < oldCount; ++i)
        same = (nodes_[start + i].searchId == fresh[i].searchId);

    if (same) {
        // Same searches, maybe new counts: touch the rows so the tree keeps its
        // expansion and the user's selection.
        if (oldCount == 0)
            return;
        for (int i = 0; i < oldCount; ++i)
            nodes_[start + i] = fresh[i];
        const QModelIndex online = index(0, 0);
        emit dataChanged(index(0, kName, online),
                         index(oldCount - 1, kStationCount, online));
        return;
    }

    const QModelIndex online = index(0, 0);
    if (oldCount > 0) {
        beginRemoveRows(online, 0, oldCount - 1);
        nodes_.remove(start, oldCount);
        endRemoveRows();
    }
    if (!fresh.isEmpty()) {
        beginInsertRows(online, 0, fresh.size() - 1);
        int at = start;
        for (const TreeNode &node : fresh)
            nodes_.insert(at++, node);
        // Диапазоны ОБЯЗАНЫ быть верными до endInsertRows — прокси в
        // rowsInserted создаёт persistent индексы через sourceModel()->index(),
        // и stale range вернёт невалидный индекс, сломав маппинг.
        recomputeChildRanges();
        endInsertRows();
    } else if (oldCount > 0) {
        // Удаление без вставки — диапазоны сдвинулись.
        recomputeChildRanges();
    }
}

QString StreamBrowserModel::facetValue(const QModelIndex &index) const
{
    if (!index.isValid()) return {};
    const int id = static_cast<int>(index.internalId());
    if (id < kRootCount || id >= nodes_.size())
        return {};
    return nodes_[id].value;
}

QString StreamBrowserModel::facetKind(const QModelIndex &index) const
{
    if (!index.isValid()) return {};
    const int id = static_cast<int>(index.internalId());
    if (id < 0 || id >= nodes_.size())
        return {};
    switch (nodes_[id].type) {
    case NodeType::RootOnline:    return QStringLiteral("online");
    case NodeType::SavedSearch:   return QStringLiteral("search");
    case NodeType::FacetGenre:    return QStringLiteral("genre");
    case NodeType::FacetCountry:  return QStringLiteral("country");
    case NodeType::FacetLanguage: return QStringLiteral("language");
    default: break;
    }
    return {};
}

int StreamBrowserModel::searchId(const QModelIndex &index) const
{
    if (!index.isValid()) return 0;
    const int id = static_cast<int>(index.internalId());
    if (id < kRootCount || id >= nodes_.size())
        return 0;
    return nodes_[id].type == NodeType::SavedSearch ? nodes_[id].searchId : 0;
}

QModelIndex StreamBrowserModel::indexForSearchId(int searchId) const
{
    if (searchId <= 0)
        return {};
    for (int i = kRootCount; i < nodes_.size(); ++i) {
        if (nodes_[i].type != NodeType::SavedSearch || nodes_[i].searchId != searchId)
            continue;
        int row = 0;
        for (int j = kRootCount; j < i; ++j) {
            if (nodes_[j].type == NodeType::SavedSearch)
                ++row;
        }
        return createIndex(row, kName, quintptr(i));
    }
    return {};
}

int StreamBrowserModel::facetStationCount(const QModelIndex &index) const
{
    if (!index.isValid()) return 0;
    const int id = static_cast<int>(index.internalId());
    if (id < kRootCount || id >= nodes_.size())
        return 0;
    return nodes_[id].stationCount;
}

// ── Internal ─────────────────────────────────────────────────────────────────

/// True if the facet value should be excluded (blacklisted tags, too few stations).
static bool shouldSkipFacet(const CachedFacet &f, bool isGenre)
{
    // Skip facets with very few stations
    if (f.stationCount < kStreamFacetMinStations)
        return true;

    // For genres, apply music-only blacklist
    if (isGenre) {
        const QString lower = f.value.toLower();
        for (const auto &b : kStreamMusicBlacklist) {
            if (lower.contains(QString::fromLatin1(b)))
                return true;
        }
    }

    return false;
}

void StreamBrowserModel::recomputeChildRanges()
{
    for (int r = 0; r < kRootCount; ++r)
        childBegin_[r] = childEnd_[r] = nodes_.size();

    for (int i = kRootCount; i < nodes_.size(); ++i) {
        const int rootRow = rootRowForType(nodes_[i].type);
        if (rootRow < 0 || rootRow >= kRootCount)
            continue;
        if (i < childBegin_[rootRow])
            childBegin_[rootRow] = i;
        childEnd_[rootRow] = i + 1;
    }
}

QVector<StreamBrowserModel::TreeNode> StreamBrowserModel::searchNodes() const
{
    QVector<TreeNode> out;
    if (!cache_ || !cache_->isOpen())
        return out;
    for (const SavedSearch &s : cache_->listSearches())
        out.append({NodeType::SavedSearch, s.query, s.stationCount, true, s.id, s.updatedAt});
    return out;
}

// ── Async build ──────────────────────────────────────────────────────────────

StreamBrowserModel::AsyncBuildResult
StreamBrowserModel::buildFromCache(const QString &dbPath)
{
    AsyncBuildResult result;

    if (dbPath.isEmpty())
        return result;

    sqlite3 *db = openWorkerDb(dbPath);
    if (!db)
        return result;

    // Roots, in enum order: parent() turns a node type into its root row, and
    // that only lines up when the roots sit at the index their type says.
    for (int row = 0; row < kRootCount; ++row)
        result.nodes.append({static_cast<NodeType>(row), {}, 0, false, 0, {}});

    // Saved searches (newest first)
    for (const SavedSearch &s : StreamCache::listSearches(db))
        result.nodes.append({NodeType::SavedSearch, s.query, s.stationCount,
                             true, s.id, s.updatedAt});

    // Load facets from cache and apply filters
    auto appendFacets = [&](const QString &kind, NodeType nodeType, bool isGenre) {
        for (const auto &f : StreamCache::facets(db, kind)) {
            if (!shouldSkipFacet(f, isGenre))
                result.nodes.append({nodeType, f.value, f.stationCount, false, 0, {}});
        }
    };

    appendFacets(QStringLiteral("genre"),    NodeType::FacetGenre,    true);
    appendFacets(QStringLiteral("country"),  NodeType::FacetCountry,  false);
    appendFacets(QStringLiteral("language"), NodeType::FacetLanguage, false);

    sqlite3_close(db);
    return result;
}

void StreamBrowserModel::startAsyncBuild()
{
    if (!cache_ || !cache_->isOpen()) {
        emit facetsLoaded();
        return;
    }

    const QString dbPath = cache_->dbPath();
    if (dbPath.isEmpty()) {
        emit facetsLoaded();
        return;
    }

    // Cancel any previous watcher
    if (buildWatcher_) {
        buildWatcher_->cancel();
        buildWatcher_->deleteLater();
        buildWatcher_ = nullptr;
    }

    buildWatcher_ = new QFutureWatcher<AsyncBuildResult>(this);
    connect(buildWatcher_, &QFutureWatcher<AsyncBuildResult>::finished,
            this, &StreamBrowserModel::onAsyncBuildDone);

    buildWatcher_->setFuture(QtConcurrent::run([dbPath]() {
        return buildFromCache(dbPath);
    }));
}

void StreamBrowserModel::onAsyncBuildDone()
{
    if (!buildWatcher_)
        return;

    const AsyncBuildResult result = buildWatcher_->result();
    buildWatcher_->deleteLater();
    buildWatcher_ = nullptr;

    beginResetModel();
    nodes_ = result.nodes;
    recomputeChildRanges();
    endResetModel();
    emit facetsLoaded();
}
