#pragma once

/**
 * @file stream-browser-model.h
 * @brief Tree model for the streams facet navigation.
 *
 * Root level (4 items): "Online", "Genres", "Countries", "Languages".
 * Online holds the saved online searches; the other three hold CachedFacet
 * entries from StreamCache.  Station data is NOT in the tree — it is served by
 * StreamBrowserStationModel when the user clicks a facet or search node.
 */

#include <QAbstractItemModel>
#include <QFutureWatcher>
#include <QVector>
#include <QString>
#include <QDateTime>

class StreamCache;

/// Tree model for station facets (genre / country / language) and saved searches.
class StreamBrowserModel : public QAbstractItemModel {
    Q_OBJECT
public:
    /** @brief Node types in the tree. */
    enum class NodeType {
        RootOnline,      ///< "Online" root — the saved searches
        RootGenres,      ///< "Genres" root
        RootCountries,   ///< "Countries" root
        RootLanguages,   ///< "Languages" root
        SavedSearch,     ///< A saved online search (leaf under RootOnline)
        FacetGenre,      ///< A genre leaf
        FacetCountry,    ///< A country leaf
        FacetLanguage,   ///< A language leaf
    };

    /** @brief Internal node representation. */
    struct TreeNode {
        NodeType type;
        QString value;         ///< Facet value / query ("rock", "DE", "lofi hip hop")
        int stationCount = 0;  ///< How many stations match this node
        bool loaded = false;   ///< Have stations been fetched for this node?
        int searchId = 0;      ///< SavedSearch only: row id in the searches table
        QDateTime updatedAt;   ///< SavedSearch only: when it was last fetched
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

    /** @brief Re-reads only the saved searches under the Online root.
     *
     *  Cheaper on the eyes than refresh(): when the searches are still the same
     *  rows the tree keeps its expansion and selection and only the counts
     *  change. */
    void reloadSearches();

    /// The facet value for a given index ("rock", "DE", "english"), or empty for roots.
    QString facetValue(const QModelIndex &index) const;

    /** @brief What kind of leaf an index is: "genre", "country", "language",
     *         "search"; empty for a facet root or an invalid index.
     *
     *  The Online root answers "online": unlike the facet roots it is a place a
     *  query can be aimed at rather than a container of children.
     *
     *  Lets the click handler ask the node what it is instead of guessing from
     *  which root row it hangs under. */
    QString facetKind(const QModelIndex &index) const;

    /// The saved-search id behind a node, 0 for facets and roots.
    int searchId(const QModelIndex &index) const;

    /// Index of a saved-search node by its id; invalid when it is not in the tree.
    QModelIndex indexForSearchId(int searchId) const;

    /// The station count for a given facet index.
    int facetStationCount(const QModelIndex &index) const;

signals:
    /// Emitted after refresh() completes.
    void facetsLoaded();

private:
    /// Result of one async build (facets + searches loaded off GUI thread).
    struct AsyncBuildResult {
        QVector<TreeNode> nodes;   ///< Full flat list: roots + searches + facets
    };

    /** @brief Start an async build on QThreadPool. */
    void startAsyncBuild();
    /** @brief Called on the GUI thread when the async build finishes. */
    void onAsyncBuildDone();
    /** @brief Apply fresh search nodes to the model (from async loader). */
    void applySearchNodes(const QVector<TreeNode> &fresh);

    /** @brief Build the flat node list synchronously (used from async worker). */
    static AsyncBuildResult buildFromCache(const QString &dbPath);
    /** @brief The saved searches as nodes, newest first; empty without a cache. */
    QVector<TreeNode> searchNodes() const;

    StreamCache *cache_ = nullptr;
    QVector<TreeNode> nodes_;

    /** @brief Watcher for the current async facet load. */
    QFutureWatcher<AsyncBuildResult> *buildWatcher_ = nullptr;

    /** @brief Number of root rows. */
    static constexpr int kRootCount = 4;

    /** @brief Index range of children under root @p r: [childBegin_[r], childEnd_[r]).
     *  Both values point into nodes_; when a root has no children they are equal. */
    int childBegin_[kRootCount];
    int childEnd_[kRootCount];

    /** @brief Recompute childBegin_ / childEnd_ from the current nodes_. */
    void recomputeChildRanges();

    /** @brief The root row a node type hangs under, -1 for roots themselves. */
    static int rootRowForType(NodeType type);
    /// True when a child node type belongs to the root in this row.
    static bool typeBelongsToRoot(NodeType child, int rootRow);
};
