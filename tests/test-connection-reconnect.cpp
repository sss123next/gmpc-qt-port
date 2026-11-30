#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-connection-reconnect.cpp
 * @brief Переподключение живого сокета: неудача — не приговор, смена адреса — не лотерея.
 *
 *  Проверяются два факта, каждый из которых раньше был поломкой.
 *
 *  Первый: повтор планировался только после потери живого соединения, поэтому
 *  клиент, запущенный раньше MPD, оставался offline до нажатия «Connect».
 *
 *  Второй: параметры повтора хранило соединение, а намерение — все остальные, и
 *  отложенная попытка уезжала на адрес, от которого пользователь уже ушёл. Здесь
 *  за намерением следит `ConnectionTarget`, и кейсы ниже смотрят, куда нога
 *  реально приходит после смены профиля.
 *
 *  Сервер — игрушечный на unix-сокете (`fake-mpd.h`): момент, когда сервера ещё
 *  нет и когда он появился, здесь выбирает тест.
 */

#include <QCoreApplication>
#include <QTemporaryDir>

#include "connection-fixture.h"
#include "core/config.h"
#include "core/connection-target.h"
#include "core/connection.h"
#include "fake-mpd.h"

using ConnFixture::CleanEnv;
using ConnFixture::resetConfig;
using ConnFixture::profile;
using ConnFixture::waitFor;

// Свои настройки на процесс — см. комментарий в test-connection-target.cpp.
static QTemporaryDir *g_configHome = new QTemporaryDir();

struct PrivateConfigHome {
    PrivateConfigHome() { qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8()); }
} privateConfigHome;

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

namespace {

/// База повторов: ждать встроенную секунду на каждой попытке тесту незачем,
/// а заодно это проверка, что `Config::reconnectDelay()` до соединения доходит.
constexpr int kFastRetryMs = 100;

/// Сколько времени тест готов ждать подъёма сервера и пришедшего за ним повтора.
/// Запас с запасом: задержки повтора удваиваются, а машина сборки не обязана
/// поднимать сокет быстрее, чем на это способны мы.
constexpr int kWaitMs = 10000;

} // namespace

TEST_CASE("Клиент, запущенный раньше MPD, подключается сам")
{
    CleanEnv env;
    resetConfig();
    const QString sock = scratchSocketPath("late-server");
    Config::instance().setSocketPath(sock);

    Connection conn;
    conn.setReconnectBaseDelay(kFastRetryMs);
    ConnectionTarget target(&conn);

    // Тот же путь, что у MainWindow: автоподключение и `apply()`. Сервера ещё нет.
    REQUIRE(target.autoConnect());
    CHECK_FALSE(target.apply());
    CHECK_FALSE(conn.isConnected());
    // Раньше здесь было молчание до нажатия «Connect»: повтор ставился только
    // после потери живого соединения, а живой сокет ни разу не открывался.
    CHECK(conn.reconnectPending());

    FakeMpd server(sock);
    REQUIRE_MESSAGE(server.start(), "не удалось поднять игрушечный MPD");
    CHECK_MESSAGE(waitFor([&conn] { return conn.isConnected(); }, kWaitMs),
                  "сервер поднялся, а клиент за ним не пришёл");
    CHECK_FALSE(conn.reconnectPending());
    CHECK_EQ(conn.endpoint().host, sock);
    CHECK_EQ(server.connections(), 1);
}

TEST_CASE("Отключение снимает и ожидающую попытку")
{
    CleanEnv env;
    resetConfig();
    const QString sock = scratchSocketPath("never-server");

    Connection conn;
    conn.setReconnectBaseDelay(kFastRetryMs);
    CHECK_FALSE(conn.connectToServer(sock, 0, QString(), 500));
    REQUIRE(conn.reconnectPending());

    // «Disconnect» обязано означать «не подключайся», иначе через секунду
    // всплывёт соединение, которого пользователь только что лишился.
    conn.disconnect();
    CHECK_FALSE(conn.reconnectPending());
    CHECK_FALSE(conn.isConnected());
}

TEST_CASE("Смена профиля уводит за собой и отложенную попытку")
{
    CleanEnv env;
    resetConfig();
    const QString live = scratchSocketPath("moved-to");
    const QString dead = scratchSocketPath("moved-away");

    FakeMpd server(live);
    REQUIRE_MESSAGE(server.start(), "не удалось поднять игрушечный MPD");

    resetConfig();
    Config::instance().setProfiles({profile("Live", QString(), 0, live),
                                    profile("Dead", QString(), 0, dead)});

    Connection conn;
    conn.setReconnectBaseDelay(kFastRetryMs);
    ConnectionTarget target(&conn);

    REQUIRE(target.selectProfile("Live"));
    REQUIRE_MESSAGE(conn.isConnected(), "профиль с живым сокетом не подключился");
    CHECK_EQ(conn.endpoint().host, live);

    // Уход на адрес мёртвого сервера: попытка остаётся в очереди, но ведёт она
    // теперь туда, куда указал пользователь.
    CHECK(target.selectProfile("Dead"));
    CHECK_FALSE(conn.isConnected());
    CHECK(conn.reconnectPending());
    CHECK_EQ(conn.host(), dead);

    FakeMpd rescue(dead);
    REQUIRE_MESSAGE(rescue.start(), "не удалось поднять второй игрушечный MPD");
    CHECK_MESSAGE(waitFor([&conn] { return conn.isConnected(); }, kWaitMs),
                  "повтор не пришёл на новый адрес");
    CHECK_EQ(conn.endpoint().host, dead);
    CHECK_EQ(rescue.connections(), 1);
    // Живой сервер, откуда ушли, никто не переспрашивал.
    CHECK_EQ(server.connections(), 1);
}

TEST_CASE("Ok в Preferences с новым адресом переподключает сам")
{
    CleanEnv env;
    resetConfig();
    const QString first = scratchSocketPath("prefs-first");
    const QString second = scratchSocketPath("prefs-second");

    FakeMpd a(first);
    FakeMpd b(second);
    REQUIRE_MESSAGE(a.start(), "не удалось поднять первый игрушечный MPD");
    REQUIRE_MESSAGE(b.start(), "не удалось поднять второй игрушечный MPD");

    resetConfig();
    Config::instance().setProfiles({profile("Live", QString(), 0, first)});
    Config::instance().setActiveProfile("Live");

    Connection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());
    REQUIRE_MESSAGE(conn.isConnected(), "первый сокет не открылся");

    // Ok без правки адреса — соединение не трогаем: рвать играющий стрим из-за
    // правки языка или задержки не за что.
    CHECK_FALSE(target.reconnectIfChanged());
    CHECK_EQ(a.connections(), 1);

    // То, что делает Ok в Preferences: тот же профиль, другой адрес.
    ConnectionProfile edited = Config::instance().profiles()[0];
    edited.socketPath = second;
    Config::instance().setProfiles({edited});

    CHECK(target.reconnectIfChanged());
    CHECK(conn.isConnected());
    CHECK_EQ(conn.endpoint().host, second);
    CHECK_EQ(b.connections(), 1);
    CHECK_EQ(a.connections(), 1);   // прежний адрес не перезапрашивался

    // Второй Ok ничего не менял — и второго переподключения быть не должно.
    CHECK_FALSE(target.reconnectIfChanged());
    CHECK_EQ(b.connections(), 1);
}
