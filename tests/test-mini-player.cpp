#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-mini-player.cpp
 * @brief Mini player: смена тегов не имеет права показывать окно.
 *
 * Поток меняет ICY StreamTitle на лету, поэтому TrackKey держит revision по
 * мутабельным тегам. На остановке живой `currentsong` уже не читается, делящий
 * StreamTitle не применяется, revision сдвигается без всякой смены трэка — и
 * окно выпрыгивало над замолчавшим плеером. MainWindow теперь на ходу зовёт
 * showSong(), а вне воспроизведения — updateContent(); значит updateContent
 * обязан обновить теги, оставив окно там, где его оставили.
 */

#include <QApplication>
#include <QLabel>
#include <QStringList>
#include <QTemporaryDir>

#include "core/playlist-model.h"
#include "gui/mini-player.h"

namespace {

/// Настройки живут в общем INI, а MiniPlayer по hide() сохраняет геометрию —
/// уводим QSettings во временный каталог, чтобы сьют не трогал профиль.
QTemporaryDir *g_configHome = new QTemporaryDir();

struct PrivateConfigHome {
    PrivateConfigHome() {
        qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8());
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
} privateConfigHome;

/// Подписи трёх строк окна — это его QLabel, дети непосредственно MiniPlayer.
QStringList shownTexts(const MiniPlayer &mp)
{
    QStringList out;
    const auto labels = mp.findChildren<QLabel *>(QString(),
                                                 Qt::FindDirectChildrenOnly);
    for (const auto *l : labels)
        out << l->text();
    return out;
}

/// Станция: StreamTitle уже поделен (его делит MainWindow), альбома нет.
SongEntry radioStation()
{
    SongEntry s;
    s.id     = 7;
    s.uri    = QStringLiteral("http://example.org/live.aac");
    s.name   = QStringLiteral("Radio One");
    s.artist = QStringLiteral("Kate Bush");
    s.title  = QStringLiteral("Baboona");
    return s;
}

} // namespace

TEST_CASE("MiniPlayer: updateContent меняет теги, не показывая окно")
{
    MiniPlayer mp;
    mp.setShowCover(false);          // сеть и диск сьюту не нужны
    const SongEntry song = radioStation();
    REQUIRE_FALSE(mp.isVisible());

    mp.updateContent(&song);

    CHECK_FALSE(mp.isVisible());
    const auto texts = shownTexts(mp);
    CHECK(texts.contains(song.title));
    CHECK(texts.contains(song.artist));
    // Альбома у радио нет — в третью строку становится название станции.
    CHECK(texts.contains(song.name));
}

TEST_CASE("MiniPlayer: updateContent на пустом трэке окно не поднимает")
{
    MiniPlayer mp;
    mp.setShowCover(false);

    mp.updateContent(nullptr);

    CHECK_FALSE(mp.isVisible());
}

TEST_CASE("MiniPlayer: showSong окно показывает")
{
    MiniPlayer mp;
    mp.setShowCover(false);
    const SongEntry song = radioStation();

    mp.showSong(&song);

    CHECK(mp.isVisible());
    CHECK(shownTexts(mp).contains(song.title));
    mp.hide();
}

TEST_CASE("MiniPlayer: открытое пользователем окно переживает смену тегов")
{
    MiniPlayer mp;
    mp.setShowCover(false);
    const SongEntry song = radioStation();
    mp.showSong(&song);
    REQUIRE(mp.isVisible());

    SongEntry next = radioStation();
    next.title = QStringLiteral("Running Up That Hill");
    mp.updateContent(&next);

    CHECK(mp.isVisible());
    CHECK(shownTexts(mp).contains(next.title));
    mp.hide();
}

int main(int argc, char *argv[])
{
    // Порядок как в test-control-bar: контекст до приложения, QApplication
    // обязан умереть раньше контекста и глобальных статиков.
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    return ctx.run();
}
