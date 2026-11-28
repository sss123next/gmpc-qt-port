#pragma once

/**
 * @file song-info.h
 * @brief Current-song display panel.
 *
 * Shows artist, title, and album labels for the currently playing song.
 */

#include <QWidget>
#include <QLabel>
#include "core/playlist-model.h"

/// Compact artist / title / album readout.
class SongInfo : public QWidget {
    Q_OBJECT
public:
    explicit SongInfo(QWidget *parent = nullptr);
    /// Populate labels from a SongEntry.
    void showSong(const SongEntry *song);
    /// Clear all labels.
    void clear();

private:
    QLabel *artistLabel_ = nullptr;  ///< Artist name.
    QLabel *titleLabel_ = nullptr;   ///< Song title.
    QLabel *albumLabel_ = nullptr;   ///< Album name.
};

