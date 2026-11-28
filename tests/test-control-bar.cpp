#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-control-bar.cpp
 * @brief Верхняя панель: шкала перемотки существует только для файлов.
 *
 * Потоку MPD не отдаёт длительность, поэтому шкала не двигалась и висела на
 * прогрессе предыдущего файла, а «0:00 / 0:00» выдавало обратный отсчёт от
 * нуля. Проверено, что при потоке шкала и отсчёт выключены, а при возврате к
 * файлу включаются обратно и показывают прежний прогресс.
 */

#include <QApplication>
#include <QLabel>
#include <QPushButton>

#include "core/mpd-commands.h"
#include "gui/controlbar.h"
#include "widgets/progress-slider.h"
#include "widgets/song-info.h"
#include "widgets/volume-widget.h"

namespace {

/// Поток: `duration` отсутствует, поэтому total == 0.
Connection::Status playing(float elapsed, float total)
{
    Connection::Status s;
    s.state         = MPD_STATE_PLAY;
    s.elapsed       = elapsed;
    s.totalDuration = total;
    s.songPos       = 0;
    s.queueLength   = 1;
    return s;
}

/// Кнопка обратного отсчёта опознаётся по подписи «C».
QPushButton *countdownButton(const ControlBar &bar)
{
    const auto buttons = bar.findChildren<QPushButton *>(
        QString(), Qt::FindDirectChildrenOnly);
    for (auto *b : buttons)
        if (b->text() == QStringLiteral("C"))
            return b;
    return nullptr;
}

/// Метка времени — единственная метка самого бара; вложенные виджеты не в счёт.
QString timeText(const ControlBar &bar)
{
    const auto labels = bar.findChildren<QLabel *>(
        QString(), Qt::FindDirectChildrenOnly);
    return labels.size() == 1 ? labels.at(0)->text() : QString();
}

/// Панель с настоящими соседями по компоновке; команды создаются без
/// соединения — тест ничего не отправляет, конструктор указатель не трогает.
///
/// SongInfo и VolumeWidget отдаются бару: layout перепривязывает их к себе, и
/// на стеке их удалили бы дважды — вместе с баром и самостоятельно.
struct Fixture {
    MpdCommands cmds;
    ControlBar bar;
    ProgressSlider *slider;

    Fixture()
        : cmds(nullptr)
        , bar(&cmds, new SongInfo, new VolumeWidget)
        , slider(bar.findChild<ProgressSlider *>())
    {
        REQUIRE(slider != nullptr);
    }
};

} // namespace

TEST_CASE("ControlBar: файл — шкала активна и показывает прогресс")
{
    Fixture f;
    f.bar.setStream(false);
    f.bar.updateStatus(playing(60, 120));

    CHECK(f.slider->isEnabled());
    CHECK(f.slider->value() == 500);   // промилле: половина двухминутного трэка
    CHECK(countdownButton(f.bar) != nullptr);
    CHECK(countdownButton(f.bar)->isEnabled());
    CHECK(timeText(f.bar) == QStringLiteral("01:00 / 02:00"));
}

TEST_CASE("ControlBar: поток — шкала и обратный отсчёт выключены")
{
    Fixture f;
    f.bar.setStream(false);
    f.bar.updateStatus(playing(60, 120));
    REQUIRE(f.slider->value() == 500);

    f.bar.setStream(true);
    f.bar.updateStatus(playing(95, 0));

    CHECK_FALSE(f.slider->isEnabled());
    CHECK_FALSE(countdownButton(f.bar)->isEnabled());
    // Иначе шкала осталась бы на прогрессе предыдущего файла.
    CHECK(f.slider->value() == 0);
    CHECK(timeText(f.bar) == QStringLiteral("1:35"));
    CHECK_FALSE(timeText(f.bar).contains(QLatin1Char('/')));
}

TEST_CASE("ControlBar: возврат к файлу включает шкалу обратно")
{
    Fixture f;
    f.bar.setStream(true);
    f.bar.updateStatus(playing(95, 0));

    f.bar.setStream(false);
    f.bar.updateStatus(playing(60, 120));

    CHECK(f.slider->isEnabled());
    CHECK(countdownButton(f.bar)->isEnabled());
    CHECK(f.slider->value() == 500);
    CHECK(timeText(f.bar) == QStringLiteral("01:00 / 02:00"));
}

TEST_CASE("ControlBar: время потока умещается в часы, а не в минуты")
{
    Fixture f;
    f.bar.setStream(true);
    f.bar.updateStatus(playing(3725, 0));
    CHECK(timeText(f.bar) == QStringLiteral("1:02:05"));
}

int main(int argc, char *argv[])
{
    // Context создаётся раньше приложения: QApplication обязан умереть по
    // выходу из области — раньше контекста и раньше глобальных статиков.
    // Статический QApplication на namespace-scope даёт SIGSEGV на выходе
    // (замерено на этом сьюте; см. KB practices::testing).
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    return ctx.run();
}
