#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-status-bar.cpp
 * @brief Строка состояния: чем файл из очереди отличается от потока.
 *
 * Позиция в очереди («3 / 12») касается файлов: станция стоит на своей позиции,
 * пока играет, и очередь вокруг неё не расходуется. Разрядность — тот же
 * раздел: в «audio» MPD отдаёт формат собственного декодированного выхода, а не
 * свойство станции, поэтому потоку она не показывается.
 */

#include <QApplication>
#include <QLabel>

#include "gui/statusbar.h"

namespace {

/// Играющий трэк с полными тегами формата.
Connection::Status playing(int pos, int len)
{
    Connection::Status s;
    s.state      = MPD_STATE_PLAY;
    s.songPos    = pos;
    s.queueLength = len;
    s.sampleRate = 44100;
    s.bits       = 24;
    s.bitRate    = 128;
    return s;
}

/// Метка по её имени: порядок детей в строке состояния меняется (метка локальности
/// встала между соединением и статусом), имена — дешевле, чем держаться за порядок.
QLabel *label(const StatusBar &bar, const char *name)
{
    return bar.findChild<QLabel *>(QString::fromLatin1(name));
}

/// Метка с текстом статуса.
QString infoText(const StatusBar &bar)
{
    QLabel *info = label(bar, "info");
    return info != nullptr ? info->text() : QString();
}

} // namespace

TEST_CASE("StatusBar: файлу показывается позиция в очереди")
{
    StatusBar bar;
    bar.setStream(false);
    bar.setFormat(QStringLiteral("FLAC"));
    bar.updateStatus(playing(2, 12));

    const QString text = infoText(bar);
    CHECK(text.contains(QStringLiteral("3 / 12")));
    CHECK(text.contains(QStringLiteral("Playing")));
    CHECK(text.contains(QStringLiteral("44.1kHz")));
    CHECK(text.contains(QStringLiteral("24bit")));
    CHECK(text.contains(QStringLiteral("128kbps")));
}

TEST_CASE("StatusBar: потоку — ни позиции, ни разрядности")
{
    StatusBar bar;
    bar.setStream(true);
    bar.setFormat(QStringLiteral("MP3"));
    bar.updateStatus(playing(2, 12));

    const QString text = infoText(bar);
    CHECK(text.contains(QStringLiteral("Streaming")));
    CHECK(text.contains(QStringLiteral("MP3")));
    CHECK(text.contains(QStringLiteral("44.1kHz")));
    CHECK_FALSE(text.contains(QStringLiteral("24bit")));
    CHECK_FALSE(text.contains(QLatin1Char('/')));
}

TEST_CASE("StatusBar: счётчик возвращается после потока")
{
    StatusBar bar;
    const Connection::Status s = playing(2, 12);

    bar.setStream(true);
    bar.setFormat(QStringLiteral("MP3"));
    bar.updateStatus(s);
    CHECK_FALSE(infoText(bar).contains(QStringLiteral("3 / 12")));

    bar.setStream(false);
    bar.setFormat(QStringLiteral("FLAC"));
    bar.updateStatus(s);
    CHECK(infoText(bar).contains(QStringLiteral("3 / 12")));
}

TEST_CASE("StatusBar: счётчика нет при остановке и пустой очереди")
{
    StatusBar bar;
    bar.setStream(false);

    Connection::Status stopped = playing(-1, 12);
    stopped.state = MPD_STATE_STOP;
    bar.updateStatus(stopped);
    CHECK(infoText(bar).contains(QStringLiteral("Stopped")));
    CHECK_FALSE(infoText(bar).contains(QLatin1Char('/')));

    bar.updateStatus(playing(0, 0));
    CHECK_FALSE(infoText(bar).contains(QLatin1Char('/')));
}

TEST_CASE("StatusBar: временное сообщение не перебивается статусом")
{
    StatusBar bar;
    bar.showMessage(QStringLiteral("hello"), 5000);
    bar.updateStatus(playing(2, 12));
    CHECK(infoText(bar) == QStringLiteral("hello"));
}

TEST_CASE("StatusBar: локальный и удалённый плеер показаны у соединения")
{
    StatusBar bar;
    bar.showConnected();
    QLabel *locality = label(bar, "locality");
    REQUIRE(locality != nullptr);

    PlayerLocality::State local;
    local.verdict = PlayerLocality::Verdict::Local;
    local.musicDir = QStringLiteral("/music");
    local.sampled = 3;
    local.matched = 3;
    local.affinity = HostAffinity::SameHost;
    bar.setPlayerLocality(local);
    CHECK(locality->text().contains(QStringLiteral("Local player")));
    // Доказательство — в подсказке: без прочитанных файлов «Local» неотличим от
    // «просто каталог с таким же именем». Адрес машины там же — вердиктов несколько.
    CHECK(locality->toolTip().contains(QStringLiteral("/music")));
    CHECK(locality->toolTip().contains(QStringLiteral("3 of 3")));
    CHECK(locality->toolTip().contains(QStringLiteral("same host")));

    PlayerLocality::State remote;
    remote.verdict = PlayerLocality::Verdict::Remote;
    remote.reason = PlayerLocality::Reason::MusicDirectoryUnreadable;
    remote.musicDir = QStringLiteral("/music");
    bar.setPlayerLocality(remote);
    CHECK(locality->text().contains(QStringLiteral("Remote player")));
    CHECK(locality->toolTip().contains(QStringLiteral("/music")));
}

TEST_CASE("StatusBar: «не знаю» названо и не похоже на «далеко»")
{
    // Случай с Windows: над TCP сервер `config` не отдаёт, каталога нет. Прежняя
    // строка показывала при этом «Remote player» — ложной уверенностью дешевле
    // платить не умеет: пользователь видел в ней приговор, а не подсказку.
    StatusBar bar;
    bar.showConnected();
    QLabel *locality = label(bar, "locality");
    REQUIRE(locality != nullptr);

    PlayerLocality::State unknown;   // verdict по умолчанию — Unknown
    unknown.reason = PlayerLocality::Reason::MusicDirectoryUnknown;
    bar.setPlayerLocality(unknown);
    CHECK_FALSE(locality->isHidden());
    CHECK(locality->text().contains(QStringLiteral("unknown")));
    CHECK_FALSE(locality->text().contains(QStringLiteral("Remote")));
    // И что с этим делать: каталог можно назвать самому.
    CHECK(locality->toolTip().contains(QStringLiteral("Preferences")));

    // Unknown без причины — проба ещё идёт либо её отменили: метка молчит.
    bar.setPlayerLocality(PlayerLocality::State{});
    CHECK(locality->isHidden());

    // Показанную метку снимает и рассоединение: вердикт относился к прежнему серверу.
    PlayerLocality::State local;
    local.verdict = PlayerLocality::Verdict::Local;
    local.musicDir = QStringLiteral("/music");
    bar.setPlayerLocality(local);
    CHECK_FALSE(locality->isHidden());
    bar.showDisconnected();
    CHECK(locality->isHidden());
}

TEST_CASE("StatusBar: каталог не читается, а сервер не чужой — это вопрос, не «далеко»")
{
    // Тот же ложный «Remote player» на Windows, только с другой стороны: каталог
    // в настройке остался от прежнего сервера и здесь не читается, а MPD сидит на
    // этой же машине. О адресе такой вердикт ничего не знал — знал он только про
    // прочтение диска.
    StatusBar bar;
    bar.showConnected();
    QLabel *locality = label(bar, "locality");
    REQUIRE(locality != nullptr);

    PlayerLocality::State stale;
    stale.verdict = PlayerLocality::Verdict::Unknown;
    stale.reason = PlayerLocality::Reason::MusicDirectoryUnreadable;
    stale.musicDir = QStringLiteral("/mnt/old-server/music");
    stale.affinity = HostAffinity::SameHost;
    bar.setPlayerLocality(stale);

    CHECK_FALSE(locality->isHidden());
    CHECK(locality->text().contains(QStringLiteral("unknown")));
    CHECK_FALSE(locality->text().contains(QStringLiteral("Remote")));
    CHECK(locality->toolTip().contains(QStringLiteral("/mnt/old-server/music")));
    CHECK(locality->toolTip().contains(QStringLiteral("Preferences")));
    CHECK(locality->toolTip().contains(QStringLiteral("same host")));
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
