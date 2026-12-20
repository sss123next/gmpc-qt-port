#pragma once

/**
 * @file mainwindow.h
 * @brief Main application window.
 *
 * Contains the full UI layout: menu bar, control bar, sidebar with
 * browser stack, status bar, and system-tray icon.  Owns the central
 * Connection, MpdCommands, PlaylistModel, and MetadataManager
 * instances.
 */

#include <QMainWindow>
#include <QPointer>
#include <QStackedWidget>
#include <QTabBar>
#include <QTreeView>
#include <QLabel>
#include <QTimer>
#include <QAbstractNativeEventFilter>
#include <functional>

#if !defined(Q_OS_WIN)
#include <xcb/xcb_keysyms.h>
#endif

#include "browsers/browser-intent.h"
#include "core/connection.h"
#include "core/track-key.h"
#include "streams/station-source.h"   // OnlineCatalogList — член класса ниже

// Used by MediaKeyFilter::dispatchAction — enum class with int backing,
// forward-declaration is sufficient for pointer/parameter usage.
enum class MediaKeyAction : int;

class MpdCommands;
class PlaylistModel;
class ControlBar;
class StatusBar;
class TrayIcon;
class ServerMenu;
class MiniPlayer;
class BrowserStack;
class DatabaseBrowser;
class CurrentPlaylist;
class FileBrowser;
class SearchBrowser;
class PlaylistEditor;
class NowPlaying;
class ServerInfoDialog;
class MetadataManager;
class CoverWidget;
class SongInfo;
class VolumeWidget;
class MprisPlayer;
class ConnectionTarget;
class IdleWatcher;
class QueueSync;
class ServerInfoLoader;
class PlayerLocality;

// Streams
class StreamCache;
class RadioBrowserApi;
class LocalM3uCatalog;
class StreamBrowser;
class StreamServicesPanel;

/// Top-level window composing all UI panels.
class MainWindow : public QMainWindow {
    Q_OBJECT

    /// Intercepts media-key events from the platform's windowing system.
    ///   - X11:   XF86Audio* keysyms via xcb
    ///   - Win:   WM_APPCOMMAND
    ///   - Wayland: bail out (covered by MPRIS + IPC)
    class MediaKeyFilter : public QAbstractNativeEventFilter {
    public:
        explicit MediaKeyFilter(MpdCommands *cmds);
        ~MediaKeyFilter() override;
        bool nativeEventFilter(const QByteArray &eventType,
                               void *message, qintptr *result) override;
    private:
        /** @brief Dispatch a resolved MediaKeyAction to the right MpdCommands call.
         *  @return true if the action was handled (consumed). */
        bool dispatchAction(MediaKeyAction action);

        MpdCommands *cmds_ = nullptr;
#if !defined(Q_OS_WIN)
        xcb_key_symbols_t *keysyms_ = nullptr;
#endif
    };
    friend class MediaKeyFilter;

public:
    explicit MainWindow(QWidget *parent = nullptr);
    /// Отключает все сигналы ДО того, как Qt начнёт разрушать детей в ~QObject.
    /// Это предотвращает ASSERT, когда дочерний объект испускает сигнал при своём
    /// разрушении, а vtable MainWindow уже переключена на базовый класс.
    ~MainWindow() override;

    /// The shared MPD connection.
    Connection *connection() const { return conn_; }
    /// Transport-level command helper.
    MpdCommands *commands() const { return cmds_; }

    // ── IPC-handler slots ───────────────────────────────────────────────
    /// Show and raise the main window.
    void showWindow();
    /// Hide the main window (minimise to tray if tray enabled).
    void hideWindow();
    /// Toggle window visibility.
    void toggleVisibility();
    /// Quit the application gracefully.
    void handleIpcQuit();
    /// Show a tray notification with current song info.
    void handleIpcShowNotification();
    /// Handle a URL from IPC (stream or easycommand url) — delegates to addUrl.
    void handleIpcUrl(const QString &url);

    /// Show the preferences dialog.
    void showPreferences();

private slots:
    /// Called when the MPD connection is established.
    void onConnected();
    /// Called when the MPD connection is lost.
    void onDisconnected();
    /// Called on every MPD status update (play state, volume, etc.).
    void onStatusChanged(const Connection::Status &s);
    /** @brief Продолжение onStatusChanged после async currentSong (или сразу). */
    void continueStatusUpdate(const Connection::Status &s, bool isStream,
                              const SongEntry *song, bool playing);

    /// Показать (или поднять уже открытое) окно «Server Information».
    void showServerInfo();

    /** @brief Спрасить адрес и отдать его серверу (`load`).
     *
     *  Оригинал держал это командой `gmpc url`; пункт меню — то же действие
     *  без IPC, которого у нас пока нет.
     */
    void showAddUrl();
    /// Сохранить очередь как список (`save`) — спрашивает имя окном.
    void saveCurrentQueue();
    /// Очистить очередь с подтверждением (`clear`).
    void clearCurrentQueue();

    /// Show the About dialog.
    void showAbout();

protected:
    void closeEvent(QCloseEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

private:
    void setupUi();
    void setupMenuBar();
    void setupCentralArea();
    void setupBrowserTabs();
    void connectSignals();
    /// Стартовое автоподключение: задержка повтор + намерение из настроек.
    void tryAutoConnect();

    /** @brief Ответ на действие из меню «Server»: строка состояния или пузырь трея.
     *
     *  Скрытое окно строку состояния не показывает, а пункты того же меню жмут
     *  и из трей-иконки — молчание съело бы и «задача начата», и отказ «нет
     *  подключения».  Одно правило на все ответы меню, включая «Reconnecting to».
     */
    void showServerNotice(const QString &text);

    Connection *conn_ = nullptr;
    /** @brief Намерение подключения: чей адрес действителен (активный профиль
     *         или ручные настройки) и когда из-за его смены пора переподключаться.
     *
     *  Единственный читатель `Config::host()/profiles()/activeProfile()` в
     *  интерфейсе: раньше эти значения читали три места и расходились на первой
     *  же смене профиля (см. core/connection-target.h). */
    ConnectionTarget *target_ = nullptr;
    MpdCommands *cmds_ = nullptr;
    /// Слушатель событий MPD на отдельном соединении (см. core/idle-watcher.h).
    IdleWatcher *idle_ = nullptr;
    PlaylistModel *playlistModel_ = nullptr;
    /// Зеркало очереди вне GUI-потока: listqueue целиком и дифф plchanges (7.2).
    QueueSync *queueSync_ = nullptr;
    /// Данные окна статистики в своём потоке: переживает само окно, окно — его.
    ServerInfoLoader *serverLoader_ = nullptr;
    /// Локален ли плеер — можно ли читать его файлы с диска (core/player-locality.h).
    PlayerLocality *locality_ = nullptr;
    /// Каталог, который в настройках лежит ответом сервера (а не введён руками).
    /// Нужен, чтобы отличить «спрашивать не о чем» от «это воля пользователя — её
    /// не перезаписываем»: на второй про `config` уже непустой настройке.
    QString musicDirFromServer_;
    MetadataManager *metadataMgr_ = nullptr;

    // Browser navigation
    QTabBar *tabBar_ = nullptr;                 ///< Breadcrumb tabs above central stack.
    QStackedWidget *centralStack_ = nullptr;    ///< Right panel stacked browsers.
    BrowserStack *browserStack_ = nullptr;      ///< Enable/activate lifecycle of the browsers.

    // Browsers
    CurrentPlaylist *currentPlaylist_ = nullptr;
    DatabaseBrowser *databaseBrowser_ = nullptr;
    FileBrowser *fileBrowser_ = nullptr;
    SearchBrowser *searchBrowser_ = nullptr;
    PlaylistEditor *playlistEditor_ = nullptr;
    NowPlaying *nowPlaying_ = nullptr;   ///< Страница «Now Playing»: крупная обложка и лирика.
    StreamBrowser *streamBrowser_ = nullptr;  ///< Streams tab.
    /// Вкладка источников стримов: состояние radio-browser и каждого M3U-репозитория.
    StreamServicesPanel *servicesPanel_ = nullptr;
    QPointer<ServerInfoDialog> serverInfo_;  ///< Окно статистики; живёт само (WA_DeleteOnClose).

    // Bars
    ControlBar *controlBar_ = nullptr;  ///< Transport buttons + cover + info + volume.
    StatusBar *statusBar_ = nullptr;  ///< Connection indicator + messages.
                                      ///< Set after setupCentralArea() runs.

    // Widgets embedded in ControlBar (owned by MainWindow)
    CoverWidget *coverWidget_ = nullptr;
    SongInfo *songInfo_ = nullptr;
    VolumeWidget *volumeWidget_ = nullptr;

    // Tray
    TrayIcon *trayIcon_ = nullptr;      ///< System-tray icon with popup menu.
    MiniPlayer *miniPlayer_ = nullptr;  ///< Borderless mini-player window.
    /// Пункты меню «Server»: одним кодом вешаются и в строку меню, и в трей.
    ServerMenu *serverMenu_ = nullptr;

    // MPRIS
    MprisPlayer *mpris_ = nullptr;

    // Streams
    StreamCache *streamCache_ = nullptr;
    RadioBrowserApi *radioBrowserApi_ = nullptr;
    LocalM3uCatalog *localM3uCatalog_ = nullptr;
    /** @brief Онлайн-каталоги, которых спрашивает поиск, и что из них выключено.
     *
     *  Список лежит здесь, а не в браузере: спрашивают его и вкладка Streams,
     *  и вкладка Sources, и слово «выключено» на двоих одно — иначе панель
     *  показывала бы живой каталог, который поиск уже не зовёт.  Клиенты —
     *  дети этого окна, поэтому живут и умирают вместе с ним. */
    OnlineCatalogList onlineCatalogs_;

    // Keyboard shortcuts
    void setupShortcuts();
    void setupMediaKeys();

    // ── Zoom / Fullscreen ───────────────────────────────────────────────▲
    void setupZoomLevels();         ///< Ctrl+Plus/Minus zoom control.
    void setZoomLevel(int level);   ///< 0=full, 1=no-sidebar, 2=compact.
    void toggleFullscreenOverlay(); ///< F12 handler with auto-hide.

    // ── Контекстные меню браузеров ────────────────────────────────────────
    /** @brief Подвешивает контекстное меню на дерево браузера.
     *  @param gatherIntents возвращает намерения выделенных строк; состав пунктов и их
     *         активность считает menuActionsFor(), а не очередная ветка «если это БД».
     */
    void setupBrowserContextMenu(QAbstractItemView *view,
                                 std::function<QVector<BrowserIntent>()> gatherIntents);

    /** @brief Меню целиком: Play / Add / Replace / Open folder / Copy path.
     *  Вынесено из лямбды — состав пунктов должен читаться без мыши.
     */
    void showBrowserMenu(QAbstractItemView *view, const QPoint &pos,
                         const QVector<BrowserIntent> &intents);

    /// Добавляет строки в очередь: трэк и каталог — `add`, список — `load`, группа — `findadd`.
    void addIntentsToQueue(const QVector<BrowserIntent> &intents);

    /** @brief Открывает окно «Song Info» для трэка по его URI.
     *  Теги достаёт сервер (в намерении строки есть только путь), лирику — диалог. */
    void showSongInfo(const QString &uri);

    /** @brief Активация строки браузера двойным кликом (row-activated оригинала).
     *  @param activate вызывается с индексом вида; команды отдаёт MpdCommands.
     */
    void setupBrowserActivation(QAbstractItemView *view,
                                std::function<void(QModelIndex)> activate);

    bool fullscreen_ = false; ///< Whether the window is fullscreen.
    int zoomLevel_ = 0;       ///< Current zoom level (0/1/2).
    QTimer *overlayTimer_ = nullptr; ///< Auto-hide timer for fullscreen.

protected:
    void mouseMoveEvent(QMouseEvent *event) override;

    // Cached track key for change detection (handles stream tag mutations).
    TrackKey lastTrackKey_;

    // Cached song-id to avoid redundant cover/songinfo updates.
    int lastSongId_ = -1;
    /// Last known MPD state (for resume detection).
    int lastState_ = MPD_STATE_UNKNOWN;
    /// Last known database update job id (0 = none).
    int lastUpdateId_ = 0;
    /// Last known current song (kept even when model is cleared in LMM).
    SongEntry lastSong_;
    /// Last volume applied to the widget, so a drag is not fought by polling.
    int lastVolume_ = -1;

    /** @brief Set when the user issues an explicit Quit (tray menu, IPC).
     *  closeEvent() checks this flag to bypass the close-to-tray behaviour
     *  — Quit means exit, not hide. */
    bool quitting_ = false;
};

