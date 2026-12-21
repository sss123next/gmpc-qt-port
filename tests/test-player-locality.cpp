#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-player-locality.cpp
 * @brief Проба «файлы плеера — на этой ли машине»: решение и путь к нему.
 *
 * Верхняя половина проверяет `classify()` — это вся логика вердикта, и она обязана
 * ловить главный обман: каталог с тем же именем, что у сервера, но с другой базой
 * внутри. Нижняя половина гоняет пробу целиком через игрушечный MPD: там видно, что
 * выборка берётся из `listall` одним запросом, что отказ сервера не путается с чужим
 * деревом и что вердикт без доказательств перепробуется после обновления базы.
 */

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>

#include "core/mpd-endpoint.h"
#include "core/player-locality.h"

#include "fake-mpd.h"

namespace {

/// Создаёт файлы по относительным путям внутри каталога библиотеки.
void populate(const QString &root, const QStringList &relatives)
{
    for (const QString &rel : relatives) {
        const QString path = QDir(root).absoluteFilePath(rel);
        QDir().mkpath(QFileInfo(path).path());
        QFile file(path);
        if (file.open(QIODevice::WriteOnly))
            file.write("x");
    }
}

/// Ответ на `listall` одним списком файлов (рекурсивный обход даёт сразу все URI).
FakeMpd::Responder filesResponse(const QString &body)
{
    const QByteArray lines = body.toUtf8();
    return [lines](const std::string &command) -> std::string {
        if (command.rfind("listall", 0) != 0)
            return "OK\n";
        return std::string(lines.constData(), size_t(lines.size())) + "OK\n";
    };
}

/// Таймер отложенной пробы. Ищем по objectName — дети класса не API, а проверить
/// надо именно постановку/снятие таймера, которого извне не видно.
QTimer *retryTimer(const PlayerLocality &locality)
{
    return locality.findChild<QTimer *>(QStringLiteral("locality-retry"));
}

} // namespace

// ── Решение ──────────────────────────────────────────────────────────────────

TEST_CASE("PlayerLocality: каталог читается и выборка на месте — плеер локальный")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac", "artist/album/two.flac"});

    const auto st = PlayerLocality::classify(
        lib.path(), {"artist/album/one.flac", "artist/album/two.flac"}, QString());

    CHECK(st.verdict == PlayerLocality::Verdict::Local);
    CHECK(st.reason == PlayerLocality::Reason::None);
    CHECK(st.sampled == 2);
    CHECK(st.matched == 2);
    CHECK_FALSE(PlayerLocality::reprobeOnDatabase(st));
}

TEST_CASE("PlayerLocality: тот же путь, другая база — плеер удалённый")
{
    // Ровно тот ложный случай, из-за которого недостаточно `QDir(dir).exists()`:
    // локальный каталог с именем как у сервера, но с другими файлами внутри.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"different/records/only-this.flac"});

    const auto st = PlayerLocality::classify(
        lib.path(), {"artist/album/one.flac", "artist/album/two.flac"}, QString());

    CHECK(st.verdict == PlayerLocality::Verdict::Remote);
    CHECK(st.matched == 0);
}

TEST_CASE("PlayerLocality: половина выборки пропала — локальным не считаем")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac"});

    const auto st = PlayerLocality::classify(
        lib.path(), {"artist/album/one.flac", "artist/album/gone.flac"}, QString());

    CHECK(st.verdict == PlayerLocality::Verdict::Remote);
    CHECK(st.matched == 1);
}

TEST_CASE("PlayerLocality: файл внутри архива — контейнер здесь, значит и файл здесь")
{
    // Замер с Windows: библиотека на месте, `listall` отвечает, файлы играют — а вердикт
    // «Remote», потому что одним из трёх образцов оказался путь сквозь zip. MPD читает
    // содержимое архивов сам (`zipfs`), каталога с именем архива на диске нет, и обычный
    // exists() такого пути не видит; одного archived образца хватало, чтобы местный
    // плеер был записан в удалённые.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/live.flac", "sets/set.zip"});

    const auto st = PlayerLocality::classify(
        lib.path(), {"artist/album/live.flac", QStringLiteral("sets/set.zip/Inside/track.mp3")},
        QString());

    CHECK(st.sampled == 2);
    CHECK(st.matched == 2);
    CHECK(st.verdict == PlayerLocality::Verdict::Local);
    CHECK(st.reason == PlayerLocality::Reason::None);

    // Тот же путь сквозь архив, которого здесь нет, обязан остаться оплошностью:
    // доказательство локальности — конкретный контейнер на этом диске.
    const auto miss = PlayerLocality::classify(
        lib.path(), {QStringLiteral("sets/absent.zip/Inside/track.mp3")}, QString());
    CHECK(miss.verdict == PlayerLocality::Verdict::Remote);
    CHECK(miss.matched == 0);
}

TEST_CASE("PlayerLocality: каталога нет — Remote; каталога не было — Unknown")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());

    // Каталог назван (пользователем или конфигом), но здесь его нет. Это «далеко»
    // честно — и с причиной: чаще всего путь относится к другой машине.
    const auto unreadable = PlayerLocality::classify(
        lib.path() + QStringLiteral("/absent"), {"a.flac"}, QString());
    CHECK(unreadable.verdict == PlayerLocality::Verdict::Remote);
    CHECK(unreadable.reason == PlayerLocality::Reason::MusicDirectoryUnreadable);

    // А пустой каталог — это не «далеко», а «неизвестно»: на Windows над TCP сервер
    // `config` не отдаёт ничего, и прежний код врал именно здесь.
    const auto unknown = PlayerLocality::classify(QString(), {"a.flac"}, QString());
    CHECK(unknown.verdict == PlayerLocality::Verdict::Unknown);
    CHECK(unknown.reason == PlayerLocality::Reason::MusicDirectoryUnknown);
}

TEST_CASE("PlayerLocality: проверять нечем — пустая выборка это удалённый плеер")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());

    const auto st = PlayerLocality::classify(lib.path(), {}, QString());
    CHECK(st.verdict == PlayerLocality::Verdict::Remote);
    CHECK(st.sampled == 0);
    // Диск закрыт, но «далеко» здесь — лишь следствие: в базе нечего проверять.
    CHECK(st.reason == PlayerLocality::Reason::NothingToCheck);
    CHECK(PlayerLocality::reprobeOnDatabase(st));
}

TEST_CASE("PlayerLocality: сервер не ответил — вердикта нет, а не «удалённый»")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"a.flac"});

    // Файлы лежат здесь, но без ответа сервера это не доказательство: выдумывать
    // локальность (или удалённость) не за чем.
    const auto st = PlayerLocality::classify(lib.path(), {"a.flac"},
                                             QStringLiteral("permission denied"));
    CHECK(st.verdict == PlayerLocality::Verdict::Unknown);
    CHECK(st.reason == PlayerLocality::Reason::ServerError);
    CHECK(st.error == QStringLiteral("permission denied"));
}

TEST_CASE("PlayerLocality: URI наружу из каталога совпадением не считается")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"a.flac"});

    // Абсолютный путь и путь «наверх» сошлись бы на любой файл вне библиотеки,
    // и чужой сервер прокричал бы «локальный».
    CHECK(PlayerLocality::classify(lib.path(), {QStringLiteral("/etc/hostname")},
                                   QString()).verdict
          == PlayerLocality::Verdict::Remote);
    CHECK(PlayerLocality::classify(
              lib.path(), {QStringLiteral("../") + lib.path().section(QLatin1Char('/'), -1)
                           + QStringLiteral("/a.flac")}, QString()).verdict
          == PlayerLocality::Verdict::Remote);
    CHECK(PlayerLocality::classify(lib.path(), {QStringLiteral("http://host/a.flac")},
                                   QString()).verdict
          == PlayerLocality::Verdict::Remote);
}

TEST_CASE("PlayerLocality: путь Windows вне библиотеки — не совпадение")
{
    // На Windows QDir::cleanPath разворачивает «\» в «/», из-за чего прежний фильтр,
    // смотревший на ведущий «\», не срабатывал никогда: «C:/Windows/win.ini»
    // сошёлся бы за прочитанный файл библиотеки — и чужой сервер объявился бы
    // локальным. Проверка на букву диска работает на обеих ОС одинаково.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"a.flac"});

    // Рядом кладём настоящий файл библиотеки: если чужой путь всё же пройдёт фильтр,
    // выбранка станет из двух файлов и один из них не прочитается — тест это увидит.
    for (const QString &outside : {QStringLiteral("C:/Windows/win.ini"),
                                   QStringLiteral("C:\\Windows\\win.ini"),
                                   QStringLiteral("\\\\server\\share\\a.flac")}) {
        INFO(outside);
        const auto st = PlayerLocality::classify(lib.path(), {"a.flac", outside},
                                                 QString());
        CHECK(st.sampled == 1);
        CHECK(st.matched == 1);
        CHECK(st.verdict == PlayerLocality::Verdict::Local);
    }
}

// ── Проба целиком: игрушечный MPD ────────────────────────────────────────────

TEST_CASE("PlayerLocality: проба по listall подтверждает локальный плеер")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac", "artist/album/two.flac"});

    const QString socket = scratchSocketPath("locality-local");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());
    mpd.setResponder(filesResponse(
        QStringLiteral("file: artist/album/one.flac\nfile: artist/album/two.flac\n")));

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.setMusicDir(lib.path());
    locality.refresh();

    REQUIRE(spy.wait(5000));
    CHECK(locality.diskReadsAllowed());
    CHECK(locality.state().matched == 2);
    // Один запрос на весь заход: `listall` рекурсивен на стороне сервера, спускаться
    // самим по `lsinfo` (round trip на уровень) больше нечем доказывать.
    CHECK(mpd.commands() == std::vector<std::string>{"listall"});
}

TEST_CASE("PlayerLocality: файл на второй глубине — его отдаёт тот же listall")
{
    // Типичная раскладка: в корне одни папки, файлы на «Artist/Album/файл». Раньше
    // за этим был спуск по lsinfo; теперь рекурсию делает сервер, а нам всё ещё
    // нужен один-единственный ответ.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac"});

    const QString socket = scratchSocketPath("locality-deep");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());
    mpd.setResponder(filesResponse(
        QStringLiteral("directory: artist\ndirectory: artist/album\n"
                       "file: artist/album/one.flac\n")));

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.setMusicDir(lib.path());
    locality.refresh();

    REQUIRE(spy.wait(5000));
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Local);
    CHECK(locality.state().matched == 1);
    CHECK(mpd.commands() == std::vector<std::string>{"listall"});
}

TEST_CASE("PlayerLocality: тех же файлов здесь нет — проба говорит «удалённый»")
{
    // Каталог существует (имя-то совпало), файлов из базы сервера — нет.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());

    const QString socket = scratchSocketPath("locality-remote");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());
    mpd.setResponder(filesResponse(QStringLiteral("file: artist/album/one.flac\n")));

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.setMusicDir(lib.path());
    locality.refresh();

    REQUIRE(spy.wait(5000));
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Remote);
    CHECK_FALSE(locality.diskReadsAllowed());
    CHECK(locality.state().sampled == 1);
    CHECK(locality.state().matched == 0);
    // И такой «удалённый» перепробуется: несовпавший URI — не обязательно чужое
    // дерево, индекс MPD отдаёт и то, чего на диске уже нет (замер на живом сервере).
    CHECK(PlayerLocality::reprobeOnDatabase(locality.state()));
}

TEST_CASE("PlayerLocality: отказ listall — вердикт неизвестен")
{
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac"});

    const QString socket = scratchSocketPath("locality-denied");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());
    mpd.setResponder([](const std::string &) -> std::string {
        return "ACK [5@0] {listall} Permission Denied\n";
    });

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.setMusicDir(lib.path());
    locality.refresh();

    REQUIRE(spy.wait(5000));
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Unknown);
    CHECK_FALSE(locality.state().error.isEmpty());
    // Файлы лежат здесь, но без ответа сервера это не знание — диск закрыт.
    CHECK_FALSE(locality.diskReadsAllowed());
    // Отказ — не «доказать нечем»: перестройка базы тут ничего не добавит.
    locality.databaseChanged();
    CHECK_FALSE(retryTimer(locality)->isActive());
}

TEST_CASE("PlayerLocality: пустая база — Remote без опоры, его перепробуем после update")
{
    // Индекс MPD — не файловое дерево: пустой `listall` чаще значит «базу ещё не
    // построили», чем «плеер в другой машине». Вердикт всё равно Remote (локальных
    // обложек в пустой базе нет), но на `database` проба должна пройти заново.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac"});

    const QString socket = scratchSocketPath("locality-empty");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());
    mpd.setResponder(filesResponse(QString()));

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.setMusicDir(lib.path());
    locality.refresh();

    REQUIRE(spy.wait(5000));
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Remote);
    CHECK(locality.state().sampled == 0);
    CHECK(PlayerLocality::reprobeOnDatabase(locality.state()));

    locality.databaseChanged();
    CHECK(retryTimer(locality)->isActive());
    locality.databaseChanged();   // пачка событий от одной перестройки — одна проба
    CHECK(retryTimer(locality)->isActive());

    // Таймер на 30 с тесту не выжидать: ставим ему нулевой интервал и проверяем, что
    // сработав он действительно идёт к серверу и принимает новый ответ.
    mpd.setResponder(filesResponse(QStringLiteral("file: artist/album/one.flac\n")));
    retryTimer(locality)->start(0);
    REQUIRE(spy.wait(5000));
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Local);
    CHECK(locality.state().sampled == 1);
    CHECK_FALSE(PlayerLocality::reprobeOnDatabase(locality.state()));
    CHECK(locality.diskReadsAllowed());

    // Устоявшийся вердикт перестройка базы не касается: round trip зря не гоняем.
    locality.databaseChanged();
    CHECK_FALSE(retryTimer(locality)->isActive());
}

TEST_CASE("PlayerLocality: без каталога и без процесса MPD — Unknown, сервер не троган")
{
    const QString socket = scratchSocketPath("locality-nodir");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    // Поиск местного MPD подменяем: на машине разработчика может стоять свой демон,
    // и без шва исход зависел бы от него (см. setProcessProbe).
    locality.setProcessProbe([] { return MpdProcessInfo{}; });
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.refresh();   // setMusicDir не вызывался

    REQUIRE(spy.wait(5000));
    // Round trip за выборкой ничего не добавил бы: сверять пути не с чем.
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Unknown);
    CHECK(locality.state().reason == PlayerLocality::Reason::MusicDirectoryUnknown);
    CHECK(mpd.commands().empty());
}

TEST_CASE("PlayerLocality: каталог найден в конфиге местного MPD — проба идёт")
{
    // Единственный путь узнать каталог там, где сервер `config` не отдаёт его вовсе
    // (Windows над TCP): конфиг процесса, который сам с этим каталогом и запустился.
    // Найденное — лишь кандидат: решают файлы, поэтому проба обязана дойти до
    // сервера и сверить их, а не объявить локальность по факту чтения конфига.
    QTemporaryDir lib;
    REQUIRE(lib.isValid());
    populate(lib.path(), {"artist/album/one.flac"});

    const QString socket = scratchSocketPath("locality-fromproc");
    FakeMpd mpd(socket);
    REQUIRE(mpd.start());
    mpd.setResponder(filesResponse(QStringLiteral("file: artist/album/one.flac\n")));

    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);
    MpdProcessInfo proc;
    proc.found = true;
    proc.pid = 4242;
    proc.confPath = QStringLiteral("/etc/mpd.conf");
    proc.musicDirectory = lib.path();
    locality.setProcessProbe([proc] { return proc; });
    locality.setEndpoint(MpdEndpoint{socket, 0, QString(), 5000});
    locality.refresh();

    REQUIRE(spy.wait(5000));
    CHECK(locality.state().musicDir == lib.path());
    CHECK(locality.state().verdict == PlayerLocality::Verdict::Local);
    CHECK(locality.diskReadsAllowed());
    CHECK_FALSE(mpd.commands().empty());
}

TEST_CASE("PlayerLocality: reset снимает вердикт, адрес без пробы молчит")
{
    PlayerLocality locality;
    QSignalSpy spy(&locality, &PlayerLocality::stateChanged);

    locality.setMusicDir(QStringLiteral("/music"));
    CHECK(spy.count() == 0);        // адрес не задан — refresh() не о чём просить
    locality.refresh();
    CHECK(spy.count() == 0);

    locality.reset();
    REQUIRE(spy.count() == 1);
    CHECK(spy.takeFirst().at(0).value<PlayerLocality::State>().verdict
          == PlayerLocality::Verdict::Unknown);
    CHECK_FALSE(locality.diskReadsAllowed());
}

int main(int argc, char *argv[])
{
    // Context раньше приложения — иначе QApplication переживает контекст и падает
    // на выходе (замерено на test-status-bar; см. KB practices::testing).
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    return ctx.run();
}
