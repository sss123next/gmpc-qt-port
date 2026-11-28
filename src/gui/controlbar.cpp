#include "controlbar.h"
#include "core/mpd-commands.h"
#include "widgets/progress-slider.h"
#include "widgets/song-info.h"
#include "widgets/volume-widget.h"

#include <QHBoxLayout>
#include <QStyle>

// Время потока — «сколько играет», а не «пройдено/всего»: длительности нет.
// Станция может играть часами, поэтому после часа добавляется разряд часов
// (обычный формат трека показал бы «180:00»).
static QString fmtStreamElapsed(float secs)
{
    const int t = qMax(0, static_cast<int>(secs));
    if (t < 3600)
        return QStringLiteral("%1:%2").arg(t / 60).arg(t % 60, 2, 10, QChar('0'));
    return QStringLiteral("%1:%2:%3")
        .arg(t / 3600)
        .arg(t / 60 % 60, 2, 10, QChar('0'))
        .arg(t % 60, 2, 10, QChar('0'));
}

ControlBar::ControlBar(MpdCommands *cmds, SongInfo *info,
                       VolumeWidget *vol, QWidget *parent)
    : QWidget(parent), cmds_(cmds)
{
    // Pre-create icons once to avoid standardIcon() call on every status tick.
    playIcon_  = style()->standardIcon(QStyle::SP_MediaPlay);
    pauseIcon_ = style()->standardIcon(QStyle::SP_MediaPause);

    auto *lay = new QHBoxLayout(this);
    lay->setContentsMargins(4, 4, 4, 4);

    // — Transport buttons —
    prevBtn_ = new QPushButton(this);
    prevBtn_->setIcon(style()->standardIcon(QStyle::SP_MediaSkipBackward));
    connect(prevBtn_, &QPushButton::clicked, cmds_, &MpdCommands::previous);

    playBtn_ = new QPushButton(this);
    playBtn_->setIcon(playIcon_);
    playBtn_->setCheckable(true);
    connect(playBtn_, &QPushButton::clicked, cmds_, &MpdCommands::togglePause);

    stopBtn_ = new QPushButton(this);
    stopBtn_->setIcon(style()->standardIcon(QStyle::SP_MediaStop));
    connect(stopBtn_, &QPushButton::clicked, cmds_, &MpdCommands::stop);

    nextBtn_ = new QPushButton(this);
    nextBtn_->setIcon(style()->standardIcon(QStyle::SP_MediaSkipForward));
    connect(nextBtn_, &QPushButton::clicked, cmds_, &MpdCommands::next);

    // — Seek slider + time —
    seekSlider_ = new ProgressSlider(Qt::Horizontal, this);
    seekSlider_->setMaximumWidth(300);
    // Сигнал уже в секундах → прямо в seekcur (MpdCommands::seek).
    connect(seekSlider_, &ProgressSlider::seekRequested,
            cmds_, &MpdCommands::seek);

    timeLabel_ = new QLabel("0:00 / 0:00", this);

    // ── Countdown toggle ──────────────────────────────────────────────
    countdownBtn_ = new QPushButton(this);
    countdownBtn_->setText(tr("C"));
    countdownBtn_->setToolTip(tr("Toggle countdown mode"));
    countdownBtn_->setCheckable(true);
    connect(countdownBtn_, &QPushButton::clicked, this, [this] {
        countdown_ = !countdown_;
        // Force a re-display; updateStatus will be called on next poll.
    });

    // — Mode buttons (icon-only) —
    auto themedIcon = [&](const QString &name, const QStyle::StandardPixmap fallback) {
        QIcon icon = QIcon::fromTheme(name, style()->standardIcon(fallback));
        return icon;
    };

    repeatBtn_ = new QPushButton(this);
    repeatBtn_->setIcon(themedIcon("media-repeat-all", QStyle::SP_BrowserReload));
    repeatBtn_->setCheckable(true);
    repeatBtn_->setToolTip(tr("Toggle repeat"));
    connect(repeatBtn_, &QPushButton::clicked, cmds_, &MpdCommands::toggleRepeat);

    randomBtn_ = new QPushButton(this);
    randomBtn_->setIcon(themedIcon("media-shuffle", QStyle::SP_MediaSkipForward));
    randomBtn_->setCheckable(true);
    randomBtn_->setToolTip(tr("Toggle random / shuffle"));
    connect(randomBtn_, &QPushButton::clicked, cmds_, &MpdCommands::toggleRandom);

    singleBtn_ = new QPushButton(this);
    singleBtn_->setIcon(themedIcon("media-repeat-single", QStyle::SP_MediaStop));
    singleBtn_->setCheckable(true);
    singleBtn_->setToolTip(tr("Toggle single track"));
    connect(singleBtn_, &QPushButton::clicked, cmds_, &MpdCommands::toggleSingle);

    consumeBtn_ = new QPushButton(this);
    consumeBtn_->setIcon(themedIcon("media-playlist-consumed", QStyle::SP_ArrowForward));
    consumeBtn_->setCheckable(true);
    consumeBtn_->setToolTip(tr("Toggle consume"));
    connect(consumeBtn_, &QPushButton::clicked, cmds_, &MpdCommands::toggleConsume);

    // — Layout: [buttons] [seek+time] [cover] [song-info] [stretch] [modes] [vol] —
    lay->addWidget(prevBtn_);
    lay->addWidget(playBtn_);
    lay->addWidget(stopBtn_);
    lay->addWidget(nextBtn_);
    lay->addWidget(seekSlider_);
    lay->addWidget(timeLabel_);
    lay->addWidget(countdownBtn_);
    lay->addWidget(info);
    lay->addStretch();
    lay->addWidget(repeatBtn_);
    lay->addWidget(randomBtn_);
    lay->addWidget(singleBtn_);
    lay->addWidget(consumeBtn_);
    lay->addWidget(vol);

    setMaximumHeight(48);
}

void ControlBar::updateStatus(const Connection::Status &s)
{
    playBtn_->setChecked(s.state == MPD_STATE_PLAY);
    playBtn_->setIcon(s.state == MPD_STATE_PLAY ? pauseIcon_ : playIcon_);

    if (stream_) {
        // Ни перемотки, ни обратного отсчёта: у потока полной длины нет.
        // Значение шкалы обнуляем явно — setPosition() при total == 0 его не
        // трогает, и слайдер остался бы на прогрессе предыдущего файла.
        seekSlider_->setEnabled(false);
        countdownBtn_->setEnabled(false);
        seekSlider_->setTotal(0);
        seekSlider_->setValue(0);
        timeLabel_->setText(fmtStreamElapsed(s.elapsed));
    } else {
        seekSlider_->setEnabled(true);
        countdownBtn_->setEnabled(true);
        // Шкала слайдера — промилле, поэтому позиция задаётся парой (elapsed, total):
        // внутри ProgressSlider деление уже сделано и на время перетаскивания значение
        // из polling не применяется.
        seekSlider_->setPosition(s.elapsed, s.totalDuration);

        const int elapsed = static_cast<int>(s.elapsed);
        const int total   = static_cast<int>(s.totalDuration);
        const int display = countdown_
            ? qMax(0, total - elapsed)
            : elapsed;
        timeLabel_->setText(QStringLiteral("%1:%2 / %3:%4")
            .arg(display / 60, 2, 10, QChar('0'))
            .arg(display % 60, 2, 10, QChar('0'))
            .arg(total / 60, 2, 10, QChar('0'))
            .arg(total % 60, 2, 10, QChar('0')));
    }

    repeatBtn_->setChecked(s.repeat);
    randomBtn_->setChecked(s.random);
    singleBtn_->setChecked(s.single);
    consumeBtn_->setChecked(s.consume);
}

void ControlBar::setStream(bool streaming)
{
    stream_ = streaming;
}
