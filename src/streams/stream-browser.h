#ifndef STREAM_BROWSER_H
#define STREAM_BROWSER_H

#pragma once

/**
 * @file stream-browser.h
 * @brief Streams tab — browse, search, and queue internet radio stations.
 *
 * Facet tree (genres / countries / languages) on the left, station table on
 * the right, search bar and refresh/validate buttons in the toolbar.
 *
 * M3U scanning is two-phase:
 *   1. Root genre files (fast, sync, ~16 ms) — 25K stations with genre
 *   2. All other .m3u files (background, via QtConcurrent::run) — deduped
 * Git HEAD hash is stored in SQLite to skip re-parse when unchanged.
 *
 * All SQLite writes and file I/O are offloaded to QThreadPool; the main
 * thread is never blocked during refresh.
 */

#include "browsers/browser-widget.h"
#include "browsers/browser-intent.h"
#include "core/connection.h"

#include <QVector>
#include <functional>
#include <atomic>

class MpdCommands;
class StreamCache;
class RadioBrowserApi;
class LocalM3uCatalog;
class StreamCacheValidator;
class StreamBrowserModel;
class StreamBrowserStationModel;
class PreflightReport;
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

/// Streams tab.
class StreamBrowser : public BrowserWidget {
    Q_OBJECT
public:
    /** @brief Construct the streams browser.
     *  @param conn   MPD connection (for connection state).
     *  @param cmds   MPD commands (for queueing stations).
     *  @param cache  Shared station cache.
     *  @param api    Radio-browser.info API client.
     *  @param m3u    Local M3U catalog scanner.
     *  @param parent Qt parent widget. */
    explicit StreamBrowser(Connection *conn, MpdCommands *cmds,
                          StreamCache *cache, RadioBrowserApi *api,
                          LocalM3uCatalog *m3u,
                          QWidget *parent = nullptr);
    ~StreamBrowser() override;

    QString title() const override { return tr("Streams"); }
    QString iconName() const override { return QStringLiteral("radio"); }

    void onActivate() override;
    void onDeactivate() override;
    void onConnectionChanged(bool connected) override;

    /// Station intents from the right-panel selection (for context menu).
    QVector<BrowserIntent> stationIntents() const;

    /// The station table view (for context menu setup).
    QTableView *stationView() const { return stationView_; }

    /// Called on the main thread when the M3U deep scan pipeline finishes.
    void onM3uDeepScanDone(qint64 stationsWritten);

    /// Toggle search-as-you-type behaviour (called from MainWindow on config load).
    void setSearchAsType(bool on);

signals:
    /// Emitted when a station wants to show its info panel.
    void infoRequested(const QString &uri, const QString &name);
    /// Transient message for the window status bar, so refresh progress is
    /// visible while another tab is showing.
    void statusMessage(const QString &msg, int timeoutMs);

private slots:
    void onFacetSelected(const QModelIndex &proxyIndex);
    void onStationDoubleClicked(const QModelIndex &index);
    void onSearchTextChanged(const QString &text);
    void onRefreshClicked();
    void onClearClicked();
    void onValidateClicked();
    void onValidationProgress(int checked, int total);
    void onValidationFinished(int checked, int total, bool ranToCompletion);
    void onSourceFilterChanged(int index);

private:
    void setupUi();
    void loadStationsForFacet(const QString &kind, const QString &value,
                              int totalCount = 0);
    /// Предпроверка перед обновлением: жив ли каждый источник.  Ответ
    /// приходит в confirmRefresh() — там и решение.
    void runRefreshPreflight();
    /// Диалог «что удалось, что нет, продолжаем?».  Здесь же рождаются
    /// флаги apiAllowed_/m3uScanAllowed_/m3uGitAllowed_.
    void confirmRefresh(const PreflightReport &report);
    void refreshCacheFromAllSources();
    /// Каталог M3U на диске (там же, где его заведёт cloneAsync).
    QString m3uRootDir() const;
    /// Set the tab label and mirror the line into the window status bar.
    void announce(const QString &text, int timeoutMs = 6000);
    /// Lock/unlock the toolbar actions that must not overlap a refresh.
    void setBusyUi(bool busy);
    void updateStatusText();
    void onRefreshComplete();

    /// Re-query cache with facet + name filter for cross-5000-search.
    void reloadStationsWithFilter(const QString &query);

    // ── M3U scanning phases ─────────────────────────────────────────
    void startM3uScan(std::function<void()> onTaskDone);

    /// Parse root genre files (Phase 1, sync, fast).
    /// Schedule background deep scan (Phase 2).
    void startM3uDeepScan();

    /// Launch the producer-consumer deep scan with N parser threads + 1 writer.
    void startM3uDeepScanPhase2(const QVector<QStringList> &groups,
                                int nGroups,
                                const QString &dbPath,
                                int totalStations);

    /// Convert RawStation → CachedStation.
    static CachedStation rawToCached(const RawStation &rs);

    Connection *conn_ = nullptr;
    MpdCommands *cmds_ = nullptr;
    StreamCache *cache_ = nullptr;
    RadioBrowserApi *api_ = nullptr;
    LocalM3uCatalog *m3u_ = nullptr;

    // Models
    StreamBrowserModel *treeModel_ = nullptr;
    StreamBrowserStationModel *stationModel_ = nullptr;
    QSortFilterProxyModel *treeProxy_ = nullptr;
    QSortFilterProxyModel *stationProxy_ = nullptr;

    // Views
    QTreeView *treeView_ = nullptr;
    QTableView *stationView_ = nullptr;
    QSplitter *splitter_ = nullptr;

    // Toolbar
    QLineEdit *treeSearch_ = nullptr;     ///< Filter facet names (left panel)
    QLineEdit *stationSearch_ = nullptr;  ///< Search stations (right panel)
    QComboBox *sourceCombo_ = nullptr;
    QPushButton *refreshBtn_ = nullptr;
    QPushButton *clearBtn_ = nullptr;   ///< Clear all stream cache data
    QPushButton *validateBtn_ = nullptr;
    QLabel *statusLabel_ = nullptr;

    // Validator
    StreamCacheValidator *validator_ = nullptr;

    // Track whether we've loaded data this session
    bool dataLoaded_ = false;

    // Refresh state
    bool refreshing_ = false;
    bool deepScanPending_ = false;   ///< Phase 2 deep scan is running in background
    bool m3uCloneApproved_ = false;  ///< This refresh was confirmed with the clone in view
    /// Разрешение на источник по итогам предпроверки этого обновления.
    /// Отказ по источнику, не по всему обновлению: жив один — обновляем его.
    bool apiAllowed_ = true;
    bool m3uScanAllowed_ = true;
    bool m3uGitAllowed_ = true;
    qint64 apiTotalExpected_ = 0;    ///< Server's station count, 0 when unknown
    int apiRetries_ = 0;             ///< Requests retried by the API client
    bool apiFetchFailed_ = false;    ///< A request gave up — cache is partial

    // Source filter values
    QStringList sourceFilterValues_;

    // Current facet selection (for DB-level search)
    QString currentFacetKind_;
    QString currentFacetValue_;
    int currentFacetTotal_ = 0;

    // Search-as-you-type connection tracking
    QMetaObject::Connection searchTextChangedConn_;
};

#endif // STREAM_BROWSER_H
