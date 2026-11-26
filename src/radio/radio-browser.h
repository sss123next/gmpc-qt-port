#ifndef RADIO_BROWSER_H
#define RADIO_BROWSER_H

#pragma once

/**
 * @file radio-browser.h
 * @brief Radio Browser tab — browse, search, and queue internet radio stations.
 *
 * Facet tree (genres / countries / languages) on the left, station table on
 * the right, search bar and refresh/validate buttons in the toolbar.
 *
 * M3U scanning is two-phase:
 *   1. Root genre files (fast, sync, ~16 ms) — 25K stations with genre
 *   2. All other .m3u files (background, chunked via QTimer) — deduped, with genre
 * Git HEAD hash is stored in SQLite to skip re-parse when unchanged.
 */

#include "browsers/browser-widget.h"
#include "browsers/browser-intent.h"
#include "core/connection.h"

#include <QVector>
#include <QSet>
#include <functional>

class MpdCommands;
class RadioCache;
class RadioBrowserApi;
class LocalM3uCatalog;
class RadioCacheValidator;
class RadioBrowserModel;
class RadioBrowserStationModel;
struct RawStation;
struct CachedStation;

class QTreeView;
class QTableView;
class QLineEdit;
class QComboBox;
class QPushButton;
class QSplitter;
class QLabel;
class QSortFilterProxyModel;
class QTimer;

/// Radio station browser tab.
class RadioBrowser : public BrowserWidget {
    Q_OBJECT
public:
    /** @brief Construct the radio browser.
     *  @param conn   MPD connection (for connection state).
     *  @param cmds   MPD commands (for queueing stations).
     *  @param cache  Shared radio station cache.
     *  @param api    Radio-browser.info API client.
     *  @param m3u    Local M3U catalog scanner.
     *  @param parent Qt parent widget. */
    explicit RadioBrowser(Connection *conn, MpdCommands *cmds,
                          RadioCache *cache, RadioBrowserApi *api,
                          LocalM3uCatalog *m3u,
                          QWidget *parent = nullptr);
    ~RadioBrowser() override;

    QString title() const override { return tr("Radio"); }
    QString iconName() const override { return QStringLiteral("radio"); }

    void onActivate() override;
    void onDeactivate() override;
    void onConnectionChanged(bool connected) override;

    /// Station intents from the right-panel selection (for context menu).
    QVector<BrowserIntent> stationIntents() const;

    /// The station table view (for context menu setup).
    QTableView *stationView() const { return stationView_; }

signals:
    /// Emitted when a station wants to show its info panel.
    void infoRequested(const QString &uri, const QString &name);

private slots:
    void onFacetSelected(const QModelIndex &proxyIndex);
    void onStationDoubleClicked(const QModelIndex &index);
    void onSearchTextChanged(const QString &text);
    void onRefreshClicked();
    void onClearClicked();
    void onValidateClicked();
    void onValidationProgress(int checked, int total);
    void onValidationFinished();
    void onSourceFilterChanged(int index);

    /// Timer tick for background subdirectory deep scan.
    void onM3uDeepTick();

private:
    void setupUi();
    void loadStationsForFacet(const QString &kind, const QString &value);
    void refreshCacheFromAllSources();
    void updateStatusText();
    void onRefreshComplete();

    // ── M3U scanning phases ─────────────────────────────────────────
    void startM3uScan(std::function<void()> onTaskDone);

    /// Parse root genre files (Phase 1, sync, fast).
    /// Schedule background deep scan (Phase 2).
    void startM3uDeepScan(QSet<QByteArray> seenUrls);

    /// Convert RawStation → CachedStation.
    static CachedStation rawToCached(const RawStation &rs);

    Connection *conn_;
    MpdCommands *cmds_;
    RadioCache *cache_;
    RadioBrowserApi *api_;
    LocalM3uCatalog *m3u_;

    // Models
    RadioBrowserModel *treeModel_;
    RadioBrowserStationModel *stationModel_;
    QSortFilterProxyModel *treeProxy_;
    QSortFilterProxyModel *stationProxy_;

    // Views
    QTreeView *treeView_;
    QTableView *stationView_;
    QSplitter *splitter_;

    // Toolbar
    QLineEdit *searchEdit_;
    QComboBox *sourceCombo_;
    QPushButton *refreshBtn_;
    QPushButton *clearBtn_;   ///< Clear all radio cache data
    QPushButton *validateBtn_;
    QLabel *statusLabel_;

    // Validator
    RadioCacheValidator *validator_;

    // Track whether we've loaded data this session
    bool dataLoaded_ = false;

    // Refresh state
    bool refreshing_ = false;

    // Source filter values
    QStringList sourceFilterValues_;

    // ── M3U deep scan state ─────────────────────────────────────────
    QTimer *m3uDeepTimer_ = nullptr;
    QVector<QString> m3uDeepFiles_;
    int m3uDeepIndex_ = 0;
    QSet<QByteArray> m3uDeepSeen_;   ///< URLs already in cache + new ones found
    int m3uDeepNewStations_ = 0;      ///< new stations found in this deep scan
};

#endif // RADIO_BROWSER_H
