#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-low-memory.cpp
 * @brief Low Memory Mode: данные вкладок должны уходить из процесса, а не прятаться.
 *
 *  Что этот файл держит на месте:
 *   1. Пока страница очереди не открывалась (или была свёрнута), в модели нет
 *      играющего трэка. Позиция из `status` при этом совпадала с оставшейся строкой,
 *      и модель выдавала её за играющий трэк — «now playing» и мини-плеер молчали,
 *      потому что трэк-ключ больше не менялся.
 *   2. `free()` возвращает блоки аллокатору, а не ядру. Отдаёт их ядру
 *      `releaseFreePages()`: меряем RSS до и после ухода со страницы — и со
 *      страницей очереди (она тримит себя сама), и со страницей, которая о триме не
 *      знает ничего (его берёт на себя BrowserStack) — это покрытие всех прочих
 *      вкладок сразу.
 *   3. `QList` в Qt 6 при `clear()` и при присваивании пустого оставляет за собой
 *      `allocatedCapacity()`: элементы мертвы, массив занят, и отдавать нечего.
 *
 *  Красные значения тех же замеров (пороги стоят между ними и зелёными): без trim в
 *  стеке чужая страница возвращает 0 КиБ из 26 488; вместо `releaseContainer` —
 *  11 796 КиБ из 26 488, а массив из 400 тыс. строк — 0 КиБ из 146 876. Зелёные:
 *  26 848 из 26 932, 26 476 из 26 480, 146 876 из 146 876.
 *
 *  Чем не покрыто: worker-копия очереди (её чистит `QueueSync::reset()`, а
 *  наполнить её можно только живым сервером) и решение MainWindow не накладывать
 *  запоздалый `queueReplaced` на скрытую вкладку (живёт в mainwindow.cpp).
 */

#include <QApplication>
#include <QStackedWidget>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

#include <fcntl.h>
#include <malloc.h>
#include <unistd.h>

#include "browsers/browser-widget.h"
#include "browsers/current-playlist.h"
#include "core/config.h"
#include "core/connection.h"
#include "core/mpd-commands.h"
#include "core/playlist-model.h"
#include "core/queue-sync.h"
#include "gui/browser-stack.h"
#include "tools/mem.h"

namespace {

QTemporaryDir *g_configHome = new QTemporaryDir();

/// Свои настройки, чтобы тест не читал и не писал `~/.config/gmpc-qt`.
struct PrivateConfigHome {
    PrivateConfigHome()
    {
        qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8());
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
} privateConfigHome;

/// Страница, которой lifecycle не нужен вовсе — на неё и уходим из очереди.
class PlainPage : public BrowserWidget {
public:
    using BrowserWidget::BrowserWidget;
    QString title() const override { return QStringLiteral("Plain"); }
};

/** @brief VmRSS процесса, КиБ (0 — если не читается).
 *
 *  procfs отдаёт `st_size == 0`, поэтому QFile/QTextStream с `atEnd()` видят пустой
 *  файл и честно возвращают ноль байт — только сырое чтение до EOF.
 */
long rssKib()
{
    const int fd = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return 0;
    char buf[256] = {};
    const ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0)
        return 0;
    // Поля: size resident shared text lib data dt — всё в страницах.
    const QStringList fields =
        QString::fromLatin1(buf, qsizetype(n)).split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const long pageSizeKib = sysconf(_SC_PAGESIZE) / 1024;
    return fields.value(1).toLong() * (pageSizeKib > 0 ? pageSizeKib : 4);
}

/// Точка отсчёта замера: RSS с уже убранной верхней свободной памятью.
///
/// Без этого `base` наследует дыры предыдущего кейса: загрузка ложится в них, а не
/// в новые страницы, и стоимость загрузки измеряется относительно чужого мусора. На
/// прогоне без trim в стеке (предыдущий кейс оставил 26 МиБ незабрать) очередь
/// «стоила» 808 КиБ вместо 26 МиБ — при том что освободила она ровно столько же.
long baselineKib()
{
    releaseFreePages();
    QCoreApplication::processEvents();
    return rssKib();
}

/// Строки очереди для замера. Много, чтобы шум аллокатора тонул в сигнале.
constexpr int kQueueRows = 40000;
/// Строк без содержимого: здесь важна не цена строк, а цена одного массива.
constexpr int kFatRows = 400000;

SongEntry makeSong(int id)
{
    SongEntry s;
    s.id = id;
    s.pos = id - 1;
    s.artist = QStringLiteral("Artist %1").arg(id % 4000);
    s.title = QStringLiteral("Track number %1").arg(id);
    s.album = QStringLiteral("Album %1").arg(id % 900);
    s.uri = QStringLiteral("Group %1/Disc %2/Track %3.flac")
                .arg(id % 4000, 3, 10, QLatin1Char('0'))
                .arg(id % 7, 2, 10, QLatin1Char('0'))
                .arg(id % 13, 2, 10, QLatin1Char('0'));
    s.date = QStringLiteral("2%1").arg(1990 + id % 35);
    s.duration = 180 + id % 120;
    return s;
}

/// Очередь вида реального сервера: пять своих строк на каждую строку таблицы.
QList<SongEntry> makeQueue(int n)
{
    QList<SongEntry> list;
    list.reserve(n);
    for (int i = 1; i <= n; ++i)
        list.append(makeSong(i));
    return list;
}

/** @brief Страница, которая освободила данные и про аллокатор не вспомнила.
 *
 *  Ровно так выглядят FileBrowser, DatabaseBrowser, SearchBrowser и
 *  PlaylistEditor: странице известно, *что* у неё тяжёлое, но не известно, в
 *  какой арене glibc это умерло. Возврат страниц ядру — забота того, кто
 *  страницу сворачивает (BrowserStack::deactivateActive); иначе об этом обязана
 *  была бы помнить каждая страница, и первая же новая — забыла бы.
 */
class FreeingPage : public BrowserWidget {
public:
    using BrowserWidget::BrowserWidget;
    QString title() const override { return QStringLiteral("Freeing"); }

    void load(int rows)
    {
        rows_.reserve(rows);
        for (int i = 1; i <= rows; ++i)
            rows_.append(makeSong(i));
    }
    [[nodiscard]] int loaded() const { return static_cast<int>(rows_.size()); }

    void onDeactivate() override { releaseContainer(rows_); }

private:
    QList<SongEntry> rows_;
};

/** @brief Страница, у которой всё тяжёлое — один контейнер, без строк внутри.
 *
 *  Нужна тем, что у неё цена данных и ёмкость данных — один и тот же блок: 40
 *  тыс. пустых `SongEntry` стоят ровно `40 000 × sizeof(SongEntry)` и держатся
 *  одним массивом. Осталась ёмкость — вернулся ноль; отпустили массив — вернулись
 *  почти все МиБ. С текстовыми строками такой чистоты нет: их аллокации живут
 *  среди остальной кучи, и сколько из них уйдёт ядру зависит от раскладки арены.
 */
class FatPage : public BrowserWidget {
public:
    using BrowserWidget::BrowserWidget;
    QString title() const override { return QStringLiteral("Fat"); }

    void load(int rows)
    {
        rows_.clear();
        rows_.reserve(rows);
        for (int i = 0; i < rows; ++i)
            rows_.append(SongEntry{});
    }
    [[nodiscard]] qsizetype capacity() const { return rows_.capacity(); }

    void onDeactivate() override { releaseContainer(rows_); }

private:
    QList<SongEntry> rows_;
};

/// Ёмкость контейнера после того, как от него избавились одним из способов.
template <class Fn>
qsizetype capacityAfter(Fn &&fn)
{
    QList<SongEntry> rows = makeQueue(1000);
    REQUIRE(rows.capacity() >= 1000);
    fn(rows);
    return rows.capacity();
}

} // namespace

TEST_CASE("Qt 6 освобождает контейнер вместе с его ёмкостью")
{
    // Контейнер, оставшийся с ёмкостью, — это объём, который trim отдать не
    // может: блоки заняты, хотя элементов в них нет. Кейс фиксирует, какой из
    // способов расстаться с данными освобождает и буфер под ними.
    MESSAGE("clear() -> capacity=" << capacityAfter([](QList<SongEntry> &rows) { rows.clear(); }));
    MESSAGE("= {} -> capacity=" << capacityAfter([](QList<SongEntry> &rows) { rows = {}; }));
    CHECK_EQ(capacityAfter([](QList<SongEntry> &rows) { QList<SongEntry>().swap(rows); }), 0);
}

TEST_CASE("свёрнутая копия очереди не выдаёт чужой трэк под текущую позицию")
{
    PlaylistModel model;
    // Так выглядит страница очереди, ушедшая в LMM-сворачивание: одна строка,
    // сохранившая и pos, и id трэка, который играл тогда.
    model.setSongs({makeSong(1)});
    model.setCurrentSong(1, 0);
    REQUIRE(model.currentSong() != nullptr);
    CHECK_EQ(model.currentSong()->id, 1);

    // Трэк сменился. Идентификатора в копии нет, а позиция та же (первый трэк
    // альбома, `repeat one`, возврат к началу очереди — сколько угодно случаев).
    // Раньше модель возвращала строку id=1: вызывающий видел «играть нечего»? Нет
    // — он видел предыдущий трэк, трэк-ключ не менялся, и мини-плеер не показывался
    // всю жизнь этой одной строки.
    model.setCurrentSong(2, 0);
    CHECK(model.currentSong() == nullptr);
    CHECK_EQ(model.currentSongId(), 2);   // сервер-то трэк назвал

    // Когда идентификатора нет вовсе (сервер его не сообщал), позиция — единственный
    // ключ, и она обязана работать.
    model.setCurrentSong(-1, 0);
    REQUIRE(model.currentSong() != nullptr);
    CHECK_EQ(model.currentSong()->id, 1);
}

TEST_CASE("LMM: очередь возвращается ядру при уходе со страницы")
{
    Config::instance().setLowMemoryMode(true);

    PlaylistModel model;
    Connection conn;
    MpdCommands cmds(&conn);
    QueueSync sync;

    QStackedWidget stack;
    BrowserStack browsers(&stack);
    auto *other = new PlainPage;
    auto *queue = new CurrentPlaylist(&conn, &cmds, &model);
    queue->setQueueSync(&sync);
    browsers.addBrowser(other);
    browsers.addBrowser(queue);
    browsers.setConnected(true);
    stack.show();

    // Страница активна: на ней и читаем очередь, как это делает onActivate().
    browsers.setActiveIndex(1);
    QCoreApplication::processEvents();

    const long base = baselineKib();
    // Очередь передаётся временным списком: к моменту замера живёт только её копия
    // в модели — ровно как в приложении, где держателей у строк очереди не остаётся.
    model.setSongs(makeQueue(kQueueRows));
    // Играющий трэк модели сообщает MainWindow (onStatusChanged → setCurrentSong).
    // Без этого onDeactivate сворачивает очередь в clear(), а не в одну строку, и
    // ветка, которая нас интересует, не исполняется.
    model.setCurrentSong(kQueueRows, kQueueRows - 1);
    QCoreApplication::processEvents();

    const long loaded = rssKib();
    const long loadCost = loaded - base;

    browsers.setActiveIndex(0);   // уходим: на этом и висел баг «память не чистится»
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();

    const long freed = rssKib();
    const long returned = loaded - freed;
    MESSAGE("rss КиБ: base=" << base << " loaded=" << loaded << " after=" << freed
                             << " | очередь стоила " << loadCost
                             << ", вернулось " << returned);

    // Таблица свёрнута, но играющий трэк остался: на нём держатся Now Playing и
    // мини-плеер, пока очередь не перечитана.
    CHECK_EQ(model.rowCount({}), 1);
    REQUIRE(model.currentSong() != nullptr);
    CHECK_EQ(model.currentSong()->id, kQueueRows);

    CHECK(loadCost > 8 * 1024);   // 40 тыс. строк действительно что-то стоили

#if defined(__GLIBC__)
    // Замер на этой машине: с trim вернулось 26 880 КиБ из 27 008, без него —
    // 14 848: часть страниц `free()` отдаёт сам (свободный блок лёг поверх кучи),
    // остальное при держателях ниже остаётся дырками. Порог в три четверти между
    // этими двумя числами — тест краснеет, если освобождение убрать.
    CHECK(returned > loadCost * 3 / 4);
#else
    MESSAGE("malloc_trim не glibc — возврат памяти не проверяется");
#endif
}

TEST_CASE("LMM: освобождённое возвращает ядру стек вкладок")
{
    // Страница освободила свои строки и больше ничего не делала — так поступают
    // FileBrowser, DatabaseBrowser, SearchBrowser и PlaylistEditor. Возврат страниц
    // ядру лежит на BrowserStack, поэтому одного кейса хватает на все них: стоит
    // убрать `releaseFreePages()` из `deactivateActive`, как возвращается 0 КиБ из
    // 26 488 (замер) — ядро не забирает освобождённое само, оно ждёт trim.
    Config::instance().setLowMemoryMode(true);

    QStackedWidget stack;
    BrowserStack browsers(&stack);
    auto *other = new PlainPage;
    auto *page = new FreeingPage;
    browsers.addBrowser(other);
    browsers.addBrowser(page);
    browsers.setConnected(true);
    stack.show();
    browsers.setActiveIndex(1);
    QCoreApplication::processEvents();

    const long base = baselineKib();
    page->load(kQueueRows);
    QCoreApplication::processEvents();

    const long loaded = rssKib();
    const long loadCost = loaded - base;

    browsers.setActiveIndex(0);
    QCoreApplication::processEvents();

    const long returned = loaded - rssKib();
    MESSAGE("rss КиБ: base=" << base << " loaded=" << loaded
                             << " | страница стоила " << loadCost
                             << ", вернулось " << returned);

    CHECK_EQ(page->loaded(), 0);       // строки отпущены самой страницей
    CHECK(loadCost > 8 * 1024);        // и на что-то действительно пришли

#if defined(__GLIBC__)
    // Зелёное здесь — 26 476 КиБ из 26 480; красное без trim в стеке — 0. Порог в
    // три четверти оставляем общим со стеком страниц: до red'а далеко с любой стороны.
    CHECK(returned > loadCost * 3 / 4);
#else
    MESSAGE("malloc_trim не glibc — возврат памяти не проверяется");
#endif
}

TEST_CASE("LMM: страница отдаёт и ёмкость контейнера")
{
    // Второй брак того же расставания: элементы умерли, а массив под ними жив.
    // Здесь у данных и ёмкости один блок на всех, так что цифра говорит прямо:
    // отпустили массив — вернулись 146 876 КиБ из 146 876; оставили (Qt 6 так делает
    // и после `clear()`, и после `= {}`) — 0 КиБ.
    Config::instance().setLowMemoryMode(true);

    QStackedWidget stack;
    BrowserStack browsers(&stack);
    auto *other = new PlainPage;
    auto *page = new FatPage;
    browsers.addBrowser(other);
    browsers.addBrowser(page);
    browsers.setConnected(true);
    stack.show();
    browsers.setActiveIndex(1);

    const long base = baselineKib();
    page->load(kFatRows);
    const long loaded = rssKib();
    const long loadCost = loaded - base;

    browsers.setActiveIndex(0);

    const long returned = loaded - rssKib();
    MESSAGE("rss КиБ: base=" << base << " loaded=" << loaded
                             << " | массив стоил " << loadCost
                             << ", вернулось " << returned);

    CHECK_EQ(page->capacity(), 0);     // ёмкость отпущена, а не переиспользована потом
    CHECK(loadCost > 8 * 1024);

#if defined(__GLIBC__)
    CHECK(returned > loadCost * 9 / 10);
#else
    MESSAGE("malloc_trim не glibc — возврат памяти не проверяется");
#endif
}

TEST_CASE("LMM: свёрнутая в пусто очередь тоже уходит из процесса")
{
    // Вторая ветка CurrentPlaylist::onDeactivate(): `model_->clear()`, когда
    // играющего трэка в копии нет (стоп, или сервер его не назвал). Здесь намеренно
    // не вызывается setCurrentSong: curId_ и curPos_ остаются −1, и onDeactivate
    // идёт именно в clear() — ветка, в которой `QList` по умолчанию оставил бы за
    // собой массив строк (см. tools/mem.h).
    Config::instance().setLowMemoryMode(true);

    PlaylistModel model;
    Connection conn;
    MpdCommands cmds(&conn);
    QueueSync sync;

    QStackedWidget stack;
    BrowserStack browsers(&stack);
    auto *other = new PlainPage;
    auto *queue = new CurrentPlaylist(&conn, &cmds, &model);
    queue->setQueueSync(&sync);
    browsers.addBrowser(other);
    browsers.addBrowser(queue);
    browsers.setConnected(true);
    stack.show();
    browsers.setActiveIndex(1);
    QCoreApplication::processEvents();

    const long base = baselineKib();
    model.setSongs(makeQueue(kQueueRows));
    QCoreApplication::processEvents();

    const long loaded = rssKib();
    const long loadCost = loaded - base;

    browsers.setActiveIndex(0);
    QCoreApplication::processEvents();
    QCoreApplication::processEvents();

    const long returned = loaded - rssKib();
    MESSAGE("rss КиБ: base=" << base << " loaded=" << loaded
                             << " | очередь стоила " << loadCost
                             << ", вернулось " << returned);

    CHECK_EQ(model.rowCount({}), 0);
    CHECK(model.currentSong() == nullptr);
    CHECK(loadCost > 8 * 1024);

#if defined(__GLIBC__)
    // Зелёное здесь — 26 924 КиБ из 26 912: `PlaylistModel::clear()` отдаёт и массив.
    // Красное — 11 796 из 26 488: `clear()` в Qt 6 оставляет ёмкость занятой, а это
    // 15 МиБ из 26 — ровно то «где-то 20% не освобождается», с которого разбор и
    // начался. Порог тот же, что и в кейсах выше: до красного с любой стороны далеко.
    CHECK(returned > loadCost * 3 / 4);
#else
    MESSAGE("malloc_trim не glibc — возврат памяти не проверяется");
#endif
}

int main(int argc, char *argv[])
{
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    return ctx.run();
}
