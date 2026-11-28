#pragma once

/**
 * @file stream-browser-model.h
 * @brief Tree model for the streams facet navigation.
 *
 * Root level (3 items): "Genres", "Countries", "Languages".
 * Children of each root are CachedFacet entries from StreamCache.
 * Station data is NOT in the tree — it is served by StreamBrowserStationModel
 * when the user clicks a facet node.
 */

#include <QAbstractItemModel>
#include <QVector>
#include <QString>

class StreamCache;

/// Tree model for station facets (genre / country / language).
class StreamBrowserModel : public QAbstractItemModel {
    Q_OBJECT
public:
    /** @brief Node types in the tree. */
    enum class NodeType {
        RootGenres,      ///< "Genres" root
        RootCountries,   ///< "Countries" root
        RootLanguages,   ///< "Languages" root
        FacetGenre,      ///< A genre leaf
        FacetCountry,    ///< A country leaf
        FacetLanguage,   ///< A language leaf
    };

    /** @brief Internal node representation. */
    struct TreeNode {
        NodeType type;
        QString value;         ///< Facet value (e.g. "rock", "DE")
        int stationCount = 0;  ///< How many stations match this facet
        bool loaded = false;   ///< Have stations been fetched for this facet?
    };

    explicit StreamBrowserModel(StreamCache *cache, QObject *parent = nullptr);

    // QAbstractItemModel interface
    QModelIndex index(int row, int column,
                      const QModelIndex &parent = {}) const override;
    QModelIndex parent(const QModelIndex &child) const override;
    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;

    /// Column indices
    enum Column { kName = 0, kStationCount = 1, kColumnCount = 2 };

    /// Reload all facet data from the cache.
    void refresh();

    /// The facet value for a given index ("rock", "DE", "english"), or empty for roots.
    QString facetValue(const QModelIndex &index) const;

    /// The station count for a given facet index.
    int facetStationCount(const QModelIndex &index) const;

signals:
    /// Emitted after refresh() completes.
    void facetsLoaded();

private:
    /** @brief Build the flat node list from cache data. */
    void buildNodes();

    StreamCache *cache_ = nullptr;
    QVector<TreeNode> nodes_;

    static constexpr int kRootCount = 3;
};
