#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-mpd-process.cpp
 * @brief Как из запущенного на этой машине MPD достаётся его music_directory.
 *
 * Разбор (argv, mpd.conf) — чистые функции, проверяются напрямую. Платформенный
 * обход проверяется на фиктивном дереве, устроенном как /proc: подменить настоящую
 * перемонтировку namespaces в тест нельзя, а путь `<root>/<pid>/{comm,cmdline,cwd,root}`
 * — тот же самый, что читает `discover()`.
 */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include "core/mpd-process.h"

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

namespace {

/// Пишет файл, создавая каталоги. Падает на ошибке — без файла тест бессмысленен.
void write(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).path());
    QFile file(path);
    REQUIRE(file.open(QIODevice::WriteOnly));
    file.write(data);
}

/// argv как в /proc/<pid>/cmdline: поля разделены NUL.
QByteArray argvLine(const QStringList &args)
{
    QByteArray raw;
    for (const QString &arg : args) {
        raw += arg.toLocal8Bit();
        raw += '\0';
    }
    return raw;
}

/** @brief Фиктивное дерево процессов.
 *
 *  @param pid       номер процесса
 *  @param comm      содержимое comm (имя процесса)
 *  @param args      argv целиком, включая argv[0]
 *  @param procRoot  куда положить дерево (возвращается для удобства)
 */
void addProcess(const QString &procRoot, const QString &pid, const QString &comm,
                const QStringList &args)
{
    const QString dir = procRoot + QLatin1Char('/') + pid;
    write(dir + QStringLiteral("/comm"), (comm + QLatin1Char('\n')).toUtf8());
    write(dir + QStringLiteral("/cmdline"), argvLine(args));
}

/// Делает symlink, если файловая система это умеет (на Windows QFile::link может
/// копировать вместо ссылки — тогда кейс про относительные пути ничего не докажет).
bool makeSymlink(const QString &target, const QString &link)
{
    QDir().mkpath(QFileInfo(link).path());
    QFile::remove(link);
    return QFile::link(target, link);
}

} // namespace

// ── Командная строка ─────────────────────────────────────────────────────────

TEST_CASE("splitCommandLine: кавычки и экранирование")
{
    CHECK(mpdprocess::splitCommandLine(QStringLiteral("/usr/bin/mpd /etc/mpd.conf"))
          == QStringList({QStringLiteral("/usr/bin/mpd"), QStringLiteral("/etc/mpd.conf")}));

    // Пробел внутри кавычек — часть пути, а не разделитель.
    CHECK(mpdprocess::splitCommandLine(
              QStringLiteral("\"C:\\Program Files\\mpd\\mpd.exe\" \"C:\\mpd\\my conf.conf\""))
          == QStringList({QStringLiteral("C:\\Program Files\\mpd\\mpd.exe"),
                          QStringLiteral("C:\\mpd\\my conf.conf")}));

    CHECK(mpdprocess::splitCommandLine(QStringLiteral("mpd \\\"quoted.conf\\\""))
          == QStringList({QStringLiteral("mpd"), QStringLiteral("\"quoted.conf\"")}));

    CHECK(mpdprocess::splitCommandLine(QString()).isEmpty());
    CHECK(mpdprocess::splitCommandLine(QStringLiteral("    ")).isEmpty());
}

TEST_CASE("confPathFromArgs: позиционный, -c и --config")
{
    // С 0.23 конфиг — позиционный аргумент.
    CHECK_EQ(mpdprocess::confPathFromArgs({QStringLiteral("/etc/mpd.conf")}),
             QStringLiteral("/etc/mpd.conf"));
    // Флаги до пути не делают его флагом.
    CHECK_EQ(mpdprocess::confPathFromArgs({QStringLiteral("--no-daemon"),
                                          QStringLiteral("/etc/mpd.conf")}),
             QStringLiteral("/etc/mpd.conf"));

    CHECK_EQ(mpdprocess::confPathFromArgs({QStringLiteral("-c"),
                                          QStringLiteral("/etc/mpd.conf")}),
             QStringLiteral("/etc/mpd.conf"));
    CHECK_EQ(mpdprocess::confPathFromArgs({QStringLiteral("--config=/etc/mpd.conf")}),
             QStringLiteral("/etc/mpd.conf"));
    CHECK_EQ(mpdprocess::confPathFromArgs({QStringLiteral("-c/etc/mpd.conf")}),
             QStringLiteral("/etc/mpd.conf"));

    // Конфиг не назван: голые флаги — не путь. Демон с путями по умолчанию умеет.
    CHECK(mpdprocess::confPathFromArgs({QStringLiteral("--verbose"),
                                       QStringLiteral("--no-daemon")}).isEmpty());
    CHECK(mpdprocess::confPathFromArgs({QStringLiteral("-c")}).isEmpty());
    CHECK(mpdprocess::confPathFromArgs({}).isEmpty());
}

// ── mpd.conf ────────────────────────────────────────────────────────────────

TEST_CASE("musicDirectoryFromConf: значение в кавычках и без")
{
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(
                 QStringLiteral("music_directory \"/mnt/music\"")),
             QStringLiteral("/mnt/music"));
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(
                 QStringLiteral("music_directory /mnt/music")),
             QStringLiteral("/mnt/music"));
    // Кавычки ради пробела — обычное дело на Windows.
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(
                 QStringLiteral("music_directory \"C:/Users/me/My Music\"")),
             QStringLiteral("C:/Users/me/My Music"));
    // Экранирование MPD: \" и \\ внутри значения.
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(
                 QStringLiteral("music_directory \"C:/a\\\"b/c\"")),
             QStringLiteral("C:/a\"b/c"));
    // Регистр ключа серверу безразличен.
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(
                 QStringLiteral("MUSIC_DIRECTORY \"/mnt/music\"")),
             QStringLiteral("/mnt/music"));
}

TEST_CASE("musicDirectoryFromConf: комментарии и блоки")
{
    // Закомментированный параметр не значение.
    CHECK(mpdprocess::musicDirectoryFromConf(
              QStringLiteral("# music_directory \"/old\"\nport \"6600\"")).isEmpty());

    // Хвостовой комментарий не часть пути.
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(
                 QStringLiteral("music_directory \"/mnt/music\"   # библиотека")),
             QStringLiteral("/mnt/music"));

    // Внутри audio_output своих параметров десяток: брать оттуда путь нельзя, иначе
    // первый же однострочный блок утащит вердикт на чужие настройки.
    const QString withBlocks = QStringLiteral(
        "db_file \"/var/lib/mpd/tag_cache\"\n"
        "audio_output {\n"
        "    type \"pipewire\"\n"
        "    name \"My PipeWire Output\"\n"
        "}\n"
        "audio_output { type \"httpd\" name \"radio\" music_directory \"/wrong\" }\n"
        "music_directory \"/mnt/music\"\n");
    CHECK_EQ(mpdprocess::musicDirectoryFromConf(withBlocks), QStringLiteral("/mnt/music"));

    // Если путь объявлен только внутри блока — на верхнем уровне его нет.
    CHECK(mpdprocess::musicDirectoryFromConf(QStringLiteral(
        "audio_output {\n    music_directory \"/wrong\"\n}\n")).isEmpty());

    CHECK(mpdprocess::musicDirectoryFromConf(QString()).isEmpty());
    CHECK(mpdprocess::musicDirectoryFromConf(QStringLiteral("\n\n# пусто\n")).isEmpty());
}

// ── Обход дерева процессов ───────────────────────────────────────────────────

TEST_CASE("discoverInProc: дерева нет — ничего и не ищем")
{
    const auto info = mpdprocess::discoverInProc(QStringLiteral("/nonexistent-proc-dir"));
    CHECK_FALSE(info.found);
    CHECK_FALSE(info.note.isEmpty());
}

TEST_CASE("discoverInProc: процесс найден, конфиг прочитан, путь существует")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString root = tmp.path();
    const QString proc = root + QStringLiteral("/proc");
    const QString music = root + QStringLiteral("/music");
    REQUIRE(QDir().mkpath(music));

    const QString conf = root + QStringLiteral("/etc/mpd.conf");
    write(conf, QStringLiteral("music_directory \"%1\"\n").arg(music).toUtf8());
    addProcess(proc, QStringLiteral("4242"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), QStringLiteral("--no-daemon"), conf});

    const auto info = mpdprocess::discoverInProc(proc);
    CHECK(info.found);
    CHECK_EQ(info.pid, qint64(4242));
    CHECK_EQ(info.confPath, QDir::cleanPath(conf));
    CHECK_EQ(info.musicDirectory, QDir::cleanPath(music));
}

TEST_CASE("discoverInProc: чужой процесс и процесс без конфига")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString proc = tmp.path() + QStringLiteral("/proc");

    // Имя из comm сравнивается целиком: «mpd2» и «mpd-vs» нашим не являются.
    addProcess(proc, QStringLiteral("100"), QStringLiteral("mpd-not"),
               {QStringLiteral("/usr/bin/mpd-not"), QStringLiteral("/etc/mpd.conf")});
    addProcess(proc, QStringLiteral("200"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), QStringLiteral("--stderr")});

    const auto info = mpdprocess::discoverInProc(proc);
    CHECK(info.found);                       // процесс mpd здесь есть…
    CHECK(info.musicDirectory.isEmpty());    // …но его конфиг не читался
    CHECK(info.note.contains(QStringLiteral("no config path")));
}

TEST_CASE("discoverInProc: конфиг не читается — кандидата нет")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString proc = tmp.path() + QStringLiteral("/proc");

    addProcess(proc, QStringLiteral("300"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), QStringLiteral("/etc/absent-mpd.conf")});

    const auto info = mpdprocess::discoverInProc(proc);
    CHECK(info.found);
    CHECK(info.confPath.isEmpty());
    CHECK(info.musicDirectory.isEmpty());
    CHECK(info.note.contains(QStringLiteral("cannot read")));
}

TEST_CASE("discoverInProc: путь из конфига здесь не существует")
{
    // Так выглядит chroot/контейнер: конфиг читается, а библиотека видна только
    // самому процессу. Окончательный вердикт всё равно за файлами (см. classify),
    // но заведомо мёртвый путь отсекаем здесь — round trip не нужен.
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString proc = tmp.path() + QStringLiteral("/proc");
    const QString conf = tmp.path() + QStringLiteral("/mpd.conf");
    write(conf, QByteArray("music_directory \"/srv/nowhere/music\"\n"));
    addProcess(proc, QStringLiteral("400"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), conf});

    const auto info = mpdprocess::discoverInProc(proc);
    CHECK(info.found);
    CHECK(info.musicDirectory.isEmpty());
    CHECK(info.note.contains(QStringLiteral("does not exist here")));
}

TEST_CASE("discoverInProc: относительный конфиг и относительный путь — от CWD процесса")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString root = tmp.path();
    const QString proc = root + QStringLiteral("/proc");
    const QString cwd = root + QStringLiteral("/work");
    const QString music = cwd + QStringLiteral("/music");
    REQUIRE(QDir().mkpath(music));
    write(cwd + QStringLiteral("/mpd.conf"), QByteArray("music_directory \"music\"\n"));
    if (!makeSymlink(cwd, proc + QStringLiteral("/500/cwd"))) {
        MESSAGE("symlink недоступен — кейс про относительные пути пропущен");
        return;
    }
    addProcess(proc, QStringLiteral("500"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), QStringLiteral("mpd.conf")});

    const auto info = mpdprocess::discoverInProc(proc);
    CHECK_EQ(info.confPath, QDir::cleanPath(cwd + QStringLiteral("/mpd.conf")));
    CHECK_EQ(info.musicDirectory, QDir::cleanPath(music));
}

TEST_CASE("discoverInProc: процесс в chroot — пути лежат под /proc/<pid>/root")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString root = tmp.path();
    const QString proc = root + QStringLiteral("/proc");
    const QString jail = root + QStringLiteral("/jail");
    const QString music = jail + QStringLiteral("/srv/music");
    REQUIRE(QDir().mkpath(music));
    // Имя заведомо чужое: настоящий /etc/mpd.conf на машине разработчика читался
    // бы вместо тюремного и дал бы вердикт по чужой библиотеке.
    const QString jailConf = QStringLiteral("/srv/mpd/absent.conf");
    write(jail + jailConf, QByteArray("music_directory \"/srv/music\"\n"));
    if (!makeSymlink(jail, proc + QStringLiteral("/600/root"))) {
        MESSAGE("symlink недоступен — кейс про chroot пропущен");
        return;
    }
    addProcess(proc, QStringLiteral("600"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), jailConf});

    // Для нас этого пути нет, а внутри процесса он ровно там — отсюда префикс
    // /proc/<pid>/root, который и даёт <jail>/srv/mpd/absent.conf.
    const auto info = mpdprocess::discoverInProc(proc);
    CHECK(info.found);
    CHECK(info.musicDirectory == QDir::cleanPath(music));
}

TEST_CASE("discoverInProc: несколько процессов — побеждает меньший pid")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString root = tmp.path();
    const QString proc = root + QStringLiteral("/proc");
    const QString musicA = root + QStringLiteral("/a");
    REQUIRE(QDir().mkpath(musicA));
    write(root + QStringLiteral("/a.conf"),
          QStringLiteral("music_directory \"%1\"\n").arg(musicA).toUtf8());
    addProcess(proc, QStringLiteral("900"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), root + QStringLiteral("/a.conf")});
    addProcess(proc, QStringLiteral("1000"), QStringLiteral("mpd"),
               {QStringLiteral("/usr/bin/mpd"), QStringLiteral("/etc/absent.conf")});

    // Порядок обхода не должен зависеть от файловой системы: иначе на двух
    // экземплярах MPD результат менялся бы от запуска к запуску.
    const auto info = mpdprocess::discoverInProc(proc);
    CHECK_EQ(info.pid, qint64(900));
    CHECK_EQ(info.musicDirectory, QDir::cleanPath(musicA));
}
