/**
 * @file radio-browser-model.cpp
 * @brief Tree model for the radio browser facet navigation.
 */

#include "radio-browser-model.h"
#include "radio-cache.h"
#include "radio-constants.h"

#include <QIcon>
#include <QTimer>

// ── Construction ─────────────────────────────────────────────────────────────

RadioBrowserModel::RadioBrowserModel(RadioCache *cache, QObject *parent)
    : QAbstractItemModel(parent)
    , cache_(cache)
{
    buildNodes();
}

// ── QAbstractItemModel interface ─────────────────────────────────────────────

QModelIndex RadioBrowserModel::index(int row, int column,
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

    // Parent is a root → child facet
    const int parentRow = parent.internalId();
    if (parentRow < 0 || parentRow >= kRootCount)
        return {};

    // Count how many facets belong to this root
    int count = 0;
    int startIdx = kRootCount;  // skip roots
    for (int i = startIdx; i < nodes_.size(); ++i) {
        bool belongs = false;
        switch (static_cast<NodeType>(parentRow)) {
        case NodeType::RootGenres:
            belongs = (nodes_[i].type == NodeType::FacetGenre);
            break;
        case NodeType::RootCountries:
            belongs = (nodes_[i].type == NodeType::FacetCountry);
            break;
        case NodeType::RootLanguages:
            belongs = (nodes_[i].type == NodeType::FacetLanguage);
            break;
        default: break;
        }
        if (belongs) {
            if (count == row)
                return createIndex(row, column, quintptr(i));
            ++count;
        }
    }

    return {};
}

QModelIndex RadioBrowserModel::parent(const QModelIndex &child) const
{
    if (!child.isValid())
        return {};

    const int id = static_cast<int>(child.internalId());
    if (id < kRootCount)
        return {};  // root-level item

    // Find which root this child belongs to
    const auto type = nodes_[id].type;
    int parentRow = -1;
    switch (type) {
    case NodeType::FacetGenre:   parentRow = 0; break;
    case NodeType::FacetCountry: parentRow = 1; break;
    case NodeType::FacetLanguage:parentRow = 2; break;
    default: break;
    }

    if (parentRow >= 0)
        return createIndex(parentRow, 0, quintptr(parentRow));
    return {};
}

int RadioBrowserModel::rowCount(const QModelIndex &parent) const
{
    if (!parent.isValid())
        return kRootCount;  // 3 roots

    const int id = static_cast<int>(parent.internalId());
    if (id >= kRootCount)
        return 0;  // facets are leaves

    // Count facets under this root
    int count = 0;
    for (int i = kRootCount; i < nodes_.size(); ++i) {
        bool matches = false;
        switch (static_cast<NodeType>(id)) {
        case NodeType::RootGenres:    matches = (nodes_[i].type == NodeType::FacetGenre);    break;
        case NodeType::RootCountries: matches = (nodes_[i].type == NodeType::FacetCountry);  break;
        case NodeType::RootLanguages: matches = (nodes_[i].type == NodeType::FacetLanguage); break;
        default: break;
        }
        if (matches) ++count;
    }
    return count;
}

int RadioBrowserModel::columnCount(const QModelIndex &) const
{
    return kColumnCount;  // name + station count
}

QVariant RadioBrowserModel::data(const QModelIndex &index, int role) const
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
            if (index.column() == kName) {
                switch (node.type) {
                case NodeType::RootGenres:    return tr("Genres");
                case NodeType::RootCountries: return tr("Countries");
                case NodeType::RootLanguages: return tr("Languages");
                default: return {};
                }
            }
            return {};  // no count for root items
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
        return QStringLiteral("%1 — %2 stations").arg(node.value).arg(node.stationCount);
    }
    default:
        break;
    }

    return {};
}

QVariant RadioBrowserModel::headerData(int section, Qt::Orientation orientation,
                                        int role) const
{
    if (orientation != Qt::Horizontal || role != Qt::DisplayRole)
        return {};
    if (section == kName)        return tr("Category");
    if (section == kStationCount) return tr("Stations");
    return {};
}

// ── Public API ───────────────────────────────────────────────────────────────

void RadioBrowserModel::refresh()
{
    // Clear model immediately — tree shows empty roots, tab switch is instant.
    beginResetModel();
    nodes_.clear();
    nodes_.append({NodeType::RootGenres,    {}, 0, false});
    nodes_.append({NodeType::RootCountries, {}, 0, false});
    nodes_.append({NodeType::RootLanguages, {}, 0, false});
    endResetModel();

    // Defer actual SQL queries to next event-loop iteration so the caller
    // (e.g. onActivate, onConnectionChanged) returns immediately.
    QTimer::singleShot(0, this, [this]() {
        beginResetModel();
        buildNodes();
        endResetModel();
        emit facetsLoaded();
    });
}

QString RadioBrowserModel::facetValue(const QModelIndex &index) const
{
    if (!index.isValid()) return {};
    const int id = static_cast<int>(index.internalId());
    if (id < kRootCount || id >= nodes_.size())
        return {};
    return nodes_[id].value;
}

int RadioBrowserModel::facetStationCount(const QModelIndex &index) const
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
    if (f.stationCount < kRadioFacetMinStations)
        return true;

    // For genres, apply music-only blacklist
    if (isGenre) {
        const QString lower = f.value.toLower();
        for (const auto &b : kRadioMusicBlacklist) {
            if (lower.contains(QString::fromLatin1(b)))
                return true;
        }
    }

    return false;
}

void RadioBrowserModel::buildNodes()
{
    nodes_.clear();

    // Three roots
    nodes_.append({NodeType::RootGenres,    {}, 0, false});
    nodes_.append({NodeType::RootCountries, {}, 0, false});
    nodes_.append({NodeType::RootLanguages, {}, 0, false});

    if (!cache_ || !cache_->isOpen())
        return;

    // Load facets from cache and apply filters
    const auto genres    = cache_->facets(QStringLiteral("genre"));
    const auto countries = cache_->facets(QStringLiteral("country"));
    const auto languages = cache_->facets(QStringLiteral("language"));

    for (const auto &f : genres) {
        if (!shouldSkipFacet(f, /*isGenre=*/true))
            nodes_.append({NodeType::FacetGenre, f.value, f.stationCount, false});
    }
    for (const auto &f : countries) {
        if (!shouldSkipFacet(f, /*isGenre=*/false))
            nodes_.append({NodeType::FacetCountry, f.value, f.stationCount, false});
    }
    for (const auto &f : languages) {
        if (!shouldSkipFacet(f, /*isGenre=*/false))
            nodes_.append({NodeType::FacetLanguage, f.value, f.stationCount, false});
    }
}
