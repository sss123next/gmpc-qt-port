#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-now-playing.cpp
 * @brief Tests for the Now Playing page.
 *
 * Менеджер метаданных не поднимаем: без него страница показывает только теги, а
 * приход лирики подаётся прямо в приватный слот — так ни одного сетевого запроса
 * и никакой зависимости от таймингов провайдеров.
 *
 * Два последних кейса — сквозные: там живая страница стоит в `BrowserStack`
 * настоящего окна и читает теги с игрушечного MPD, потому что проверяют они не
 * отрисовку, а жизнь страницы: возврат окна из трея обязан заставить её
 * перечитать сервер. Ни `setSong`, ни `onActivate` по отдельности этого не ловят.
 */

#include <QApplication>
#include <QLabel>
#include <QPlainTextEdit>
#include <QStackedWidget>
#include <QTemporaryDir>
#include <QWidget>

#include <atomic>
#include <string>

#include "browsers/now-playing.h"
#include "core/config.h"
#include "core/connection.h"
#include "core/playlist-model.h"
#include "gui/browser-stack.h"

#include "fake-mpd.h"

namespace {

/// Кейсы ниже читают и портят `Config` (Low Memory Mode), а профиль пользователя
/// тесту не нужен — ни прочитать чужое, ни написать в `~/.config/gmpc-qt`.
QTemporaryDir *g_configHome = new QTemporaryDir();

struct PrivateConfigHome {
    PrivateConfigHome()
    {
        qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8());
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
} privateConfigHome;

} // namespace

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
// На куче и без delete: статический QApplication в Qt 6.12 падает в
// qt_cleanup_icon_cache при выходе.
static QApplication *app = new QApplication(argc, &argv);

namespace {

QLabel *label(NowPlaying &page, const char *name)
{
    return page.findChild<QLabel *>(QString::fromLatin1(name));
}

/// Подкладывает ответ провайдера так, как его прислал бы MetadataManager.
void feedLyrics(NowPlaying &page, const QString &artist, const QString &title,
                const QString &text)
{
    QMetaObject::invokeMethod(&page, "onLyricsReady", Qt::DirectConnection,
                              Q_ARG(QString, artist), Q_ARG(QString, title),
                              Q_ARG(QString, text));
}

void feedNoLyrics(NowPlaying &page, const QString &artist, const QString &title)
{
    QMetaObject::invokeMethod(&page, "onLyricsNotFound", Qt::DirectConnection,
                              Q_ARG(QString, artist), Q_ARG(QString, title));
}

SongEntry makeSong(const char *artist, const char *title, const char *album)
{
    SongEntry s;
    s.artist = QString::fromUtf8(artist);
    s.title  = QString::fromUtf8(title);
    s.album  = QString::fromUtf8(album);
    return s;
}

} // namespace

TEST_CASE("страница Now Playing пуста и сообщает, что ничего не играет")
{
    NowPlaying page;
    CHECK_EQ(page.title(), QStringLiteral("Now Playing"));

    auto *hint = label(page, "hintLabel");
    REQUIRE(hint != nullptr);
    CHECK_FALSE(hint->text().isEmpty());
    // Заголовок пуст: сообщение о простое живёт в строке состояния.
    CHECK(label(page, "titleLabel")->text().isEmpty());

    auto *lyrics = page.findChild<QPlainTextEdit *>(QStringLiteral("lyricsView"));
    REQUIRE(lyrics != nullptr);
    CHECK(lyrics->toPlainText().isEmpty());
}

TEST_CASE("setSong заполняет теги, а без менеджера лирика помечается отсутствующей")
{
    NowPlaying page;
    const SongEntry song = makeSong("Artist A", "Title T", "Album X");
    page.setSong(&song);

    CHECK_EQ(label(page, "titleLabel")->text(), QStringLiteral("Title T"));
    CHECK_EQ(label(page, "artistLabel")->text(), QStringLiteral("Artist A"));
    CHECK_EQ(label(page, "albumLabel")->text(), QStringLiteral("Album X"));

    // Менеджера нет — сеть не дёргается вовсе.
    CHECK_FALSE(label(page, "hintLabel")->text().isEmpty());
}

TEST_CASE("без тега Title заголовком становится имя файла")
{
    NowPlaying page;
    SongEntry song = makeSong("Artist", "", "");
    song.uri = QStringLiteral("dir/sub/deep track.flac");
    page.setSong(&song);

    CHECK_EQ(label(page, "titleLabel")->text(), QStringLiteral("deep track.flac"));
}

TEST_CASE("лирика текущего трэка попадает в вид, чужой ответ отброшен")
{
    NowPlaying page;
    const SongEntry song = makeSong("Artist A", "Title T", "Album X");
    page.setSong(&song);

    feedLyrics(page, QStringLiteral("Artist A"), QStringLiteral("Title T"),
               QStringLiteral("первая строка\nвторая"));
    auto *lyrics = page.findChild<QPlainTextEdit *>(QStringLiteral("lyricsView"));
    REQUIRE(lyrics != nullptr);
    CHECK_EQ(lyrics->toPlainText(), QStringLiteral("первая строка\nвторая"));
    CHECK(label(page, "hintLabel")->text().isEmpty());

    // Ответ по трэку, который уже сменился: экран переписывать не должен.
    feedLyrics(page, QStringLiteral("Other"), QStringLiteral("Song"),
               QStringLiteral("чужая лирика"));
    CHECK_EQ(lyrics->toPlainText(), QStringLiteral("первая строка\nвторая"));
}

TEST_CASE("смена трэка сбрасывает прежний текст песни")
{
    NowPlaying page;
    const SongEntry first = makeSong("A", "One", "Al");
    page.setSong(&first);
    feedLyrics(page, QStringLiteral("A"), QStringLiteral("One"),
               QStringLiteral("текст первой"));

    auto *lyrics = page.findChild<QPlainTextEdit *>(QStringLiteral("lyricsView"));
    REQUIRE(lyrics != nullptr);
    CHECK_FALSE(lyrics->toPlainText().isEmpty());

    const SongEntry second = makeSong("B", "Two", "Al2");
    page.setSong(&second);
    // Чужой текст не должен пережить смену трэка.
    CHECK(lyrics->toPlainText().isEmpty());
}

TEST_CASE("отсутствие лирики у провайдеров показывается словами")
{
    NowPlaying page;
    const SongEntry song = makeSong("A", "One", "Al");
    page.setSong(&song);

    feedNoLyrics(page, QStringLiteral("A"), QStringLiteral("One"));
    CHECK(label(page, "hintLabel")->text().contains(QStringLiteral("lyrics"),
                                                    Qt::CaseInsensitive));
}

TEST_CASE("setSong(nullptr) и отключение очищают экран")
{
    NowPlaying page;
    const SongEntry song = makeSong("A", "One", "Al");
    page.setSong(&song);
    feedLyrics(page, QStringLiteral("A"), QStringLiteral("One"),
               QStringLiteral("текст"));

    // Поздний ответ после «ничего не играет» уже не должен попадать на экран.
    page.onConnectionChanged(false);
    CHECK(label(page, "hintLabel")->text().contains(QStringLiteral("Nothing")));

    auto *lyrics = page.findChild<QPlainTextEdit *>(QStringLiteral("lyricsView"));
    REQUIRE(lyrics != nullptr);
    feedLyrics(page, QStringLiteral("A"), QStringLiteral("One"),
               QStringLiteral("опоздавший текст"));
    CHECK(lyrics->toPlainText().isEmpty());

    page.setSong(nullptr);
    CHECK(label(page, "artistLabel")->text().isEmpty());
}

// ── Возврат окна: страница сверяется с тем, что играет сейчас ────────────────

namespace {

/** @brief Сервер, у которого играющий трэк меняет тест.
 *
 *  `Genre` подаёт только сервер: в `SongEntry`, который MainWindow приносит
 *  странице, этого тега нет. Значит, значение со вкладки могло попасть на экран
 *  ровно из одного места — из `currentsong`, отданного страницей на активации.
 */
FakeMpd::Responder liveTrack(std::atomic<int> *track)
{
    return [track](const std::string &command) -> std::string {
        if (command.rfind("status", 0) == 0)
            return "volume: 50\nrepeat: 0\nrandom: 0\nsingle: 0\nconsume: 0\n"
                   "playlist: 5\nplaylistlength: 2\nmixtime: 0\nstate: play\n"
                   "song: 0\nsongid: 12\nelapsed: 12\ntime: 240\nbitrate: 320\nOK\n";
        if (command.rfind("currentsong", 0) == 0) {
            const std::string genre = track->load() == 1 ? "Ambient" : "Synth-pop";
            return "file: the-dreaming/" + std::to_string(track->load()) + ".flac\n"
                   "Artist: Kate Bush\nTitle: Running Up That Hill\n"
                   "Album: The Dreaming\nDate: 1985\nTrack: 3\nGenre: " + genre + "\n"
                   "Time: 240\nPos: 0\nId: 12\nOK\n";
        }
        return "OK\n";
    };
}

/// Есть ли на странице надпись с таким текстом. Поля вкладок — дети приватных
/// виджетов, objectName им не задан, поэтому ищем по всему дереву.
bool showsText(const QWidget &page, const QString &text)
{
    const auto labels = page.findChildren<QLabel *>();
    for (const QLabel *l : labels)
        if (l->text() == text)
            return true;
    return false;
}

/// Трэк, который MainWindow принёс странице (@a n разводит их по TrackKey).
SongEntry fedSong(int n)
{
    SongEntry s;
    s.id     = 12;
    s.artist = QStringLiteral("Kate Bush");
    s.title  = QStringLiteral("Running Up That Hill");
    s.album  = QStringLiteral("The Dreaming");
    s.uri    = QStringLiteral("the-dreaming/%1.flac").arg(n);
    return s;
}

/** @brief Окно пользователя: стек вкладок в настоящем окне плюс живой сервер.
 *
 *  Порядок — как в MainWindow: окно поднято, соединение установлено, страница в
 *  стеке. Решение «открыта страница или нет» `BrowserStack` принимает по Show/Hide
 *  окна, поэтому окно здесь настоящее, а не выдуманное состояние теста.
 */
struct TrayRig {
    std::atomic<int> track{1};
    const QString socket = scratchSocketPath("now-playing-tray");
    FakeMpd mpd{socket};
    Connection conn;
    QWidget window;
    QStackedWidget *stack = new QStackedWidget(&window);
    BrowserStack browsers{stack};
    NowPlaying *page = nullptr;

    TrayRig()
    {
        REQUIRE(mpd.start());
        mpd.setResponder(liveTrack(&track));
        REQUIRE(conn.connectToServer(socket, 0, QString(), 5000));

        page = new NowPlaying;          // стек забирает страницу себе
        page->setConnection(&conn);
        browsers.addBrowser(page);

        window.show();
        browsers.setConnected(true);
        QCoreApplication::processEvents();
    }
};

} // namespace

TEST_CASE("Now Playing: окно вернули из трея — содержимое перечитано с сервера")
{
    TrayRig rig;
    const SongEntry one = fedSong(1);

    rig.page->setSong(&one);
    REQUIRE(showsText(*rig.page, QStringLiteral("Ambient")));   // вкладки первого трэка

    // Пользователь убирает интерфейс в трей и перематывает трэки. Пока окна нет,
    // теги страница принимает, а обложку, вкладки и лирику откладывает до
    // onActivate() — то есть до возврата окна.
    rig.window.hide();
    QCoreApplication::processEvents();
    rig.track.store(2);
    const SongEntry two = fedSong(2);
    rig.page->setSong(&two);
    QCoreApplication::processEvents();
    REQUIRE(showsText(*rig.page, QStringLiteral("Ambient")));   // вкладки ещё вчерашние

    // Открыть окно — значит сверить экран с тем, что играет сейчас. До того, как
    // стек следит за Show/Hide, onActivate() на возврате не звучал вовсе, и
    // пользователь видел вчерашние вкладки при сегоднящем трэке.
    rig.window.show();
    QCoreApplication::processEvents();
    CHECK(showsText(*rig.page, QStringLiteral("Synth-pop")));
    CHECK_FALSE(showsText(*rig.page, QStringLiteral("Ambient")));
}

TEST_CASE("Now Playing: под Low Memory Mode возврат из трея поднимает свёрнутое")
{
    Config::instance().setLowMemoryMode(true);
    {
        TrayRig rig;
        const SongEntry one = fedSong(1);
        rig.page->setSong(&one);
        REQUIRE(showsText(*rig.page, QStringLiteral("Ambient")));

        rig.window.hide();
        QCoreApplication::processEvents();
        CHECK_FALSE(showsText(*rig.page, QStringLiteral("Ambient")));
        CHECK(label(*rig.page, "hintLabel")->text().contains(
                  QStringLiteral("Low Memory Mode")));

        rig.window.show();
        QCoreApplication::processEvents();
        CHECK(showsText(*rig.page, QStringLiteral("Ambient")));
        CHECK_FALSE(label(*rig.page, "hintLabel")->text().contains(
                        QStringLiteral("Low Memory Mode")));
    }
    Config::instance().setLowMemoryMode(false);
}