#pragma once

/**
 * @file controlbar.h
 * @brief Transport control bar.
 *
 * Displays play/stop/prev/next buttons, repeat/random/single/consume
 * toggles, volume slider, seek slider, time label, and current-song
 * label.  Updated via MPD status push from ControlBar::updateStatus().
 *
 * SongInfo and VolumeWidget are created and owned by MainWindow,
 * injected here for layout placement. CoverWidget is NOT placed in the
 * control bar — it lives as a hidden trigger widget in MainWindow
 * (used only for cover fetching; MiniPlayer and NowPlaying have their
 * own visible CoverWidget instances).
 */

#include <QWidget>
#include <QPushButton>
#include <QLabel>
#include <QIcon>
#include "core/connection.h"

class MpdCommands;
class ProgressSlider;
class SongInfo;
class VolumeWidget;

/// Horizontal bar of MPD transport and mode controls.
class ControlBar : public QWidget {
    Q_OBJECT
public:
    /// @param cmds   Transport commands.
    /// @param info   Song-info panel to display (owned by caller).
    /// @param vol    Volume widget to display (owned by caller).
    /// @param parent Qt parent.
    explicit ControlBar(MpdCommands *cmds, SongInfo *info,
                        VolumeWidget *vol, QWidget *parent = nullptr);

    /// Refresh all widgets from a fresh MPD status snapshot.
    void updateStatus(const Connection::Status &s);

    /// @brief Отметить источник: поток или файл из очереди.
    ///
    /// Потоку нечего перематывать: MPD не знает его длительности, а слайдер без
    /// полной длины остался бы на прогрессе предыдущего файла.  Флагу нужен именно
    /// внешний источник — в `Status` нет URI играющего, — и вызывается он до
    /// updateStatus(), который по нему и раскладывает шкалу с временем.
    void setStream(bool streaming);

private:
    MpdCommands *cmds_ = nullptr;
    QPushButton *playBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;
    QPushButton *prevBtn_ = nullptr;
    QPushButton *nextBtn_ = nullptr;
    QPushButton *repeatBtn_ = nullptr;
    QPushButton *randomBtn_ = nullptr;
    QPushButton *singleBtn_ = nullptr;
    QPushButton *consumeBtn_ = nullptr;
    QPushButton *countdownBtn_ = nullptr;
    ProgressSlider *seekSlider_ = nullptr;   ///< Прогресс + перемотка (сигнал в секундах)
    QLabel *timeLabel_ = nullptr;
    QIcon playIcon_, pauseIcon_; ///< Pre-created to avoid standardIcon() per tick.
    bool countdown_ = false;     ///< Show remaining time instead of elapsed.
    bool stream_ = false;        ///< Current source is a network stream.
};

