#pragma once

/**
 * @file statusbar.h
 * @brief Bottom status bar.
 *
 * Shows the MPD connection state (connected/disconnected), playback
 * info, and transient application messages.
 */

#include <QWidget>
#include <QLabel>
#include <QTimer>
#include "core/connection.h"
#include "core/player-locality.h"

/// Thin strip at the bottom of MainWindow.
class StatusBar : public QWidget {
    Q_OBJECT
public:
    explicit StatusBar(QWidget *parent = nullptr);

    /// Refresh displayed info from a fresh MPD status snapshot.
    void updateStatus(const Connection::Status &s);
    /** @brief Set the connection indicator to "connected" (green).
     *  @param target  адрес, к которому подключились; пусто — просто «Connected». */
    void showConnected(const QString &target = QString());
    /** @brief Set the connection indicator to "disconnected" (red).
     *  @param detail  что происходит, пока красным: «Retrying…», когда ведём
     *         backoff, — иначе разрыв неотличим от выключенного автоподключения. */
    void showDisconnected(const QString &detail = QString());
    /** @brief Итог пробы «файлы плеера — на этой ли машине».
     *
     *  Стоит рядом с индикатором подключения, а не в настройках: от этого зависит,
     *  откуда вообще возьмётся обложка, и узнать это надо до первого пропуска, а не
     *  после. Подпись и подсказка строятся здесь, а не в MainWindow: строка обязана
     *  отличать «далеко» от «не знаю» (см. PlayerLocality::Reason), иначе она врёт
     *  там, где данных нет. Unknown без причины — проба ещё идёт: метка молчит.
     */
    void setPlayerLocality(const PlayerLocality::State &state);
    /// Show a transient message for the given duration.
    void showMessage(const QString &msg, int timeoutMs = 5000);
    /// Show that a database update/rescan is in progress.
    void setDbUpdating(int jobId);
    /// Show "Database updated" briefly then hide.
    void setDbFinished();
    /// Immediately hide the database status label.
    void clearDbStatus();
    /// Set the audio format label (e.g. "FLAC", "OPUS", "MP3").
    void setFormat(const QString &fmt);
    /// Отметить, что играет поток, а не файл: заголовок берётся из ICY и
    /// меняется на ходу, поэтому в строке состояния он не нужен.
    void setStream(bool streaming);

private:
    QLabel *connLabel_ = nullptr;   ///< Connection-state indicator.
    /// «Local player» / «Remote player» — можно ли читать файлы плеера с диска.
    QLabel *localityLabel_ = nullptr;
    /// Database update status — shown left of the track counter.
    QLabel *dbLabel_ = nullptr;
    QTimer *dbTimer_ = nullptr;     ///< Timer to clear dbLabel_ after "Database updated".
    QLabel *infoLabel_ = nullptr;   ///< Playback info / messages.
    QTimer *msgTimer_ = nullptr;    ///< Timer to clear message and restore status.
    bool showingMessage_ = false;
    QString format_;      ///< Current audio codec / container name.
    bool stream_ = false; ///< Current source is a network stream.
};

