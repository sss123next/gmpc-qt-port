#include "mainwindow.h"
#include <optional>

#include "browser-stack.h"
#include "controlbar.h"
#include "statusbar.h"
#include "trayicon.h"
#include "server-menu.h"
#include "mini-player.h"
#include "preferences-dialog.h"

#include "core/connection.h"
#include "core/idle-watcher.h"
#include "core/mpd-commands.h"
#include "core/playlist-model.h"
#include "core/queue-sync.h"
#include "core/server-info-loader.h"
#include "core/player-locality.h"
#include "core/config.h"
#include "core/connection-target.h"
#include "core/track-key.h"
#include "core/stream-meta.h"

#include "metadata/metadata-manager.h"
#include "widgets/cover-widget.h"
#include "widgets/song-info.h"
#include "widgets/volume-widget.h"

#include "browsers/current-playlist.h"
#include "browsers/database-browser.h"
#include "browsers/file-browser.h"
#include "browsers/search-browser.h"
#include "browsers/playlist-editor.h"
#include "browsers/now-playing.h"

#include "gui/add-url-dialog.h"
#include "gui/server-info-dialog.h"
#include "gui/song-info-dialog.h"
#include "gui/track-info-window.h"

#include "browsers/database-track-model.h"
#include "browsers/music-database-model.h"
#include "browsers/file-system-model.h"

#include "streams/stream-cache.h"
#include "streams/radio-browser-api.h"
#include "streams/local-m3u-catalog.h"
#include "streams/radio-browser-source.h"
#include "streams/somafm-source.h"
#include "streams/icecast-yp-source.h"
#include "streams/stream-constants.h"
#include "streams/stream-browser.h"
#include "streams/stream-services-panel.h"

#include "tools/mem.h"

#ifndef Q_OS_WIN
#include "mpris/mpris-player.h"
#endif

#include <functional>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QUrl>
#include <QMenuBar>
#include <QMouseEvent>
#include <QLabel>
#include <QVBoxLayout>
#include <QShortcut>
#include <QMenu>
#include <QMessageBox>
#include <mpd/playlist.h>

#include <QCloseEvent>
#include <QFileInfo>
#include <QStandardPaths>

// Platform-specific includes for media-key interception
#include <qguiapplication_platform.h>       // QNativeInterface::QX11Application
#if defined(Q_OS_WIN)
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>                      // WM_APPCOMMAND, GET_APPCOMMAND_LPARAM, etc.
#endif
#if !defined(Q_OS_WIN)
#  include <xcb/xcb_keysyms.h>
#endif

namespace {

/** @brief Метка формата для строки состояния.
 *
 *  У локального файла это расширение.  У потока — нет: `QFileInfo` от
 *  `…/stream.mp3?listening_id=x` даёт `MP3?LISTENING_ID=X`, а от
 *  `…/radio/;` — пустоту.  Для радио берём опознанный кодек из того, что
 *  станция сообщила сама; не опознан — пустая строка, остальное допишет
 *  строка состояния битрейтом и частотой.
 */
QString formatLabelForSong(const SongEntry &song)
{
    if (!StreamMeta::isStreamUri(song.uri))
        return QFileInfo(song.uri).suffix().toUpper();

    if (QString codec = StreamMeta::codecFromUri(song.uri); !codec.isEmpty())
        return codec;
    return StreamMeta::codecFromStationName(song.name);
}

/** @brief Имена сохранённых списков на сервере.
 *
 *  Спрашиваются в момент открытия меню, а не держатся зеркалом: список мог измениться
 *  другим клиентом (idle-событие о правке файла списка приходит не всегда), а подменю
 *  «Add to Playlist» с устаревшими именами — это команды в никуда.
 */
QStringList storedPlaylistNames(Connection *conn)
{
    QStringList names;
    // handle тоже: у мок-соединения в юните сервера нет, а libmpdclient падает на NULL.
    if (!conn || !conn->isConnected() || !conn->hasHandle())
        return names;

    Connection::ResponseScope scope(*conn, "listplaylists");
    if (mpd_send_list_playlists(conn->raw())) {
        while (struct mpd_playlist *pl = mpd_recv_playlist(conn->raw())) {
            const QString path = QString::fromUtf8(mpd_playlist_get_path(pl));
            if (!path.isEmpty())
                names.append(path);
            mpd_playlist_free(pl);
        }
    }
    return names;
}

}  // namespace

// ── MediaKeyFilter ───────────────────────────────────────────────────────────

MainWindow::MediaKeyFilter::MediaKeyFilter(MpdCommands *cmds)
    : cmds_(cmds)
{
#if !defined(Q_OS_WIN)
    // X11: borrow Qt's own xcb connection to load the keysyms table.
    // On Wayland, QX11Application is null → keysyms_ stays nullptr →
    // nativeEventFilter bails out. MPRIS + IPC cover Wayland.
    if (auto *x11 = qApp->nativeInterface<QNativeInterface::QX11Application>())
        keysyms_ = xcb_key_symbols_alloc(x11->connection());
    // keysyms_ may be nullptr here (Wayland) — that's fine.
#endif
}

bool MainWindow::MediaKeyFilter::nativeEventFilter(
    const QByteArray &eventType, void *message, qintptr * /*result*/)
{
    // Respect the master switch — bail out when global hotkeys are disabled.
    if (!Config::instance().globalHotkeysEnabled())
        return false;

#if defined(Q_OS_WIN)
    // ── Windows: intercept WM_APPCOMMAND from media keyboards ───────────
    if (eventType == "windows_generic_MSG") {
        const auto *msg = static_cast<const MSG *>(message);
        if (msg->message != WM_APPCOMMAND)
            return false;

        const int cmd = GET_APPCOMMAND_LPARAM(msg->lParam);
        MediaKeyAction action = MediaKeyAction::None;
        switch (cmd) {
        case APPCOMMAND_MEDIA_PLAY:         action = MediaKeyAction::Play;     break;
        case APPCOMMAND_MEDIA_PAUSE:        action = MediaKeyAction::Pause;    break;
        case APPCOMMAND_MEDIA_PLAY_PAUSE:   action = MediaKeyAction::PlayPause; break;
        case APPCOMMAND_MEDIA_STOP:         action = MediaKeyAction::Stop;     break;
        case APPCOMMAND_MEDIA_NEXTTRACK:    action = MediaKeyAction::Next;     break;
        case APPCOMMAND_MEDIA_PREVIOUSTRACK: action = MediaKeyAction::Previous; break;
        // APPCOMMAND_MEDIA_REWIND (13) and APPCOMMAND_MEDIA_FAST_FORWARD (18)
        // are not mapped by default — the user can configure bindings through
        // the Preferences dialog only for X11 keysyms. Windows keeps the
        // fixed mapping above, which matches the XF86Audio defaults.
        default:
            return false;
        }
        return dispatchAction(action);
    }

#else // !Q_OS_WIN — Linux / Unix
    // ── X11: intercept xcb key events (XF86Audio* keys) ────────────────
    if (eventType == "xcb_generic_event_t") {
        if (!keysyms_)
            return false;

        auto *ev = static_cast<xcb_generic_event_t *>(message);
        if ((ev->response_type & 0x7f) != XCB_KEY_PRESS)
            return false;

        auto *kp = reinterpret_cast<xcb_key_press_event_t *>(ev);
        xcb_keycode_t *codes = xcb_key_symbols_get_keycode(keysyms_, kp->detail);
        if (!codes)
            return false;

        xcb_keysym_t ks = xcb_key_symbols_get_keysym(keysyms_, kp->detail, 0);
        free(codes);

        return dispatchAction(
            Config::instance().actionForKey(static_cast<quint32>(ks)));
    }
    // Wayland: fall through — no global key interception via native events.
    // Media keys are handled via MPRIS (org.mpris.MediaPlayer2) and/or
    // the IPC socket (gmpc-qt --next/--previous from the compositor config).
#endif

    return false;
}

bool MainWindow::MediaKeyFilter::dispatchAction(MediaKeyAction action)
{
    switch (action) {
    case MediaKeyAction::Play:
        cmds_->play(); return true;
    case MediaKeyAction::Pause:
        cmds_->pause(); return true;
    case MediaKeyAction::PlayPause:
        cmds_->togglePause(); return true;
    case MediaKeyAction::Stop:
        cmds_->stop(); return true;
    case MediaKeyAction::Next:
        cmds_->next(); return true;
    case MediaKeyAction::Previous:
        cmds_->previous(); return true;
    case MediaKeyAction::Rewind:
        cmds_->previous(); return true;
    case MediaKeyAction::Forward:
        cmds_->next(); return true;
    case MediaKeyAction::VolumeUp:
    case MediaKeyAction::VolumeDown:
    case MediaKeyAction::Mute:
        // Not wired yet — reserved for future VolumeWidget integration
        return false;
    case MediaKeyAction::None:
    default:
        return false;
    }
}

MainWindow::MediaKeyFilter::~MediaKeyFilter()
{
#if !defined(Q_OS_WIN)
    if (keysyms_)
        xcb_key_symbols_free(keysyms_);
#endif
}

// ── MainWindow ───────────────────────────────────────────────────────────────

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , conn_(new Connection(this))
    , cmds_(new MpdCommands(conn_, this))
    , idle_(new IdleWatcher(this))
    , playlistModel_(new PlaylistModel(this))
    , queueSync_(new QueueSync(this))
    , serverLoader_(new ServerInfoLoader(this))
    , locality_(new PlayerLocality(this))
{
    // Намерение подключения существует раньше, чем любое меню: и подменю владельцев
    // адреса (его галка), и пункт «Connect», и стартовое автоподключение спрашивают
    // адрес у него, а не у Config напрямую.
    target_ = new ConnectionTarget(conn_, this);

    // Пункты «Server» вешает один построитель: их принимает и строка меню (её
    // создаёт setupUi, то есть вызов обязан предшествовать ей), и меню трей-иконки,
    // которая строится гораздо позже.  Цель подключения передаётся сюда же: меню
    // рисует по ней список владельцев адреса (gui/server-menu.h).
    serverMenu_ = new ServerMenu(conn_, cmds_, target_, this);

    setupUi();
    connectSignals();
    tryAutoConnect();
}

MainWindow::~MainWindow()
{
    // explicit disconnect from known senders whose lambda connections
    // use this as context — QObject::disconnect() only removes
    // sender/receiver entries, not the context records in the sender's
    // list, so they survive into ~QObject where the vtable is already
    // promoted and the assertObjectType<MainWindow> check fails.
    // Use the static QObject::disconnect because Connection and other
    // subclasses may hide the member disconnect().
    QObject::disconnect(conn_, nullptr, this, nullptr);
    QObject::disconnect(idle_, nullptr, this, nullptr);
    QObject::disconnect(queueSync_, nullptr, this, nullptr);
    disconnect();
}

// ── UI construction ───────────────────────────────────────────────────────────

void MainWindow::setupUi()
{
    setWindowTitle(tr("gmpc-qt"));
    auto &cfg = Config::instance();
    resize(cfg.windowWidth(), cfg.windowHeight());

    // Restore position (if saved) and maximized state
    const int wx = cfg.windowX(), wy = cfg.windowY();
    if (wx >= 0 && wy >= 0)
        move(wx, wy);
    if (cfg.windowMaximized())
        showMaximized();

    setupMenuBar();
    setupShortcuts();
    setupMediaKeys();
    setupZoomLevels();

    auto *central = new QWidget(this);
    auto *layout = new QVBoxLayout(central);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    // ── Metadata manager ─────────────────────────────────────────────────
    const QString cacheDir = QStandardPaths::writableLocation(
        QStandardPaths::AppDataLocation);
    metadataMgr_ = new MetadataManager(cacheDir, QString(),
                                        cfg.discogsToken(),
                                        cfg.musicDirectory(), this);

    // ── Widgets for the control bar ──────────────────────────────────────
    coverWidget_ = new CoverWidget(this);
    coverWidget_->setMetadataManager(metadataMgr_);
    coverWidget_->hide();   // не встроен в layout — используется только как
                            // триггер загрузки обложек; без hide() висит в
                            // левом верхнем углу окна (особенно на Windows).
    songInfo_ = new SongInfo(this);
    volumeWidget_ = new VolumeWidget(this);
    connect(volumeWidget_, &VolumeWidget::volumeChanged,
            cmds_, &MpdCommands::setVolume);

    // ── Control bar at top ───────────────────────────────────────────────
    controlBar_ = new ControlBar(cmds_, songInfo_,
                                 volumeWidget_, this);
    layout->addWidget(controlBar_);

    // Content area: tab bar + stacked browsers
    setupCentralArea();
    setupBrowserTabs();

    auto *rightPanel = new QWidget(this);
    auto *rightLay = new QVBoxLayout(rightPanel);
    rightLay->setContentsMargins(0, 0, 0, 0);
    rightLay->setSpacing(0);
    rightLay->addWidget(tabBar_);
    rightLay->addWidget(centralStack_, 1);

    layout->addWidget(rightPanel, 1);

    // Status bar at bottom
    statusBar_ = new StatusBar(this);
    layout->addWidget(statusBar_);

    // Соединяем сигналы, которым нужен уже созданный statusBar_
    connect(playlistEditor_, &PlaylistEditor::statusMessage,
            statusBar_, &StatusBar::showMessage);
    // Refresh runs for minutes; mirror its milestones here, since the streams
    // tab's own label is hidden whenever another tab is active.
    connect(streamBrowser_, &StreamBrowser::statusMessage,
            statusBar_, &StatusBar::showMessage);

    setCentralWidget(central);

    // Tray icon (mainWindow = this for show/hide toggle)
    trayIcon_ = new TrayIcon(conn_, cmds_, serverMenu_, this, this);
    trayIcon_->setVisible(cfg.trayEnabled());

    // ── Borderless mini-player window (detached from tray) ────────────
    miniPlayer_ = new MiniPlayer(this);
    miniPlayer_->setMetadataManager(metadataMgr_);
    miniPlayer_->setStylePreset(
        static_cast<MiniPlayer::StylePreset>(cfg.trayPopupStyle()));
    miniPlayer_->setTimeoutSec(cfg.trayPopupTimeout());
    miniPlayer_->setShowCover(cfg.trayPopupShowCover());
    miniPlayer_->setShowButtons(cfg.trayPopupShowButtons());
    miniPlayer_->setPositionMode(
        static_cast<MiniPlayer::PositionMode>(cfg.miniPlayerPositionMode()));
    miniPlayer_->setTargetScreen(cfg.miniPlayerScreen());
    miniPlayer_->setMarginX(cfg.miniPlayerMarginX());
    miniPlayer_->setMarginY(cfg.miniPlayerMarginY());
    miniPlayer_->setDraggable(cfg.miniPlayerDraggable());
    miniPlayer_->setHideOnClick(cfg.miniPlayerHideOnClick());
    miniPlayer_->setOpacityPercent(cfg.miniPlayerOpacity());

    // Share QueueSync with CurrentPlaylist for Low Memory Mode.
    currentPlaylist_->setQueueSync(queueSync_);

    // Connect transport buttons
    connect(miniPlayer_, &MiniPlayer::playPauseClicked,
            cmds_, &MpdCommands::togglePause);
    connect(miniPlayer_, &MiniPlayer::stopClicked,
            cmds_, &MpdCommands::stop);
    connect(miniPlayer_, &MiniPlayer::nextClicked,
            cmds_, &MpdCommands::next);
    connect(miniPlayer_, &MiniPlayer::previousClicked,
            cmds_, &MpdCommands::previous);

    // Attach mini-player to tray for double-click and context-menu access.
    trayIcon_->setMiniPlayer(miniPlayer_);

    // MPRIS DBus interface
#ifndef Q_OS_WIN
    mpris_ = new MprisPlayer(conn_, cmds_, this);
#endif

    // Window start state: hidden trumps minimised, both override normal show.
    // hide() works with the tray (window goes into the tray); without a tray
    // the window is simply invisible — the user asked for it.
    if (cfg.startHidden()) {
        hide();
    } else if (cfg.startMinimized()) {
        showMinimized();
    } else {
        show();
    }
}

void MainWindow::setupMenuBar()
{
    auto *file = menuBar()->addMenu(tr("&File"));

    // ── Очередь: адрес, сохранение и очистка ─────────────────────────
    //
    // В оригинале это были команды (`gmpc url`, `save <имя>`, `clear`), а не пункты
    // меню; без IPC им место здесь — рядом с «Preferences», потому что все три
    // действуют на текущей очереди, как и она.
    QAction *addUrlAct = file->addAction(tr("Add &URL..."), this,
                                         &MainWindow::showAddUrl);
    QAction *saveQueueAct = file->addAction(tr("Save Queue as &Playlist..."),
                                            this, &MainWindow::saveCurrentQueue);
    QAction *clearQueueAct = file->addAction(tr("Clear &Queue"), this,
                                             &MainWindow::clearCurrentQueue);

    // Доступность считается при каждом откритии меню: соединение живёт своей
    // жизнью, а пустую очередь сохранять и чистить нечего.
    connect(file, &QMenu::aboutToShow, this,
            [this, addUrlAct, saveQueueAct, clearQueueAct] {
        const bool connected = conn_->isConnected();
        // Адрес отдавать серверу некому вне соединения; очередь пуста — сохранять
        // и чистить нечего. Число строк берём у модели: она зеркалит сервер.
        addUrlAct->setEnabled(connected);
        const bool hasQueue = connected && playlistModel_->rowCount({}) > 0;
        saveQueueAct->setEnabled(hasQueue);
        clearQueueAct->setEnabled(hasQueue);
    });

    file->addSeparator();
    file->addAction(tr("&Preferences..."), this, &MainWindow::showPreferences);
    file->addSeparator();

    // Переключатель владельца адреса (ручные настройки / `MPD_*` / профиль) отсюда
    // уехал в меню «Server»: исполняет его пункт «Connect», который живёт там, а
    // выбор в соседнем меню отвечал за то же намерение вдвоём с ним.
    // См. gui/server-menu.h.

    file->addAction(tr("&Quit"), QKeySequence::Quit, qApp, &QApplication::quit);

    auto *view = menuBar()->addMenu(tr("&View"));
    auto *miniAct = view->addAction(tr("&Mini Player"));
    miniAct->setCheckable(true);
    miniAct->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_M));
    miniAct->setEnabled(Config::instance().miniPlayerEnabled());
    QObject::connect(miniAct, &QAction::triggered, this, [this]() {
        if (!Config::instance().miniPlayerEnabled())
            return;
        if (miniPlayer_->isVisible()) {
            miniPlayer_->hide();
        } else {
            const SongEntry *song = playlistModel_->currentSong();
            if (song)
                miniPlayer_->showSong(song);
            else
                miniPlayer_->show();
        }
    });
    // Поп-ап ещё не создан на момент setupMenuBar() — setChecked пропускаем,
    // окно стартует скрытым, check state синхронизируется при первом клике.

    // ── Server menu ──────────────────────────────────────────────────────
    // Пункты строит ServerMenu: тот же список принимает и меню трей-иконки
    // (trayicon.cpp).  Здесь остались одни намерения — соединяться, выбирать
    // владельца адреса и показывать окно статистики умеет окно, а не меню.
    auto *server = menuBar()->addMenu(ServerMenu::title());
    serverMenu_->populate(server);

    // «Connect» применяет активное намерение — профиль или ручные настройки.
    // Раньше он всегда читал ручные настройки и потому возвращал к адресу из
    // настроек посреди выбранного профиля.
    connect(serverMenu_, &ServerMenu::connectRequested, this, [this] {
        target_->apply();
    });

    connect(serverMenu_, &ServerMenu::serverInfoRequested,
            this, &MainWindow::showServerInfo);

    // Выбор владельца адреса исполняет окно, а не меню: `selectProfile` меняет
    // намерение и начинает попытку подключения — то же самое делают Ok в
    // настройках и стартовое автоподключение.  Хозяин намерения один
    // (core/connection-target.h), меню только называет выбор.
    connect(serverMenu_, &ServerMenu::ownerSelected, this,
            [this](const QString &name) {
        // Выбор того же владельца адрес не меняет — соединение не трогаем.
        if (!target_->selectProfile(name))
            return;

        showServerNotice(tr("Reconnecting to %1…").arg(target_->describe()));
    });

    connect(serverMenu_, &ServerMenu::statusMessage, this,
            &MainWindow::showServerNotice);

    connect(serverMenu_, &ServerMenu::databaseOperationStarted, this,
            [this](int jobId) {
        statusBar_->setDbUpdating(jobId);
    });

    auto *help = menuBar()->addMenu(tr("&Help"));
    help->addAction(tr("&About"), this, &MainWindow::showAbout);
}

void MainWindow::showServerNotice(const QString &text)
{
    // Скрытое окно строку состояния не показывает, а «Update Database» из
    // трей-иконки жмут именно когда окно скрыто: без уведомления спрашивающий
    // не узнал бы ни «задача 3 начата», ни «нет подключения».  Настройка
    // trayNotify здесь ни при чём — спросивший действие услышит ответ в любом
    // случае, иначе выключенные уведомления съели бы и отказ.
    if (isVisible())
        statusBar_->showMessage(text);
    else if (trayIcon_ && trayIcon_->isVisible())
        trayIcon_->showMessage(tr("gmpc-qt"), text,
                               QSystemTrayIcon::Information, 5000);
}

void MainWindow::setupCentralArea()
{
    centralStack_ = new QStackedWidget(this);
    browserStack_ = new BrowserStack(centralStack_, this);

    currentPlaylist_ = new CurrentPlaylist(conn_, cmds_, playlistModel_, this);
    // Браузер базы получает команды: дерево и правая таблица читают сервер.
    databaseBrowser_ = new DatabaseBrowser(conn_, cmds_, this);
    databaseBrowser_->setMetadataManager(metadataMgr_);
    fileBrowser_     = new FileBrowser(conn_, this);
    // Команды нужны поиску для Enter/Insert: результат кладётся в очередь, а Ctrl+Insert
    // ею же её заменяет.
    searchBrowser_   = new SearchBrowser(conn_, cmds_, this);
    playlistEditor_  = new PlaylistEditor(conn_, cmds_, this);
    // Странице нужен менеджер метаданных: она единственный потребитель лирики.
    nowPlaying_      = new NowPlaying(this);
    nowPlaying_->setConnection(conn_);
    nowPlaying_->setMetadataManager(metadataMgr_);

    // ── Streams browser ────────────────────────────────────────────────
    streamCache_ = new StreamCache(this);
    const QString streamCachePath = QStandardPaths::writableLocation(
        QStandardPaths::CacheLocation) + QStringLiteral("/streams/streams.db");
    streamCache_->open(streamCachePath);

    radioBrowserApi_ = new RadioBrowserApi(this);

    // ── Онлайн-каталоги поиска ────────────────────────────────────────
    // Один объект на каталог реестра, заведённый здесь и больше нигде: поиск,
    // предпроверка и вкладка Sources смотрят в onlineCatalogs_ и не знают,
    // кто в нём стоит.  Порядок добавления — порядок вопросов и порядок строк
    // на вкладке.
    //
    // Каталоги, отвечающие одним дампом (SomaFM, Icecast YP), кладут его рядом
    // с базой стримов: без индекса на диске первый запрос платит сетью, а YP —
    // 9.4 МБ.  Тот же CacheLocation, что держит streams.db, — чтобы чистка
    // кэса вычищала и их.
    const QString catalogDir = QStandardPaths::writableLocation(
        QStandardPaths::CacheLocation) + QStringLiteral("/streams/catalog");
    auto *radioSource = new RadioBrowserSource(radioBrowserApi_, this);
    auto *somaSource = new SomaFmSource(this);
    auto *ypSource = new IcecastYpSource(this);
    somaSource->setCacheDir(catalogDir);
    ypSource->setCacheDir(catalogDir);
    onlineCatalogs_.add(radioSource);
    onlineCatalogs_.add(somaSource);
    onlineCatalogs_.add(ypSource);
    // Фолбэк — выключенные по умолчанию — знает реестр; Config отличает
    // «ключ не записан» от «записано пустое множество».
    onlineCatalogs_.setDisabled(Config::instance().streamServicesDisabled(
        kOnlineServicesOffByDefault()));

    localM3uCatalog_ = new LocalM3uCatalog(this);
    // Empty means the default base directory; every registry source then gets
    // its own subdirectory of it (see LocalM3uCatalog::clones()).
    localM3uCatalog_->setBaseDir(Config::instance().streamM3uPath());
    localM3uCatalog_->setDisabledSources(Config::instance().streamM3uDisabledSources());

    streamBrowser_ = new StreamBrowser(conn_, cmds_, streamCache_,
                                     radioBrowserApi_, &onlineCatalogs_,
                                     localM3uCatalog_, this);

    // Вкладка источников: отчёт предпроверки показывается один раз перед
    // обновлением и исчезает, а спросить «жив ли radio-browser» будут и потом.
    servicesPanel_ = new StreamServicesPanel(&onlineCatalogs_, radioBrowserApi_,
                                             localM3uCatalog_, this);
    connect(streamBrowser_, &StreamBrowser::preflightFinished,
            servicesPanel_, &StreamServicesPanel::reportFindings);

    // Apply search-as-you-type config.
    const bool searchLive = Config::instance().searchAsType();
    currentPlaylist_->setSearchAsType(searchLive);
    searchBrowser_->setSearchAsType(searchLive);
    databaseBrowser_->setSearchAsType(searchLive);
    fileBrowser_->setSearchAsType(searchLive);
    streamBrowser_->setSearchAsType(searchLive);
    // serverInfo_ ещё не создан — применится в showServerInfo().

    // Order here defines the stack index and must match setupBrowserTabs(),
    browserStack_->addBrowser(nowPlaying_);
    browserStack_->addBrowser(currentPlaylist_);
    browserStack_->addBrowser(databaseBrowser_);
    browserStack_->addBrowser(fileBrowser_);
    browserStack_->addBrowser(searchBrowser_);
    browserStack_->addBrowser(playlistEditor_);
    browserStack_->addBrowser(streamBrowser_);
    browserStack_->addBrowser(servicesPanel_);

    // Browsers start disabled; onConnected() hands them the connection.
    browserStack_->setConnected(conn_->isConnected());

    // ── Контекстные меню: намерения отдаёт сам браузер, состав пунктов — menuActionsFor
    setupBrowserContextMenu(databaseBrowser_->treeView(),
                            [this] { return databaseBrowser_->selectedIntents(); });
    // Правая таблица — те же действия, что у любого списка песен.
    setupBrowserContextMenu(databaseBrowser_->trackView(),
                            [this] { return databaseBrowser_->trackIntents(); });
    setupBrowserContextMenu(fileBrowser_->contentView(),
                            [this] { return fileBrowser_->contentIntents(); });
    setupBrowserContextMenu(fileBrowser_->treeView(),
                            [this] { return fileBrowser_->treeIntents(); });
    setupBrowserContextMenu(searchBrowser_->treeView(),
                            [this] { return searchBrowser_->selectedIntents(); });

    setupBrowserContextMenu(streamBrowser_->stationView(),
                            [this] { return streamBrowser_->stationIntents(); });

    // CurrentPlaylist needs no add-to-queue menu: its rows are already in the
    // queue.  It builds its own context menu (play/remove/move/clear/save).
    connect(currentPlaylist_, &CurrentPlaylist::infoRequested,
            this, &MainWindow::showSongInfo);

    // ── Двойной клик (row-activated оригинала) ────────────────────────
    setupBrowserActivation(searchBrowser_->treeView(), [this](const QModelIndex &idx) {
        auto *m = qobject_cast<SearchResultModel *>(
            const_cast<QAbstractItemModel *>(idx.model()));
        if (!m) return;
        const SearchResultItem *r = m->resultAt(idx.row());
        if (r && !r->uri.isEmpty()) cmds_->activateUri(r->uri);
    });

    // Правая панель файлов: каталог — навигация, трэк — играть, список — в очередь.
    setupBrowserActivation(fileBrowser_->contentView(), [this](const QModelIndex &idx) {
        switch (static_cast<FileNode::Type>(idx.data(FileSystemModel::TypeRole).toInt())) {
        case FileNode::Directory:
            fileBrowser_->enterDirectory(idx);
            break;
        case FileNode::Song:
            cmds_->activateUri(idx.data(FileSystemModel::UriRole).toString());
            break;
        case FileNode::Playlist:
            // Файл .m3u в файловой системе — это сохранённый список: load, а не addid.
            cmds_->loadStoredPlaylist(idx.data(FileSystemModel::UriRole).toString());
            break;
        default:
            break;   // Root — корень дерева, активировать нечего
        }
    });

    // Дерево базы: группа/альбом — собрать в очередь; правая таблица — играть трэк.
    setupBrowserActivation(databaseBrowser_->treeView(), [this](const QModelIndex &idx) {
        const auto constraints = databaseBrowser_->activationFor(idx);
        if (!constraints.isEmpty())
            cmds_->findAddSongs(constraints);
    });
    setupBrowserActivation(databaseBrowser_->trackView(), [this](const QModelIndex &idx) {
        const QString uri = idx.data(DatabaseTrackModel::UriRole).toString();
        if (!uri.isEmpty())
            cmds_->activateUri(uri);
    });
}

// ── Browser tabs ────────────────────────────────────────────────────────────

void MainWindow::setupBrowserTabs()
{
    tabBar_ = new QTabBar(this);
    tabBar_->addTab(tr("Now Playing"));
    tabBar_->addTab(tr("Current"));
    tabBar_->addTab(tr("Database"));
    tabBar_->addTab(tr("Files"));
    tabBar_->addTab(tr("Search"));
    tabBar_->addTab(tr("Playlist Editor"));
    tabBar_->addTab(tr("Streams"));
    tabBar_->addTab(tr("Services"));
    tabBar_->setExpanding(false);

    connect(tabBar_, &QTabBar::currentChanged, this, [this](int idx) {
        if (idx >= 0)
            browserStack_->setActiveIndex(idx);
    });

    connect(centralStack_, &QStackedWidget::currentChanged, this, [this](int idx) {
        tabBar_->blockSignals(true);
        tabBar_->setCurrentIndex(idx);
        tabBar_->blockSignals(false);
    });
}

// ── Signals ───────────────────────────────────────────────────────────────────

void MainWindow::connectSignals()
{
    connect(conn_, &Connection::connected, this, &MainWindow::onConnected);
    connect(conn_, &Connection::disconnected, this, &MainWindow::onDisconnected);
    connect(conn_, &Connection::statusChanged, this, &MainWindow::onStatusChanged);
    connect(conn_, &Connection::errorOccurred, this, [this](const QString &msg) {
        statusBar_->showMessage(tr("MPD: %1").arg(msg), 8000);
    });
    // Текст уже содержит контекст команды («lsinfo: …»), соединение при этом живое —
    // показываем как временное сообщение, не меняя индикатор подключения.
    connect(conn_, &Connection::commandFailed, this, [this](const QString &msg) {
        statusBar_->showMessage(tr("MPD: %1").arg(msg), 8000);
        if (Config::instance().lowMemoryMode())
            return;
        // Отказ команды означает, что локальная правка очереди (удаление, перенос) на
        // сервере не состоялась. Дифф такого не увидит — версии-то очереди совпадают,
        // поэтому нужен полный перечёт. Он редок и делается вне GUI-потока.
        queueSync_->reload();
    });

    // События MPD (6.7): слушатель держит своё соединение, поэтому статус можно
    // забирать мгновенно, не дожидаясь тика таймера. Polling никуда не делся —
    // он подстраховка, и Connection сам решает, как часто опрашивать, когда
    // событий нет (setIdleWatched). Деревья браузеров от перестройки базы сами не
    // меняются — они читают её по раскрытию узла; а вот размеры и время по тегам в
    // окне статистики устаревают молча, поэтому database|update адресован ему.
    connect(conn_, &Connection::connected, this, [this] {
        const MpdEndpoint endpoint{conn_->host(), conn_->port(),
                                   conn_->password(), conn_->timeoutMs()};
        idle_->setEndpoint(endpoint);
        idle_->start();
        // Очередь перечитывается в своём потоке: 65 тыс. позиций читаются ~914 мс, и в
        // GUI-потоке это зависшее окно (замер — PLAN.md). Заодно здесь, а не в
        // onConnected(): слот подключения зарегистрирован раньше этого обработчика, а
        // без адреса задача на перечтение просто не поставилась бы.
        queueSync_->setEndpoint(endpoint);
        if (!Config::instance().lowMemoryMode())
            queueSync_->reload();
        // Окно статистики читается в третьем потоке — см. core/server-info-loader.h.
        serverLoader_->setEndpoint(endpoint);
        // Проба локальности — в четвёртом потоке и на каждом подключении: каталог,
        // отданный сервером, здесь мог и не читаться, а гадать по имени нельзя.
        // Каталог к этому моменту уже мог прийти от MPD в onConnected() — слот
        // подключения зарегистрирован раньше этого обработчика.
        locality_->setEndpoint(endpoint);
        locality_->setMusicDir(Config::instance().musicDirectory());
        locality_->refresh();
    });
    connect(conn_, &Connection::disconnected, this, [this] {
        idle_->stop();
        queueSync_->reset();   // версия очереди прежнего соединения больше не действительна
        // Соединение worker'а живёт до конца задачи, а читать ему больше нечего.
        serverLoader_->cancel();
        locality_->reset();    // вердикт относится к оборванному подключению
    });

    // Итог пробы расходится по двум местам: строка состояния говорит о нём вслух,
    // а метаданные по нему решают, читать ли диск. Каталог, под которым файлы
    // действительно прочитались, важнее настройки — под ним и читаем.
    connect(locality_, &PlayerLocality::stateChanged, this,
            [this](const PlayerLocality::State &st) {
        const bool local = st.verdict == PlayerLocality::Verdict::Local;
        metadataMgr_->setPlayerLocal(local);
        if (local && !st.musicDir.isEmpty())
            metadataMgr_->setMusicDir(st.musicDir);

        // Подпись и подсказка строятся в StatusBar: там известно, какой из вердиктов
        // обязан выглядеть приговором, а какой — вопросом. Здесь же строку не собрать
        // без дублирования Reason — и именно так на Windows и рождалась ложная
        // «Remote player» там, где каталог был просто неизвестен.
        statusBar_->setPlayerLocality(st);
    });

    connect(idle_, &IdleWatcher::mixerChanged, conn_, &Connection::refreshNow);
    connect(idle_, &IdleWatcher::playerChanged, this, [this] {
        conn_->refreshNow();
        if (Config::instance().lowMemoryMode())
            return;
        // Теги играющего трэка `update` меняет через подсистему player, а не queue: без
        // этого диффа правка дошла бы только к следующему событию очереди. Лишний вызов
        // дешёв — worker сам увидит, что версия очереди не менялась.
        queueSync_->syncNow();
    });
    connect(idle_, &IdleWatcher::queueChanged, this, [this] {
        conn_->refreshNow();   // длина очереди и songid живут в status
        if (Config::instance().lowMemoryMode())
            return;
        queueSync_->syncNow(); // а сама очередь — диффом plchanges, не listqueue
    });
    // База перестраивается или уже перестроена (idle database|update): снимок в окне
    // статистики устарел. Сами перечитывать не станем — `count group` по большой базе
    // дороже всего остального idle, а перестройка идёт пачками событий. Только не
    // молчим: врать про размеры уже перестроенной базы окно не должно.
    connect(idle_, &IdleWatcher::databaseChanged, this, [this] {
        // Пустая база на момент подключения — не приговор «плеер далеко», а чаще «базы
        // ещё нет». Как только она появится, проба без доказательств имеет смысл.
        locality_->databaseChanged();

        // Check if a database update is in progress or just finished.
        // Должно выполняться до serverInfo_-guard: статус в статусбаре обязан
        // обновляться, даже если диалог статистики ни разу не открывали.
        if (conn_->isConnected()) {
            const Connection::Status st = conn_->fetchStatus();
            if (st.updateId > 0) {
                // Update still running — show/refresh the persistent label.
                statusBar_->setDbUpdating(st.updateId);
            } else if (lastUpdateId_ > 0) {
                // Update just completed — show brief "Database updated".
                statusBar_->setDbFinished();
            }
            lastUpdateId_ = st.updateId;
        }

        if (serverInfo_ == nullptr)
            return;
        serverInfo_->markStale();
    });

    connect(idle_, &IdleWatcher::watchingChanged, conn_, &Connection::setIdleWatched);

    // Очередь (7.2): worker присылает либо новый список, либо теги изменившихся строк.
    // Сбрасывать модель на обновлении тегов значит потерять выделение и прокрутку
    // очереди без всякой причины — состав-то прежний.
    connect(queueSync_, &QueueSync::queueReplaced, playlistModel_,
            [this](const QList<SongEntry> &songs, quint32) {
        // Страница очереди скрыта (Low Memory Mode): её модель и была урезана до
        // играющей строки затем, чтобы копии очереди в GUI-потоке не было. Запоздалый
        // ответ worker'а — не исключение: заявка на перечтение могла уйти за миг до
        // ухода со вкладки (worker читает 65 тыс. позиций ~914 мс), и список приехал бы
        // в уже освобождённую модель. На возврате onActivate() перечитает сам.
        if (Config::instance().lowMemoryMode()
            && browserStack_->activeBrowser() != currentPlaylist_)
            return;
        playlistModel_->setSongs(songs);
    });
    connect(queueSync_, &QueueSync::tagsRefreshed, playlistModel_,
            [this](const QList<SongEntry> &rows) {
        playlistModel_->applyTagsRefreshed(rows);
    });
    connect(queueSync_, &QueueSync::syncFailed, this, [this](const QString &msg) {
        // При разрыве соединения очередь не перечитать — о подключении уже сказал
        // индикатор, вторым сообщением он только мешал бы.
        if (conn_->isConnected())
            statusBar_->showMessage(tr("Queue: %1").arg(msg), 8000);
    });
}

void MainWindow::tryAutoConnect()
{
    // Задержка повтора из настроек, иначе спиннер «Reconnect delay» в
    // Preferences рисовал бы число, которое никто не читает.
    conn_->setReconnectBaseDelay(Config::instance().reconnectDelay());

    // Флаг спрашивается у намерения: у профиля он собственный, и «Connect
    // automatically», выставленная в профиле, раньше не значила ничего.
    if (!target_->autoConnect())
        return;

    // Нерабочий адрес — не причина молчать: failConnect вооружает backoff, и
    // плеер, поднятый раньше MPD, дождётся его сам. Раньше первая же неудача
    // оставляла приложение с красным индикатором до перезапуска.
    target_->apply();
}

void MainWindow::onConnected()
{
    // Адрес показывается всегда: «Connected» без «куда» на машине с несколькими
    // серверами ничего не сообщает, а в логе connection.cpp этот адрес уже есть.
    statusBar_->showConnected(ConnectionTarget::describeEndpoint(conn_->endpoint()));
    statusBar_->clearDbStatus();
    lastUpdateId_ = 0;
    // Очередь сюда приходит от QueueSync (см. connectSignals): перечитывать её здесь
    // означало бы стоять в GUI-потоке все ~914 мс на 65 тыс. позиций.
    browserStack_->setConnected(true);

    // ── Получаем music_directory от MPD для локального поиска обложек ──
    // Если пользователь не указал каталог в Preferences, используем то, что
    // возвращает сервер. Ответ кладётся в ту же настройку, что и воля пользователя,
    // поэтому просить его надо на каждом подключении, а не только когда настройка
    // пуста: после первого сервера она непустая всегда, и второй MPD проверялся бы
    // каталогом первого. Руку пользователя при этом не перекрываем — см. musicDirFromServer_.
    auto &cfg = Config::instance();
    const bool serverOwned = !musicDirFromServer_.isEmpty()
                          && cfg.musicDirectory() == musicDirFromServer_;
    if (cfg.musicDirectory().isEmpty() || serverOwned) {
        // Запрашиваем асинхронно; результат приходит через сигнал.
        auto conn = std::make_shared<QMetaObject::Connection>();
        *conn = connect(cmds_, &MpdCommands::musicDirectoryReady, this,
                [this, conn](const QString &mpdDir, bool valid) {
            disconnect(*conn);
            if (!valid) {
                // Почему сервер не отдал — уже написано в логе тем, кто получил
                // отказ (`config` отдаётся только локальному клиенту). Здесь важно
                // только то, что каталога нет: проба локальности тогда честно
                // скажет «не знаю» и попробует конфиг местного процесса MPD.
                qDebug() << "  music_directory от MPD не получен";
                return;
            }
            auto &cfg = Config::instance();
            cfg.setMusicDirectory(mpdDir);
            musicDirFromServer_ = mpdDir;
            metadataMgr_->setMusicDir(mpdDir);
            // Предыдущая проба локальности могла быть запущена с пустым
            // каталогом (его ещё не было в Config) и уже дала Remote.
            // Перезапускаем с настоящим каталогом от сервера.
            if (!mpdDir.isEmpty()) {
                locality_->setMusicDir(mpdDir);
                locality_->refresh();
            }
            qDebug() << "  music_directory from MPD:" << mpdDir;
        });
        cmds_->requestMusicDirectory();
    }
}

void MainWindow::onDisconnected()
{
    // Ждущий backoff — не «тишина», а «чиним»: без этой строки пользователь
    // не отличил бы потерянный сервер от выключенного автоподключения.
    statusBar_->showDisconnected(conn_->reconnectPending()
                                     ? tr("Retrying…") : QString());
    statusBar_->clearDbStatus();
    lastUpdateId_ = 0;
    browserStack_->setConnected(false);
    lastTrackKey_ = TrackKey{};   // сброс key — гарантирует обновление UI при реконнекте
    lastVolume_ = -1;
    songInfo_->clear();
    nowPlaying_->setSong(nullptr);
    playlistModel_->clear();
    // Очередь могла быть прочитана: строки освобождены в этой нити только что.
    releaseFreePages();
}

void MainWindow::onStatusChanged(const Connection::Status &s)
{
    // ControlBar намеренно не трогается здесь: ей нужен источник (поток или
    // файл), а он известен только после разбора играющего трэка ниже.
    statusBar_->updateStatus(s);

    // Volume used to be applied only when the song changed, so a change from
    // another client or MPRIS never reached the widget.  Applying it on every
    // status tick is safe because we skip values already shown.
    if (s.volume >= 0 && s.volume != lastVolume_) {
        lastVolume_ = s.volume;
        volumeWidget_->setVolume(s.volume);
    }

    // Database update completion detection (fallback when idle events are missed).
    if (lastUpdateId_ > 0 && s.updateId == 0) {
        statusBar_->setDbFinished();
    }
    lastUpdateId_ = s.updateId;

    // MPD alone decides which track plays: `songid` survives queue edits while
    // positions shift, so pass both and let the model resolve them.
    playlistModel_->setCurrentSong(s.songId, s.songPos);
    const SongEntry *song = playlistModel_->currentSong();

    const bool playing = s.state != MPD_STATE_STOP
                      && s.state != MPD_STATE_UNKNOWN;
    // Копия играющего трэка держится на случай, когда ответить нечем: в Low Memory
    // Mode очередь стоит на одной строке (или на нуле), а виджеты что-то должны
    // показывать. Источником истины она быть не может — теги в ней с того момента,
    // как модель в последний раз ответила, — поэтому ниже трэк переспрашивается.
    if (song)
        lastSong_ = *song;
    else if (playing && s.songId >= 0 && lastSong_.id == s.songId)
        song = &lastSong_;   // этот трэк сервер уже назвал, мы его уже вычитали

    // Живой `currentsong` нужен в двух случаях. Станция: MPD обновляет ICY-теги на
    // месте, не трогая запись очереди, — revision сдвинется только по живым тегам.
    // Незнакомый трэк: в Low Memory Mode очереди нет вовсе (вкладка свёрнута или её
    // не открывали), либо трэк добавили секунду назад и копия его ещё не вида. Без
    // этого интерфейсу оставался один трэк на всю игру: `lastSong_` не обновлялся,
    // TrackKey не двигался, и now playing с mini-player молчали, что бы ни играло.
    // Незнакомый трэк спрашиваем один раз на смену, а не каждый тик: теги файла
    // сервер на месте не меняет, а команда в GUI-потоке дважды в секунду на
    // удалённом сервере стоила бы подвешенным интерфейсом.
    bool isStream = song && StreamMeta::isStreamUri(song->uri);
    const bool unknownSong = playing && s.songId >= 0
                          && (!song || lastSong_.id != s.songId);
    if (playing && s.songId >= 0 && (isStream || unknownSong)) {
        // Асинхронный запрос живого currentsong; продолжение — в колбэке.
        const std::optional<SongEntry> initialSong = song
            ? std::make_optional(*song) : std::nullopt;

        auto *guard = new QMetaObject::Connection;
        *guard = connect(cmds_, &MpdCommands::currentSongReady, this,
            [this, guard, s, isStream, initialSong, playing](
                const SongEntry &live) {
                disconnect(*guard);
                delete guard;

                bool localIsStream = isStream;
                const SongEntry *songPtr = nullptr;

                if (live.id >= 0 || !live.uri.isEmpty()) {
                    lastSong_ = live;
                    lastSong_.id = s.songId;
                    songPtr = &lastSong_;
                    localIsStream = StreamMeta::isStreamUri(lastSong_.uri);
                } else if (localIsStream && initialSong.has_value()) {
                    lastSong_ = *initialSong;
                    songPtr = &lastSong_;
                } else if (initialSong.has_value()) {
                    lastSong_ = *initialSong;
                    songPtr = &lastSong_;
                }

                continueStatusUpdate(s, localIsStream, songPtr, playing);
            });
        cmds_->requestCurrentSong();
        return;
    }

    continueStatusUpdate(s, isStream, song, playing);
}

void MainWindow::continueStatusUpdate(
    const Connection::Status &s, bool isStream,
    const SongEntry *song, bool playing)
{

    // ICY складывает весь StreamTitle в один `Title`, поэтому Artist пуст и
    // ни кэш, ни провайдеры не могут ничего найти.  Правим только свою копию:
    // очередь обязана показывать ровно то, что прислал сервер.  Ревизия
    // считается уже после деления — сверяющие её (MPRIS, Now Playing) обязаны
    // видеть одно и то же представление тега.
    if (song == &lastSong_ && StreamMeta::isStreamUri(lastSong_.uri))
        StreamMeta::splitStreamTitle(lastSong_);

    // Панель управления узнаёт состояние последней: updateStatus() читает флаг
    // источника и по нему прячет шкалу перемотки, а узнать источник можно
    // только разобрав играющий трэк — то есть после ветки с `currentsong`.
    controlBar_->setStream(isStream);
    controlBar_->updateStatus(s);

    trayIcon_->updateStatus(s, song);

    // Only update song-dependent widgets when the song actually changes.
    // Uses TrackKey which includes revision for stream tag mutation detection.
    const int songId = song ? song->id : -1;
    TrackKey currentKey;
    if (song) {
        currentKey.songId = song->id;
        currentKey.uri    = song->uri;
        currentKey.revision = computeTrackRevision(*song);
    }

    // Detect resume from pause/stop — show mini-player even if same song.
    const bool resumed = lastState_ != MPD_STATE_PLAY
                      && lastState_ != MPD_STATE_UNKNOWN
                      && s.state == MPD_STATE_PLAY
                      && currentKey == lastTrackKey_;
    if (s.state != MPD_STATE_UNKNOWN)
        lastState_ = s.state;

    if (currentKey == lastTrackKey_ && !resumed)
        return;
    lastTrackKey_ = currentKey;
    lastSongId_ = songId;  // keep for backward compat (used elsewhere)

    // Auto-show mini-player on track change — единое поведение для всех платформ.
    // На Windows это тоже работает: окно не зависает в углу благодаря Qt::Tool
    // вместо Qt::ToolTip (см. MiniPlayer::MiniPlayer).
    //
    // Показываем только на ходу. Остановка потока тоже сдвигает TrackKey: живой
    // `currentsong` выше уже не читается, значит `splitStreamTitle` не применяется
    // и StreamTitle возвращается в неделимый вид — revision меняется без всякой
    // смены трэка, и окно выскакивало над молчащим плеером. Содержимое при этом
    // обновляем: окно мог держать открытым пользователь, и показывать ему надо
    // теги, актуальные на момент остановки, а не прежние.
    if (miniPlayer_ && Config::instance().miniPlayerEnabled()) {
        if (!song)
            miniPlayer_->clear();
        else if (playing)
            miniPlayer_->showSong(song);
        else
            miniPlayer_->updateContent(song);
    }

    songInfo_->showSong(song);
    // Страница «Now Playing» живёт тем же источником истины: трэк ей отдаём здесь,
    // а лирику она тянет сама (ключ внутри гасит повторные запросы).
    nowPlaying_->setSong(song);

    // Cover загружаем, только если он где-то отображается.
    const bool needCover = nowPlaying_->isVisible()
        || (Config::instance().miniPlayerEnabled()
            && Config::instance().trayPopupShowCover());
    // Album обязателен для файлов; у радио его нет, и менеджер разрешит его
    // сам по трэку — было бы что разрешать.
    const bool canFetch = song && !song->artist.isEmpty()
        && (!song->album.isEmpty() || (isStream && !song->title.isEmpty()));
    if (needCover && canFetch) {
        coverWidget_->fetchCover(song->artist, song->album, song->uri, song->title);
    } else {
        coverWidget_->clear();
    }

    // Формат: у файла — расширение, у потока — опознанный кодек.  Порядок
    // важен: updateStatus уже отработал на этом тике и мог показать «Playing»
    // до того, как мы узнали, что источник — станция.
    statusBar_->setStream(isStream);
    statusBar_->setFormat(song ? formatLabelForSong(*song) : QString());
    statusBar_->updateStatus(s);

    // ── Tray notification on track change ────────────────────────────
    if (trayIcon_ && trayIcon_->isVisible() && song
        && Config::instance().trayNotify()) {
        QString msg;
        if (!song->artist.isEmpty() && !song->title.isEmpty())
            msg = song->artist + QStringLiteral(" — ") + song->title;
        else if (!song->title.isEmpty())
            msg = song->title;
        else
            msg = song->uri;
        if (!song->album.isEmpty())
            msg += QStringLiteral("  [%1]").arg(song->album);
        trayIcon_->showMessage(tr("Now Playing"), msg,
                               QSystemTrayIcon::Information, 5000);
    }
}

void MainWindow::showPreferences()
{
    PreferencesDialog dlg(this);

    // Fading, выходы и ReplayGain живут на сервере: окно читает их при открытии, а по
    // idle OUTPUT/OPTIONS перечитывает — тумблер мог дёрнуть другой клиент.
    if (cmds_ != nullptr) {
        dlg.bindServer(cmds_);
        connect(idle_, &IdleWatcher::outputsChanged, &dlg,
                [&dlg] { dlg.refreshServerSettings(); });
        connect(idle_, &IdleWatcher::playerChanged, &dlg,
                [&dlg] { dlg.refreshServerSettings(); });
    }

    dlg.exec();

    // Задержка повтора перечитывается всегда: её правка сама по себе к адресу
    // не относится, а ждать с ней следующего запуска — рисовать мёртвый спиннер.
    conn_->setReconnectBaseDelay(Config::instance().reconnectDelay());

    // Смена адреса в этом окне обязана действовать сразу. Раньше применялись
    // только списки источников, а новый host/port всплывал при следующем запуске
    // — то есть «Ok» с исправленным портом не делал ровно ничего.
    if (target_->reconnectIfChanged()) {
        statusBar_->showMessage(tr("Reconnecting to %1…").arg(target_->describe()),
                               5000);
    }

    // Набор M3U-источников применяется сразу: он лишь решает, какие узлы
    // реестра участвуют в следующем обновлении, и запущенный прогон не
    // трогает. Путь каталога — как всегда, со следующего запуска: клоны
    // посреди прогона не переезжают.
    localM3uCatalog_->setDisabledSources(Config::instance().streamM3uDisabledSources());

    // Онлайн-каталоги — тем же манерой: список решает, кого зовёт следующий
    // поиск и кого проверяет следующий прогон. Начинается ли уже прогон — его
    // дело: вердикты он собрал на старте, и дёргать их из-за чекбокса нельзя.
    // Панель источников перекрашивается сразу, иначе показала бы живой
    // каталог, который поиск уже не зовёт.
    onlineCatalogs_.setDisabled(Config::instance().streamServicesDisabled(
        kOnlineServicesOffByDefault()));
    if (servicesPanel_ != nullptr)
        servicesPanel_->setDisabledSources(onlineCatalogs_.disabled());

    // Меню «Server» в трее перестраивается тут же.  Трей смотрит на экран именно
    // сейчас, а не после перезапуска, и половина его меню не должна ждать следующего
    // запуска, чтобы исчезнуть или вернуться.
    if (trayIcon_ != nullptr)
        trayIcon_->setServerMenuShown(Config::instance().trayServerMenu());
}

void MainWindow::showServerInfo()
{
    // Окно немодальное и читает сервер по открытии и по кнопке: повторный пункт меню
    // обязан поднять уже открытое, а не плодить копии (указатель обнулится сам — QPointer).
    if (serverInfo_ == nullptr) {
        serverInfo_ = new ServerInfoDialog(serverLoader_, this);
        serverInfo_->setSearchAsType(Config::instance().searchAsType());
    }

    serverInfo_->show();
    serverInfo_->raise();
    serverInfo_->activateWindow();
}

void MainWindow::showAddUrl()
{
    // Запрашиваем схемы URL асинхронно; диалог откроется, когда они придут.
    auto conn = std::make_shared<QMetaObject::Connection>();
    *conn = connect(cmds_, &MpdCommands::urlSchemesReady, this,
            [this, conn](const QStringList &schemes) {
        disconnect(*conn);

        AddUrlDialog dlg(schemes, this);
        if (dlg.exec() != QDialog::Accepted)
            return;

        const QString url = dlg.url();
        if (url.isEmpty())
            return;

        // Async add: connect to result signal for this specific URL
        auto addConn = std::make_shared<QMetaObject::Connection>();
        *addConn = connect(cmds_, &MpdCommands::streamUrlAdded, this,
                [this, addConn, url](const QString &addedUrl, int songId, const QString &error) {
            if (addedUrl != url) return;
            disconnect(*addConn);
            if (error.isEmpty()) {
                if (songId >= 0)
                    statusBar_->showMessage(tr("Added stream (id=%1)").arg(songId), 3000);
                else
                    statusBar_->showMessage(tr("Playlist loaded"), 3000);
            } else {
                statusBar_->showMessage(tr("Failed: %1").arg(error), 5000);
            }
        });
        cmds_->addUrlSmart(url);
    });
    cmds_->requestUrlSchemes();
}

void MainWindow::saveCurrentQueue()
{
    currentPlaylist_->saveQueueAs();
}

void MainWindow::clearCurrentQueue()
{
    currentPlaylist_->clearQueueWithConfirm();
    // clearQueue командует серверу, но QueueSync не получает idle за время
    // подтверждения — форсируем перечтение, чтобы модель не осталась с прежними строками.
    queueSync_->reload();
}

void MainWindow::showAbout()
{
    QMessageBox::about(this, tr("About gmpc-qt"),
        tr("gmpc-qt — Modern MPD client\n"
           "Port of the Gnome Music Player Client to Qt.\n\n"
           "Based on the original gmpc (C) Qball Cow 2003-2011\n\n"
           "Code generated with Qwen Code, using Qwen and DeepSeek models."));
}

// ── IPC slots ────────────────────────────────────────────────────────────────

void MainWindow::showWindow()
{
    showNormal();       // Де-иконизация, если было минимизировано.
    raise();
    activateWindow();
}

void MainWindow::hideWindow()
{
    // Если трей включён — в трей (как оригинал); иначе просто скрываем окно.
    if (trayIcon_ && trayIcon_->isVisible())
        hide();
    else
        showMinimized();
}

void MainWindow::toggleVisibility()
{
    if (isVisible() && !isMinimized())
        hideWindow();
    else
        showWindow();
}

void MainWindow::handleIpcQuit()
{
    quitting_ = true;
    QApplication::quit();
}

void MainWindow::handleIpcShowNotification()
{
    // Последний известный трэк уже есть в трее; если его нет — нет и нотификации.
    if (trayIcon_)
        trayIcon_->showMessage(tr("gmpc-qt"), tr("Playing..."));
}

void MainWindow::handleIpcUrl(const QString &url)
{
    if (url.isEmpty())
        return;

    // Если не подключены — команда уйдёт в никуда (оригинал молча делал то же
    // самое, только с UniqueApp). Соединение могло быть разорвано между моментом
    // отправки IPC-команды и её приёмом.
    if (!cmds_ || !conn_->isConnected()) {
        qWarning("IPC: cannot handle URL <%s> — not connected",
                 qPrintable(url));
        return;
    }

    auto conn = std::make_shared<QMetaObject::Connection>();
    *conn = connect(cmds_, &MpdCommands::streamUrlAdded, this,
            [conn, url](const QString &addedUrl, int songId, const QString &error) {
        if (addedUrl != url) return;
        disconnect(*conn);
        if (error.isEmpty()) {
            qInfo("IPC: added %s (songId=%d)", qPrintable(url), songId);
        } else {
            qWarning("IPC: failed to add %s: %s", qPrintable(url),
                     qPrintable(error));
        }
    });
    cmds_->addUrlSmart(url);
}

// ── Keyboard shortcuts ────────────────────────────────────────────────────────

void MainWindow::setupShortcuts()
{
    // Transport: Ctrl+arrows
    auto *prev = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Left), this);
    connect(prev, &QShortcut::activated, cmds_, &MpdCommands::previous);

    auto *next = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Right), this);
    connect(next, &QShortcut::activated, cmds_, &MpdCommands::next);

    auto *play = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Up), this);
    connect(play, &QShortcut::activated, cmds_, &MpdCommands::togglePause);

    auto *stop = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Down), this);
    connect(stop, &QShortcut::activated, cmds_, &MpdCommands::stop);

    // Volume is controlled via VolumeWidget scroll / slider.
    // Ctrl+Plus/Minus are reserved for zoom levels (setupZoomLevels).

    // Playback modes: Ctrl+R, Ctrl+S, Ctrl+T, Ctrl+Y
    auto *repeat = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_R), this);
    connect(repeat, &QShortcut::activated, cmds_, &MpdCommands::toggleRepeat);

    auto *random = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_S), this);
    connect(random, &QShortcut::activated, cmds_, &MpdCommands::toggleRandom);

    auto *single = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_T), this);
    connect(single, &QShortcut::activated, cmds_, &MpdCommands::toggleSingle);

    auto *consume = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Y), this);
    connect(consume, &QShortcut::activated, cmds_, &MpdCommands::toggleConsume);

    // Mute: Ctrl+Shift+M (Ctrl+M занят Mini Player)
    auto *mute = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_M), this);
    connect(mute, &QShortcut::activated, cmds_, &MpdCommands::muteToggle);

    // Fullscreen: F12
    auto *fs = new QShortcut(QKeySequence(Qt::Key_F12), this);
    connect(fs, &QShortcut::activated, this, &MainWindow::toggleFullscreenOverlay);
}

// ── Multimedia keys ─────────────────────────────────────────────────────────

void MainWindow::setupMediaKeys()
{
    auto *filter = new MediaKeyFilter(cmds_);
    qApp->installNativeEventFilter(filter);

    // The filter is a QObject child of the application (no leak);
    // cleaned up on app exit.
}

// ── Zoom levels ──────────────────────────────────────────────────────────────

void MainWindow::setupZoomLevels()
{
    // Ctrl+Plus: zoom in
    auto *zoomIn = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Plus), this);
    connect(zoomIn, &QShortcut::activated, this, [this] {
        int next = qMin(zoomLevel_ + 1, 2);
        if (next != zoomLevel_)
            setZoomLevel(next);
    });

    // Ctrl+Minus: zoom out
    auto *zoomOut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_Minus), this);
    connect(zoomOut, &QShortcut::activated, this, [this] {
        int prev = qMax(zoomLevel_ - 1, 0);
        if (prev != zoomLevel_)
            setZoomLevel(prev);
    });
}

void MainWindow::setZoomLevel(int level)
{
    zoomLevel_ = level;

    switch (level) {
    case 0: // Full
        tabBar_->show();
        statusBar_->show();
        break;
    case 1: // No tabs, status bar stays
        tabBar_->hide();
        statusBar_->show();
        break;
    case 2: // Compact — only control bar + content, no chrome
        tabBar_->hide();
        statusBar_->hide();
        break;
    }
}

// ── Fullscreen overlay ───────────────────────────────────────────────────────

void MainWindow::toggleFullscreenOverlay()
{
    fullscreen_ = !fullscreen_;

    if (fullscreen_) {
        showFullScreen();

        if (!overlayTimer_) {
            overlayTimer_ = new QTimer(this);
            overlayTimer_->setSingleShot(true);
            connect(overlayTimer_, &QTimer::timeout, this, [this] {
                if (fullscreen_ && controlBar_->isVisible())
                    controlBar_->hide();
            });
        }

        // Reset timer on each toggle
        overlayTimer_->start(5000);
    } else {
        showNormal();
        controlBar_->show();
        if (overlayTimer_)
            overlayTimer_->stop();
    }
}

void MainWindow::mouseMoveEvent(QMouseEvent *event)
{
    if (fullscreen_) {
        // Mouse at top of screen: show control bar, restart timer
        if (event->position().y() < 80) {
            if (!controlBar_->isVisible())
                controlBar_->show();
            overlayTimer_->start(5000);
        }
    }
    QMainWindow::mouseMoveEvent(event);
}

// ── Context menus for browsers ───────────────────────────────────────────────

void MainWindow::setupBrowserContextMenu(
    QAbstractItemView *view, std::function<QVector<BrowserIntent>()> gatherIntents)
{
    view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(view, &QAbstractItemView::customContextMenuRequested, this,
            [this, view, gatherIntents](const QPoint &pos) {
        const QModelIndex idx = view->indexAt(pos);
        if (!idx.isValid())
            return;

        // Правый клик по строке вне выделения относится именно к ней: иначе меню
        // предлагало бы команды для строк, выделенных до этого и давно не нужных.
        auto *sel = view->selectionModel();
        if (sel && !sel->isSelected(idx)) {
            sel->setCurrentIndex(idx, QItemSelectionModel::ClearAndSelect
                                          | QItemSelectionModel::Rows);
        }

        showBrowserMenu(view, pos, gatherIntents());
    });
}

void MainWindow::showBrowserMenu(QAbstractItemView *view, const QPoint &pos,
                                const QVector<BrowserIntent> &intents)
{
    const QString musicDir = Config::instance().musicDirectory();
    const BrowserMenuActions actions = menuActionsFor(intents, musicDir);
    if (!actions.canAdd && !actions.canCopyPath)
        return;   // меню из одних выключенных пунктов только моргает под курсором

    QMenu menu(view);
    QAction *playAct = menu.addAction(tr("Play"));
    playAct->setEnabled(actions.canPlay);
    QAction *addAct = menu.addAction(tr("Add"));
    addAct->setEnabled(actions.canAdd);
    QAction *replaceAct = menu.addAction(tr("Replace"));
    replaceAct->setEnabled(actions.canReplace);
    // «Info» — только у трэка: показать теги и лирику можно лишь одной песне (7.4 обещал
    // этот пункт, но окна метаданных не было).
    QAction *infoAct = nullptr;
    QString infoUri;
    for (const BrowserIntent &intent : intents) {
        if (intent.kind == BrowserIntent::Kind::Song && !intent.uri.isEmpty()) {
            infoAct = menu.addAction(tr("Info"));
            infoUri = intent.uri;   // первая выделенная песня: окно одно
            break;
        }
    }

    const BrowserPathMenuItems paths = addPathMenuItems(menu, intents, musicDir);

    // «Add to Playlist ▸ имя» — то, чего в оригинале как пункта меню браузера не было:
    // сохранённый список это единственное место помимо очереди, куда строку можно положить.
    // Годятся только пути файлов: у группы и списка URI — не путь (замер 18).
    QVector<QString> appendable;
    for (const BrowserIntent &intent : intents) {
        if (!intent.uri.isEmpty()
            && (intent.kind == BrowserIntent::Kind::Song
                || intent.kind == BrowserIntent::Kind::Directory)) {
            appendable.append(intent.uri);
        }
    }

    QMenu *toList = nullptr;
    if (!appendable.isEmpty()) {
        toList = menu.addMenu(tr("Add to Playlist"));
        const QStringList names = storedPlaylistNames(conn_);
        for (const QString &name : names)
            toList->addAction(name);
        if (names.isEmpty())
            // Пустое подменю выглядит сломанным: сервер без списков — это факт, а не баг.
            toList->addAction(tr("(no playlists)"))->setEnabled(false);
    }

    QAction *chosen = menu.exec(view->viewport()->mapToGlobal(pos));
    if (!chosen)
        return;

    // Пункт подменю узнаётся по принадлежности: у него нет ни одного из указателей выше,
    // а выключенный «(no playlists)» в exec() выбрать нельзя.
    if (toList && toList->actions().contains(chosen)) {
        // Одна команда на строку: playlistadd принимает ровно один путь, а список-цель
        // уже выбран пунктом подменю.
        for (const QString &uri : appendable)
            cmds_->appendToStoredPlaylist(chosen->text(), uri);
        statusBar_->showMessage(tr("Added to playlist \"%1\"").arg(chosen->text()), 2000);
    } else if (chosen == playAct) {
        // canPlay означает ровно одну строку-трэк, так что первый Song и есть клика.
        for (const BrowserIntent &intent : intents) {
            if (intent.kind == BrowserIntent::Kind::Song) {
                cmds_->activateUri(intent.uri);
                break;
            }
        }
    } else if (chosen == addAct) {
        addIntentsToQueue(intents);
    } else if (chosen == replaceAct) {
        // Как Replace в оригинале: playlist_clear, затем добавление, затем игра.
        cmds_->clearQueue();
        addIntentsToQueue(intents);
        cmds_->play();
    } else if (infoAct && chosen == infoAct) {
        showSongInfo(infoUri);
    } else if (paths.openFolder && chosen == paths.openFolder) {
        QDesktopServices::openUrl(QUrl::fromLocalFile(paths.folder));
    } else if (paths.copyPath && chosen == paths.copyPath) {
        QApplication::clipboard()->setText(copyTextFor(intents, musicDir));
        statusBar_->showMessage(tr("Path copied to clipboard"), 2000);
    }
}

void MainWindow::showSongInfo(const QString &uri)
{
    // Теги берём у сервера по URI асинхронно; результат приходит через сигнал.
    auto conn = std::make_shared<QMetaObject::Connection>();
    *conn = connect(cmds_, &MpdCommands::songForUriReady, this,
            [this, conn, uri](const QString &resultUri, const SongEntry &song) {
        if (resultUri != uri) return;
        disconnect(*conn);

        SongEntry entry = song;
        if (entry.id < 0)
            entry.uri = uri;  // not found — show at least the path

        auto *dlg = new TrackInfoWindow(entry, conn_, metadataMgr_, this);
        dlg->setAttribute(Qt::WA_DeleteOnClose);
        dlg->show();
    });
    cmds_->requestSongForUri(uri);
}

void MainWindow::addIntentsToQueue(const QVector<BrowserIntent> &intents)
{
    for (const BrowserIntent &intent : intents) {
        switch (intent.kind) {
        case BrowserIntent::Kind::Song:
        case BrowserIntent::Kind::Directory:
            // `add "sub"` кладёт в очередь весь каталог, а `addid "sub"` отвечает
            // «ACK [50@0] {addid} No such song» (замер на MPD 0.25), поэтому иерархия
            // идёт одним и тем же addUri, а не двумя командами.
            cmds_->addUri(intent.uri);
            break;
        case BrowserIntent::Kind::StoredPlaylist:
            cmds_->loadStoredPlaylist(intent.uri);
            break;
        case BrowserIntent::Kind::TagGroup:
            cmds_->findAddSongs(intent.constraints);
            break;
        }
    }
}

// ── Double-click activation for browsers ────────────────────────────────────

void MainWindow::setupBrowserActivation(
    QAbstractItemView *view, std::function<void(QModelIndex)> activate)
{
    // doubleClicked приходит с индексом вида (для прокси — проксированным); маппинг и
    // разбор типа — забота колбэка, здесь лишь гашение невалидного индекса.
    connect(view, &QAbstractItemView::doubleClicked, this,
            [activate](const QModelIndex &idx) {
                if (idx.isValid())
                    activate(idx);
            });
}

// ── Events ────────────────────────────────────────────────────────────────────

void MainWindow::closeEvent(QCloseEvent *event)
{
    auto &cfg = Config::instance();
    cfg.setWindowSize(width(), height());
    cfg.setWindowPos(x(), y());
    cfg.setWindowMaximized(isMaximized());
    cfg.sync();

    // Explicit Quit (tray menu, IPC, Ctrl+Q) must exit regardless of
    // close-to-tray setting.
    if (quitting_) {
        event->accept();
        return;
    }

    if (cfg.trayEnabled() && cfg.closeToTray()) {
        hide();
        event->ignore();
    } else {
        event->accept();
    }
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
}
