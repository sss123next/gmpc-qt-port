#ifndef STREAM_BROWSER_H
#define STREAM_BROWSER_H

#pragma once

/**
 * @file stream-browser.h
 * @brief Streams tab — browse, search, and queue internet radio stations.
 *
 * Facet tree (online searches / genres / countries / languages) on the left,
 * station table on the right, search bar and refresh/validate buttons in the
 * toolbar.
 *
 * The Online branch holds the user's saved searches: a query is asked of every
 * online catalog the registry lists and the settings leave switched on
 * (OnlineCatalogList), the answers are deduplicated by URL and stored as a
 * snapshot (searches / search_stations), so the node still has its stations
 * after a restart and without the network.  The other three branches are facets
 * computed from whatever is in the cache.
 *
 * M3U scanning covers every repository in the registry (stream-constants.h),
 * one after another, and is two-phase per repository that had moved:
 *   1. Root genre files (fast, sync, ~16 ms) — the pass that knows genres
 *   2. Everything else (background, via QtConcurrent::run) — stations only
 * Each repository's git HEAD is stored as m3u_head_hash_<name>, so one that had
 * not moved is not re-parsed; the same URL found in two of them merges its
 * fields instead of the first parse winning.
 *
 * All SQLite writes and file I/O are offloaded to QThreadPool; the main
 * thread is never blocked during refresh.
 */

#include "browsers/browser-widget.h"
#include "browsers/browser-intent.h"
#include "core/connection.h"
#include "core/preflight.h"   // PreflightFinding — в сигнале preflightFinished
#include "streams/local-m3u-catalog.h"

#include <QHash>
#include <QPoint>
#include <QVector>
#include <functional>
#include <atomic>

class MpdCommands;
class StreamCache;
class RadioBrowserApi;
class OnlineCatalogList;
class StreamCacheValidator;
class StreamBrowserModel;
class StreamBrowserStationModel;
class PreflightReport;
struct RawStation;
struct CachedStation;

class QTreeView;
class QTableView;
class QLineEdit;
class QPushButton;
class QSplitter;
class QLabel;
class QSortFilterProxyModel;
class QTimer;
class QThreadPool;
/// Открытое соединение SQLite — его даёт читалке openWorkerDb(), чтобы не
/// тащить <sqlite3.h> в заголовок вкладки.
struct sqlite3;

/// What the pre-flight allowed for one M3U repository during this refresh.
/// The answer is per source on purpose: one repository being down costs that
/// repository, not the whole update.
struct M3uSourceGate {
    LocalM3uCatalog::Clone clone;
    /// There is something to scan: a working tree on disk, or a repository
    /// that answered and can be cloned.
    bool scan = true;
    /// The remote answered, so the clone may be brought up to date.
    bool git = true;
    /// Download the repository when it is not on disk yet.  Asked for on its
    /// own: agreeing to refresh is not agreeing to pull 2.4 GB per source, so
    /// confirmRefresh() puts the answer here and startM3uSources() obeys it.
    bool download = true;
};

/// Streams tab.
class StreamBrowser : public BrowserWidget {
    Q_OBJECT
public:
    /** @brief Construct the streams browser.
     *  @param conn   MPD connection (for connection state).
     *  @param cmds   MPD commands (for queueing stations).
     *  @param cache  Shared station cache.
     *  @param api    Radio-browser.info API client.  Нужен не поиску, а
     *               оптовому индексу: полный обход и фасеты умеет только
     *               radio-browser, и он же вызывается напрямую.  Поиск же
     *               смотрит на @p catalogs и не знает, кто в нём стоит.
     *  @param catalogs Онлайн-каталоги, которых спрашивает поиск, и что из них
     *               выключено.  nullptr — искать негде: поиск отвечает
     *               «нечего спрашивать», а не молча падает.
     *  @param m3u    Local M3U catalog scanner.
     *  @param parent Qt parent widget. */
    explicit StreamBrowser(Connection *conn, MpdCommands *cmds,
                          StreamCache *cache, RadioBrowserApi *api,
                          OnlineCatalogList *catalogs,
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
    /// Находки предпроверки перед обновлением — для вкладки Services: диалог
    /// предпроверки закрывается вместе с обновлением, а спрашивать «что с
    /// источниками?» будут и потом.
    void preflightFinished(const QVector<PreflightFinding> &findings);

private slots:
    void onFacetSelected(const QModelIndex &proxyIndex);
    void onStationDoubleClicked(const QModelIndex &index);
    void onSearchTextChanged(const QString &text);
    /// Поле фильтра снимка: режет то, что уже лежит в таблице.  Запросом в
    /// сервис это не оплачивается — строка запроса живёт отдельно.
    void onSnapshotFilterChanged(const QString &text);
    void onRefreshClicked();
    void onClearClicked();
    void onValidateClicked();
    void onValidationProgress(int checked, int total);
    void onValidationFinished(int checked, int total, bool ranToCompletion);
    /// Контекстное меню дерева: ⟳ / ✕ над узлом сохранённого поиска,
    /// «Обновить все» над корнем Online.
    void onTreeContextMenu(const QPoint &pos);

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
    /// Base directory the clones live in (where cloneAsync would put them).
    QString m3uBaseDir() const;
    /// Set the tab label and mirror the line into the window status bar.
    void announce(const QString &text, int timeoutMs = 6000);
    /// Lock/unlock the toolbar actions that must not overlap a refresh.
    void setBusyUi(bool busy);
    void updateStatusText();
    void onRefreshComplete();

    /// Re-query cache with facet + name filter for cross-5000-search.
    void reloadStationsWithFilter(const QString &query);

    /** @brief Читает список станций вне GUI-потока, показывает ответ на этом же.
     *
     *  @p query выполняется в worker-потоке на собственном соединении и обязан
     *  пользоваться статическими читалками StreamCache (экземплярные ходят в
     *  db_, который принадлежит GUI-потоку).  @p apply вызывается в GUI-потоке
     *  и только если заказ старше него не было.
     *
     *  Мера вещей (1.3 млн станций, Qt 6.12, sqlite 3.53.3): фасет страны —
     *  18 мс, без фасета — 78 мс, жанр — 296 мс, фасет + имя — 314 мс; и
     *  последнее — на каждое нажатие клавиши, когда включено «искать по мере
     *  ввода»: декодера у строки нет, textChanged ведёт в запрос сразу.
     *  Остальные читалки остались в GUI-потоке, потому что дороже переспроса
     *  ничего и не стоят: stats() — 7 мс, дерево фасетов — 7 мс, пакет
     *  валидатора — 1.3 мс (после idx_alive_check), снимок поиска — 58 мс с
     *  20000 строк. */
    void readStationsAsync(std::function<QVector<CachedStation>(struct sqlite3 *)> query,
                           std::function<void(const QVector<CachedStation> &)> apply);
    /** @brief Делает недействительным ответ читалки, заказанный до этого момента.
     *
     *  Обязательна везде, где таблица заполняется мимо readStationsAsync:
     *  ответ, который ещё в пути, иначе зальёт станции под узел, где их быть не
     *  должно (корень Online, результат сетевого поиска, удалённый узел). */
    void dropStationReads() { stationReadSeq_.fetch_add(1, std::memory_order_relaxed); }
    /** @brief Кладёт строки в таблицу станций напрямую, снимая предваряющий их
     *         заказ читалки.  Единственный способ заполнить таблицу не из
     *         продолжения readStationsAsync — обходить его нельзя. */
    void setStationsDirect(const QVector<CachedStation> &rows);

    // ── Online search (the Online branch) ─────────────────────────────
    /// Whether an online search may spend a request on it.
    enum class SearchMode {
        /// Тот же текст, что уже спрашивали, поднимается из SQLite; в сеть
        /// не ходим, пока снимка нет.
        CacheFirst,
        /// Спросить сервисы в любом случае: узел обновляют по ⟳ или «Update all».
        Network,
    };

    /** @brief Asks every switched-on catalog of OnlineCatalogList for @p query
     *         and stores the answer as that query's snapshot.
     *  @param done  Called on the main thread once the answer is in: whether a
     *               snapshot was written and which search it belongs to.  When
     *               no catalog answered nothing is written at all, so a failed
     *               refresh leaves the previous snapshot alone.
     *  @param mode  CacheFirst serves an existing snapshot straight from SQLite
     *               and asks nothing of the network; Network always re-asks and
     *               replaces the snapshot. */
    void runOnlineSearch(const QString &query,
                         std::function<void(bool saved, int searchId)> done = {},
                         SearchMode mode = SearchMode::CacheFirst);
    /// Puts the snapshot of @p searchId into the station table.
    void loadSearchResults(int searchId);
    /// Writes the «n of m» line for the snapshot now in the table, counting the
    /// rows the filter left.  Recomputes nothing from the database.
    void announceSearchStatus();
    /// Строка «это прошлый ответ, а не свежий» для узла сохранённого поиска.
    /// Нужна двум местам: продолжению читалки снимка и ветке, где читалки не
    /// было вовсе — узел уже выбран, currentChanged не родится.
    static QString keptSnapshotText(const QString &query, int rows);
    /// Re-runs the query behind a saved search, replacing its snapshot.
    void refreshSearch(int searchId);
    /// Re-runs every saved search, one after another, paced by the API queue.
    void refreshAllSearches();
    /// Drops a saved search and its snapshot.
    void removeSearch(int searchId);
    /// The query text behind a saved search; empty when there is no such id.
    QString savedSearchQuery(int searchId) const;
    /** @brief Expands the Online root and selects the node of @p searchId.
     *  @return false when there was no node to select — the caller then has to
     *          put the snapshot into the table itself, selection being the only
     *          thing that normally does it. */
    bool selectSearchNode(int searchId);

    // ── M3U scanning phases ─────────────────────────────────────────
    /// git per allowed source (clone or pull), then one parse wave over all of
    /// them: the same URL in two catalogs is merged by the upsert, not by a
    /// first-write-wins rule here.
    void startM3uSources(std::function<void()> onTaskDone);

    /// Root genre files of @p clones (sync, fast), then the deep scan.
    void startM3uScan(const QVector<LocalM3uCatalog::Clone> &clones,
                      std::function<void()> onTaskDone);

    /// Parse what each of @p clones contributes below its root genre files.
    void startM3uDeepScan(const QVector<LocalM3uCatalog::Clone> &clones);

    /// Launch the producer-consumer deep scan with N parser threads + 1 writer.
    /// @p sourceOf maps a playlist path to the repository tag its stations get.
    void startM3uDeepScanPhase2(const QVector<QStringList> &groups,
                                int nGroups,
                                const QString &dbPath,
                                int totalStations,
                                const QHash<QString, QByteArray> &sourceOf);

    /// Writes the HEADs a finished scan promised into m3u_head_hash_<source>.
    /// Deferred to the end of the deep scan so an interrupted one does not leave
    /// a source looking parsed when it is only half parsed.
    void flushM3uHeadHashes();

    /// Convert RawStation → CachedStation.
    static CachedStation rawToCached(const RawStation &rs);

    Connection *conn_ = nullptr;
    MpdCommands *cmds_ = nullptr;
    StreamCache *cache_ = nullptr;
    RadioBrowserApi *api_ = nullptr;
    /// Онлайн-каталоги поиска.  Не владеется: их держит MainWindow, которому
    /// они переживают и это окно, и панель источников.
    OnlineCatalogList *catalogs_ = nullptr;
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
    /// Режет уже загруженный снимок; виден только под узлом сохранённого поиска,
    /// потому что строка запроса после снятия лимита содержит запрос, а не фильтр.
    QLineEdit *snapshotFilter_ = nullptr;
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
    /// Разрешение на источник по итогам предпроверки этого обновления.
    /// Отказ по источнику, не по всему обновлению: жив один — обновляем его.
    bool apiAllowed_ = true;
    QVector<M3uSourceGate> m3uGates_;
    /// HEAD a scan reached, per source, kept until the deep scan is over —
    /// empty value means git could not be asked and the source will parse again.
    QHash<QString, QString> pendingHeadHash_;
    qint64 apiTotalExpected_ = 0;    ///< Server's station count, 0 when unknown
    int apiRetries_ = 0;             ///< Requests retried by the API client
    bool apiFetchFailed_ = false;    ///< A request gave up — cache is partial

    // ── Фоновые читалки списка станций ────────────────────────────────
    /// Свой пул, не global(): только его можно опустошить вместе с вкладкой, не
    /// сняв очередь писателей M3U-скана (см. readStationsAsync).
    QThreadPool *stationReads_ = nullptr;
    /// Поколение заказа: ответ младшего поколения не показывается.
    std::atomic<quint64> stationReadSeq_{0};

    // Current facet selection (for DB-level search)
    QString currentFacetKind_;
    QString currentFacetValue_;
    int currentFacetTotal_ = 0;

    // Online search state
    bool onlineSearching_ = false;      ///< one query in flight at a time
    int activeSearchId_ = 0;            ///< whose snapshot the table is showing
    /// Строк в этом снимке до фильтра — знаменатель «n из m», чтобы не перечитывать
    /// БД на каждое нажатие клавиши в поле фильтра.
    int activeSearchTotal_ = 0;
    /// Запрос, ради которого подняли готовый снимок: следующая читалка снимка
    /// обязана подписать его «это прошлый ответ», а не «свежий».  Забирается в
    /// момент заказа — см. StreamBrowser::loadSearchResults.
    QString snapshotKeptQuery_;
    QVector<int> searchQueue_;          ///< «Обновить все»: ids still to refresh

    // Search-as-you-type connection tracking
    QMetaObject::Connection searchTextChangedConn_;
};

#endif // STREAM_BROWSER_H
