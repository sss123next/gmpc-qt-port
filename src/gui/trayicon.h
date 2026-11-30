#pragma once

/**
 * @file trayicon.h
 * @brief System-tray icon with popup menu and rich tooltip.
 *
 * Provides quick access to play/pause/stop/next/prev, show/hide window, and the
 * same "Server" submenu the menu bar shows (built by ServerMenu, not copied).
 * Tooltip reflects the current song info when playing.
 */

#include <QSystemTrayIcon>
#include <QAction>
#include "core/connection.h"
#include "core/playlist-model.h"

class MpdCommands;
class MiniPlayer;
class ServerMenu;

/// Tray icon with a popup menu for MPD transport and window management.
class TrayIcon : public QObject {
    Q_OBJECT
public:
    /// @param mainWindow The top-level QMainWindow (for show/hide toggles).
    /// @param serverMenu Builder of the "Server" items, the same ones the menu bar
    ///                   shows.  Null leaves the tray without that submenu.
    explicit TrayIcon(Connection *conn, MpdCommands *cmds,
                      ServerMenu *serverMenu,
                      QWidget *mainWindow, QObject *parent = nullptr);

    /// Update tray icon and tooltip from a fresh MPD status snapshot.
    void updateStatus(const Connection::Status &s, const SongEntry *song = nullptr);

    /// Show or hide the tray icon.
    void setVisible(bool v);
    /// Whether the tray icon is currently visible.
    bool isVisible() const { return icon_->isVisible(); }

    /// Show a balloon notification from the tray icon.
    void showMessage(const QString &title, const QString &msg,
                     QSystemTrayIcon::MessageIcon icon = QSystemTrayIcon::Information,
                     int msecs = 10000);

    /// Attach the mini-player window so the tray can toggle it.
    void setMiniPlayer(MiniPlayer *popup);

    /** @brief Показывать ли в трее подменю «Server» — решение настройки, не трей-иконки.
     *
     *  Меню перестраивается на месте: подменю либо есть, либо его нет — погашенный
     *  пункт остался бы серой строкой с двумя разделителями по бокам, а пользователь
     *  просил не видеть команду вовсе, не видеть её серой.  Строка меню настройка не
     *  касается: здесь только трей.
     */
    void setServerMenuShown(bool shown);

private:
    /// Build the right-click context menu.  Re-runnable: it drops the old menu
    /// first, so a settings change can rebuild the list instead of patching it.
    void setupMenu();

    /// Toggle the mini-player (show/hide with current song).
    void toggleMiniPlayer();

    QSystemTrayIcon *icon_ = nullptr;
    Connection *conn_ = nullptr;
    MpdCommands *cmds_ = nullptr;
    QWidget *mainWindow_ = nullptr;
    /// Пункты «Server» общего построителя — те же, что вешает строка меню.
    ServerMenu *serverMenu_ = nullptr;
    MiniPlayer *miniPlayer_ = nullptr;
    QAction *miniPlayerAct_ = nullptr;
    /// Присутствует ли подменю «Server» в собранном меню — зеркало `tray/serverMenu`.
    bool serverMenuShown_ = true;
};

