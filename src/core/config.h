#pragma once

/**
 * @file config.h
 * @brief Application settings (singleton).
 *
 * Reads / writes persistent settings via QSettings (INI-style).
 * Thread-safe after construction — use from the main thread only.
 */

#include <QSettings>
#include <QString>
#include <QStringList>
#include <QList>

/// One saved connection profile.
struct ConnectionProfile {
    QString name;
    QString host     = QStringLiteral("localhost");
    int     port     = 6600;
    QString password;
    QString socketPath;   ///< Unix socket; non-empty overrides host:port.
    bool    autoConnect = true;
};

/// Named multimedia-key actions (must match MediaKeyFilter actions).
enum class MediaKeyAction : int {
    None,
    Play,
    Pause,
    PlayPause,
    Stop,
    Next,
    Previous,
    Rewind,
    Forward,
    VolumeUp,
    VolumeDown,
    Mute,
};

/// One bindable multimedia key / action pair.
struct MediaKeyBinding {
    quint32 keysym = 0;          ///< X11 keysym (e.g. 0x1008ff14 for XF86AudioPrev)
    MediaKeyAction action = MediaKeyAction::None;
};

/// Singleton holding all persistent user preferences.
class Config {
public:
    static Config &instance();

    // ── Connection ──────────────────────────────────────────────────
    // Raw saved values only: an empty host or a zero port means "unset" and
    // is resolved from MPD_HOST/MPD_PORT at connect time (see mpd-env.h),
    // never folded in here.
    QString host() const;
    void setHost(const QString &h);
    int port() const;
    void setPort(int p);
    QString password() const;
    void setPassword(const QString &p);
    bool autoConnect() const;
    void setAutoConnect(bool v);
    /// Unix-domain socket path (overrides host:port when non-empty).
    QString socketPath() const;
    void setSocketPath(const QString &p);

    // ── Window ──────────────────────────────────────────────────────
    int windowWidth() const;
    int windowHeight() const;
    void setWindowSize(int w, int h);
    int windowX() const;
    int windowY() const;
    bool windowMaximized() const;
    void setWindowPos(int x, int y);
    void setWindowMaximized(bool v);
    bool startHidden() const;
    void setStartHidden(bool v);
    bool startMinimized() const;
    void setStartMinimized(bool v);

    // ── Playback ────────────────────────────────────────────────────
    bool stopOnExit() const;
    void setStopOnExit(bool v);

    // ── Proxy ─────────────────────────────────────────────────────────
    QString proxyHost() const;
    void setProxyHost(const QString &h);
    int proxyPort() const;
    void setProxyPort(int p);
    bool proxyEnabled() const;
    void setProxyEnabled(bool v);

    // ── General ────────────────────────────────────────────────────────
    /// Allow multiple GUI instances (skip IPC single-instance check).
    bool allowMultiple() const;
    void setAllowMultiple(bool v);
    /// Search-as-you-type (live filtering) in playlist and search browsers.
    bool searchAsType() const;
    void setSearchAsType(bool v);
    /// Language override: empty = auto (system locale), or a locale code like "ru", "zh_CN".
    QString language() const;
    void setLanguage(const QString &locale);

    // ── Server ────────────────────────────────────────────────────────
    QString musicDirectory() const;
    void setMusicDirectory(const QString &d);
    int reconnectDelay() const;
    void setReconnectDelay(int ms);
    int connectionTimeout() const;
    void setConnectionTimeout(int ms);

    // ── Playlist ────────────────────────────────────────────────────
    /** @brief Header markup string (e.g. "$artist — $album"). */
    QString playlistHeaderMarkup() const;
    void setPlaylistHeaderMarkup(const QString &m);
    /** @brief Highlight colour for the current track (empty = default). */
    QString playlistHighlightColor() const;
    void setPlaylistHighlightColor(const QString &c);

    // ── Playlist columns ───────────────────────────────────────────
    /** @brief Видимость колонки очереди по её ключу (`PlaylistModel::columnKey`).
     *
     *  Оригинал хранил это у каждой таблицы под своим именем
     *  (`<treeview>-colshow/<колонка>`, egg/eggcolumnmodel.c); нам хватает
     *  одной очереди, поэтому ключ один. По умолчанию колонка видна.
     */
    bool playlistColumnVisible(const QString &key) const;
    void setPlaylistColumnVisible(const QString &key, bool visible);
    /** @brief Было ли значение колонки когда-либо записано в настройки.
     *         Позволяет отличить «явно включено» от «дефолт QSettings». */
    bool hasPlaylistColumnSetting(const QString &key) const;

    /** @brief Порядок колонок очереди (ключи). Пустой список — исходный порядок. */
    QStringList playlistColumnsOrder() const;
    void setPlaylistColumnsOrder(const QStringList &keys);

    /// Ширина колонки очереди (-1 = не задана).
    int playlistColumnWidth(const QString &key, int defaultWidth = -1) const;
    void setPlaylistColumnWidth(const QString &key, int width);

    // ── Database track columns ─────────────────────────────────────
    /// Видимость колонки таблицы трэков базы (ключи `DatabaseTrackModel::columnKey`).
    bool databaseColumnVisible(const QString &key) const;
    void setDatabaseColumnVisible(const QString &key, bool visible);
    /// Было ли значение когда-либо записано — отличие «явно скрыто» от дефолта.
    bool hasDatabaseColumnSetting(const QString &key) const;

    /** @brief Порядок колонок таблицы трэков базы (ключи).
     *  Пустой список — исходный порядок. */
    QStringList databaseColumnsOrder() const;
    void setDatabaseColumnsOrder(const QStringList &keys);

    /// Ширина колонки таблицы трэков базы (-1 = не задана, используется дефолтная).
    int databaseColumnWidth(const QString &key, int defaultWidth = -1) const;
    void setDatabaseColumnWidth(const QString &key, int width);

    // ── File browser columns ────────────────────────────────────────
    /// Ширина колонки правой панели файлового браузера.
    int fileBrowserColumnWidth(const QString &key, int defaultWidth = -1) const;
    void setFileBrowserColumnWidth(const QString &key, int width);

    // ── Search result columns ───────────────────────────────────────
    /// Ширина колонки таблицы результатов поиска.
    int searchColumnWidth(const QString &key, int defaultWidth = -1) const;
    void setSearchColumnWidth(const QString &key, int width);

    // ── Metadata ────────────────────────────────────────────────────
    QString discogsToken() const;
    void setDiscogsToken(const QString &t);
    /** @brief Font family for metadata display (empty = default). */
    QString metadataFont() const;
    void setMetadataFont(const QString &f);
    /** @brief Text colour for metadata (empty = theme default). */
    QString metadataColor() const;
    void setMetadataColor(const QString &c);
    /** @brief Master switch: completely disable all metadata loading. */
    bool metadataEnabled() const;
    void setMetadataEnabled(bool v);
    /** @brief Allow local metadata (embedded tags, local cover files). */
    bool metadataLocal() const;
    void setMetadataLocal(bool v);
    /** @brief Allow online metadata services (MusicBrainz, Last.FM, Deezer, Discogs, lyrics). */
    bool metadataOnline() const;
    void setMetadataOnline(bool v);

    // ── Performance ──────────────────────────────────────────────────
    /** @brief Low Memory Mode: выгружать данные скрытых вкладок, не загружать
     *         очередь и БД при старте. По умолчанию выключен. */
    bool lowMemoryMode() const;
    void setLowMemoryMode(bool v);

    // ── Debug ───────────────────────────────────────────────────────────
    /** @brief Write diagnostic logs to stderr (terminal/console).
     *  Default: false. Enable to debug network requests, SQLite ops, etc. */
    bool logToTerminal() const;
    void setLogToTerminal(bool v);
    /** @brief Write diagnostic logs to a file instead of stderr.
     *  Default: false. When enabled and @ref logFilePath is non-empty, all
     *  LOG_* output goes to the specified file. */
    bool logToFile() const;
    void setLogToFile(bool v);
    /** @brief Path to the debug log file.
     *  Empty = no file logging (even if @ref logToFile is true). */
    QString logFilePath() const;
    void setLogFilePath(const QString &path);

    // ── Streams ────────────────────────────────────────────────────────
    /** @brief How old a cached station must be (hours) before validator re-checks it.
     *  Default: 6. Range: 1–720. */
    int streamValidateIntervalHours() const;
    void setStreamValidateIntervalHours(int hours);
    /** @brief Remove dead stations after this many days. Default: 30. Range: 7–365. */
    int streamCachePurgeDays() const;
    void setStreamCachePurgeDays(int days);
    /** @brief Override the local M3U clone directory. Empty = default (CacheLocation/streams/m3u). */
    QString streamM3uPath() const;
    void setStreamM3uPath(const QString &path);
    /** @brief Registry M3U sources the user switched off. Empty = all of them are used.
     *
     *  The *off* set is stored rather than the on set: a source that joins the
     *  registry later is in use by default, and a settings file written before
     *  it existed cannot switch it off by omission. */
    QStringList streamM3uDisabledSources() const;
    void setStreamM3uDisabledSources(const QStringList &names);
    /** @brief Онлайн-каталоги, выключенные пользователем.
     *
     *  Как и у M3U-источников, хранится множество ВЫКЛЮЧЕННЫХ: каталог,
     *  приписанный в реестр позже, участвует по умолчанию, и файл настроек,
     *  написанный до его появления, не может выключить его молчанием.
     *  @param fallback что отвечать, когда ключ ещё не записывался: какие
     *         каталоги выключены «из коробки», знает реестр
     *         (stream-constants.h), а Config хранит только слово пользователя.
     *         Пустой список, записанный явно, значит «включено всё» — и от
     *         незаписанного ключа отличается, иначе «включил всё» не пережило
     *         бы перезапуск. */
    QStringList streamServicesDisabled(const QStringList &fallback = {}) const;
    void setStreamServicesDisabled(const QStringList &names);

    // ── Tray ─────────────────────────────────────────────────────────
    bool trayEnabled() const;
    void setTrayEnabled(bool v);
    /// Close the main window to tray instead of quitting (requires tray enabled).
    bool closeToTray() const;
    void setCloseToTray(bool v);
    /// Show a system notification balloon on track change.
    bool trayNotify() const;
    void setTrayNotify(bool v);
    /** @brief Put the "Server" submenu into the tray menu (default on).
     *
     *  Switched off, the submenu is gone rather than greyed out: a command the
     *  user does not want to see is not a command worth a disabled row.  The
     *  menu bar keeps its own copy either way — this only speaks for the tray.
     */
    bool trayServerMenu() const;
    void setTrayServerMenu(bool v);

    // ── Tray Popup ─────────────────────────────────────────────────────
    bool trayPopupEnabled() const;
    void setTrayPopupEnabled(bool v);
    int trayPopupPosition() const;
    void setTrayPopupPosition(int pos);
    int trayPopupTimeout() const;
    void setTrayPopupTimeout(int sec);
    int trayPopupStyle() const;
    void setTrayPopupStyle(int s);
    bool trayPopupShowCover() const;
    void setTrayPopupShowCover(bool v);
    bool trayPopupShowButtons() const;
    void setTrayPopupShowButtons(bool v);
    int trayPopupXOffset() const;
    void setTrayPopupXOffset(int x);
    int trayPopupYOffset() const;
    void setTrayPopupYOffset(int y);

    // ── Mini‑Player (detached popup) ───────────────────────────────────
    /// Master enable/disable toggle (default on).
    bool miniPlayerEnabled() const;
    void setMiniPlayerEnabled(bool v);
    /** Position mode: 0=Center, 1=TopLeft, 2=TopRight, 3=BottomLeft, 4=BottomRight, 5=Custom */
    int miniPlayerPositionMode() const;
    void setMiniPlayerPositionMode(int mode);
    /// Screen index to show on (-1 = primary / follow mouse).
    int miniPlayerScreen() const;
    void setMiniPlayerScreen(int idx);
    /// Horizontal margin from screen edge (px).
    int miniPlayerMarginX() const;
    void setMiniPlayerMarginX(int px);
    /// Vertical margin from screen edge (px).
    int miniPlayerMarginY() const;
    void setMiniPlayerMarginY(int px);
    /// Saved absolute X (for Custom mode and drag).
    int miniPlayerX() const;
    void setMiniPlayerX(int x);
    /// Saved absolute Y (for Custom mode and drag).
    int miniPlayerY() const;
    void setMiniPlayerY(int y);
    /// Saved width (for geometry restore).
    int miniPlayerW() const;
    void setMiniPlayerW(int w);
    /// Saved height (for geometry restore).
    int miniPlayerH() const;
    void setMiniPlayerH(int h);
    /// Enable mouse-drag repositioning (default off).
    bool miniPlayerDraggable() const;
    void setMiniPlayerDraggable(bool v);
    /// Hide mini-player on left-click on non-button, non-cover area (default on).
    bool miniPlayerHideOnClick() const;
    void setMiniPlayerHideOnClick(bool v);
    /// Mini-player opacity percent (0–100, 100 = fully opaque, default 100).
    int miniPlayerOpacity() const;
    void setMiniPlayerOpacity(int percent);

    // ── Profiles ─────────────────────────────────────────────────────
    /** @brief All saved connection profiles (read from QSettings). */
    QList<ConnectionProfile> profiles() const;

    /** @brief Save all profiles (replaces the full list). */
    void setProfiles(const QList<ConnectionProfile> &list);

    /** @brief Имя активного профиля; пусто — адрес дают ручные настройки.
     *
     *  Резервное значение `ConnectionTarget::environmentOwnerName()` — не имя
     *  профиля, а владелец адреса из `MPD_*`.
     */
    QString activeProfile() const;
    void setActiveProfile(const QString &name);
    /** @brief Был ли выбор владельца вообще: ключ `profiles/active` присутствует.
     *
     *  «Ключа нет» и «ключ пустой» — состояния разные: пустое значение записывает
     *  Ok в настройках, выбирая ручные настройки осознанно, а отсутствие ключа
     *  значит, что пользователь владельца не касался.
     */
    bool hasActiveProfile() const;
    /// Забыть выбор владельца, вернув состояние «никто не выбирал».
    void clearActiveProfile();

    // ── Preferences dialog ──────────────────────────────────────────
    int preferencesWidth() const;
    int preferencesHeight() const;
    void setPreferencesSize(int w, int h);
    int preferencesX() const;
    int preferencesY() const;
    void setPreferencesPos(int x, int y);

    // ── Multimedia keys ────────────────────────────────────────────
    /// Master switch: disable all global media-key hotkeys (default enabled).
    bool globalHotkeysEnabled() const;
    void setGlobalHotkeysEnabled(bool v);
    /// Persistent key → action bindings (defaults match XF86Audio keysyms).
    QList<MediaKeyBinding> mediaKeyBindings() const;
    void setMediaKeyBindings(const QList<MediaKeyBinding> &list);
    /// Convenience: look up action for a keysym, or None if unbound.
    MediaKeyAction actionForKey(quint32 keysym) const;

    /// Flush pending changes to disk.
    void sync();

private:
    Config();
    QSettings s_;
};

