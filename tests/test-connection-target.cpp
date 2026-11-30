#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-connection-target.cpp
 * @brief Единый владелец адреса MPD: чей адрес, куда подключаться, надо ли переподключаться.
 *
 * Адрес жил в четырёх местах одновременно — ручные настройки, активный профиль,
 * рабочая копия Preferences и параметры последнего `connectToServer()`, — и каждый
 * читатель выбирал своё. Отсюда ровно те поломки, которые кейсы ниже и ловят:
 * выбранный профиль исчезал после рестарта (автоподключение о нём не знало),
 * «Connect» возвращал к адресу из настроек посреди играющего профиля, а правка
 * адреса в Preferences не меняла ничего до следующего перезапуска.
 */

#include <QCoreApplication>
#include <QStringList>
#include <QTemporaryDir>

#include "connection-fixture.h"
#include "core/config.h"
#include "core/connection-target.h"
#include "core/connection.h"

using ConnFixture::CleanEnv;
using ConnFixture::resetConfig;
using ConnFixture::profile;

// Свои настройки на процесс: `profiles/active` — общее состояние, и параллельные
// сьюты, и соседние кейсы этого файла дрались бы за него.
static QTemporaryDir *g_configHome = new QTemporaryDir();

struct PrivateConfigHome {
    PrivateConfigHome() { qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8()); }
} privateConfigHome;

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

namespace {

/// Соединение-писатель: записывает порядок вызовов, сам сокета не поднимает.
class RecordingConnection : public Connection {
public:
    using Connection::Connection;

    bool connectToServer(const QString &host = QString(), int port = 0,
                         const QString &password = QString(),
                         int timeoutMs = 0) override
    {
        calls.append(QStringLiteral("connect:%1:%2").arg(host).arg(port));
        lastHost = host;
        lastPort = port;
        lastPassword = password;
        lastTimeout = timeoutMs;
        return true;
    }

    void disconnect() override { calls.append(QStringLiteral("disconnect")); }

    QStringList calls;
    QString lastHost, lastPassword;
    int lastPort = -1;
    int lastTimeout = -1;
};

} // namespace

// ── Резолвинг: кто владеет адресом ──────────────────────────────────────────

TEST_CASE("Без профиля адрес дают ручные настройки")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setHost("192.168.0.9");
    Config::instance().setPort(6611);
    Config::instance().setPassword("manual-pass");

    const ConnectionTarget target;
    CHECK(target.activeProfile().isEmpty());
    CHECK_EQ(target.resolve().host(), "192.168.0.9");
    CHECK_EQ(target.resolve().port(), 6611);
    CHECK_EQ(target.resolve().password(), "manual-pass");
    CHECK_EQ(target.describe(), "192.168.0.9:6611");
}

TEST_CASE("Активный профиль авторитетен, окружение даёт только таймаут")
{
    CleanEnv env;
    env.host("env.example");
    env.port("1234");
    env.password("env-pass");
    env.timeout("9");        // MPD_TIMEOUT в секундах; «ms» — только с суффиксом
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().setProfiles({profile("Work", "172.16.0.5", 6680)});
    Config::instance().setActiveProfile("Work");

    const ConnectionTarget target;
    CHECK_EQ(target.activeProfile(), "Work");
    // host/port/password профиля — явная цель: MPD_HOST их не перекрывает.
    CHECK_EQ(target.resolve().host(), "172.16.0.5");
    CHECK_EQ(target.resolve().port(), 6680);
    CHECK(target.resolve().password().isEmpty());
    // Таймаут в профиле не живёт — единственная подсказка извне.
    CHECK_EQ(target.resolve().timeoutMs(), 9000);
}

TEST_CASE("Настройка таймаута важнее MPD_TIMEOUT")
{
    CleanEnv env;
    env.timeout("9");
    resetConfig();
    Config::instance().setConnectionTimeout(4000);

    const ConnectionTarget target;
    CHECK_EQ(target.resolve().timeoutMs(), 4000);
}

TEST_CASE("Молчание ручных настроек дописывает окружение")
{
    CleanEnv env;
    env.host("env.example:1234");
    resetConfig();
    Config::instance().setHost(QString());
    Config::instance().setPort(0);

    const ConnectionTarget target;
    CHECK_EQ(target.resolve().host(), "env.example");
    CHECK_EQ(target.resolve().port(), 1234);
    CHECK(target.resolve().fromEnvironment());
}

TEST_CASE("Профиль с сокетом перекрывает свой же host:port")
{
    CleanEnv env;
    resetConfig();
    ConnectionProfile work = profile("Work", "ignored.example", 6611,
                                     "/var/run/mpd.sock");
    Config::instance().setProfiles({work});
    Config::instance().setActiveProfile("Work");

    const ConnectionTarget target;
    CHECK(target.resolve().isUnixSocket());
    CHECK_EQ(target.resolve().host(), "/var/run/mpd.sock");
    CHECK_EQ(target.resolve().port(), 0);
    CHECK_EQ(target.describe(), "/var/run/mpd.sock");
}

TEST_CASE("Осиротевшая ссылка profiles/active — это ручной режим")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().setProfiles({profile("Work", "172.16.0.5", 6680)});
    // Профиль удалили или переименовали, а ссылка осталась: подключаться в
    // никуда честнее, чем молчать, — но адрес надо брать из ручных настроек.
    Config::instance().setActiveProfile("Ghost");

    const ConnectionTarget target;
    CHECK(target.activeProfile().isEmpty());
    CHECK_FALSE(target.hasProfile("Ghost"));
    CHECK_EQ(target.profileNames(), QStringList({QStringLiteral("Work")}));
    CHECK_EQ(target.resolve().host(), "manual.example");
}

// ── Владелец «окружение» ────────────────────────────────────────────────────

TEST_CASE("Владелец «окружение» не оставляет сохранённому адресу права голоса")
{
    CleanEnv env;
    env.host("env.example:1234");
    env.password("env-pass");
    resetConfig();
    Config::instance().setHost("manual.example");
    // Сокет — самая упрямая из сохранённых записей: он перекрывает и host, и
    // MPD_HOST в ручном режиме. Под владельцем «окружение» его быть не должно.
    Config::instance().setSocketPath("/var/run/mpd.sock");
    Config::instance().setActiveProfile(ConnectionTarget::environmentOwnerName());

    const ConnectionTarget target;
    CHECK_EQ(target.activeProfile(), ConnectionTarget::environmentOwnerName());
    CHECK_FALSE(target.activeProfile().isEmpty());
    CHECK_EQ(target.resolve().host(), "env.example");
    CHECK_EQ(target.resolve().port(), 1234);
    CHECK_EQ(target.resolve().password(), "env-pass");
    CHECK(target.resolve().fromEnvironment());
    CHECK_EQ(target.describe(), "env.example:1234");
}

TEST_CASE("Таймаут под владельцем «окружение» остаётся нашим")
{
    CleanEnv env;
    env.host("env.example");
    env.timeout("9");
    resetConfig();
    Config::instance().setActiveProfile(ConnectionTarget::environmentOwnerName());

    const ConnectionTarget target;
    // MPD_TIMEOUT — подсказка, а не адрес: явная настройка важнее неё, как и везде.
    CHECK_EQ(target.resolve().timeoutMs(), 9000);
    Config::instance().setConnectionTimeout(4000);
    CHECK_EQ(target.resolve().timeoutMs(), 4000);
}

TEST_CASE("MPD_* выбирают владельца сами, пока никто не выбирал")
{
    CleanEnv env;
    env.host("env.example");
    env.port("1234");
    resetConfig();
    Config::instance().setHost("manual.example");
    // Состояние «выбора не было совсем»: resetConfig пишет ключ пустой строкой,
    // то есть выбирает ручные настройки осознанно. Его надо именно снять.
    Config::instance().clearActiveProfile();
    REQUIRE_FALSE(Config::instance().hasActiveProfile());

    const ConnectionTarget target;
    CHECK_EQ(target.activeProfile(), ConnectionTarget::environmentOwnerName());
    CHECK_EQ(target.resolve().host(), "env.example");
    CHECK_EQ(target.resolve().port(), 1234);
}

TEST_CASE("Сделанный выбор окружение не перебивает")
{
    CleanEnv env;
    env.host("env.example");
    resetConfig();
    Config::instance().setHost("manual.example");
    // Ключ записан пустым — это «ручные настройки», выбор человека: Ok в
    // настройках пишет именно так. Автопреимущество окружения тут уже не при чём.
    REQUIRE(Config::instance().hasActiveProfile());

    const ConnectionTarget target;
    CHECK(target.activeProfile().isEmpty());
    CHECK_EQ(target.resolve().host(), "manual.example");
}

TEST_CASE("Один MPD_TIMEOUT адресом не считается")
{
    CleanEnv env;
    env.timeout("9");
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().clearActiveProfile();

    // Переменная молчит про то, *куда* подключаться, — значит и владельцем быть
    // не может: иначе таймаут из shell-профиля уводил бы адрес в никуда.
    CHECK_FALSE(ConnectionTarget::environmentDefinesAddress());
    const ConnectionTarget target;
    CHECK(target.activeProfile().isEmpty());
    CHECK_EQ(target.resolve().host(), "manual.example");
    CHECK_EQ(target.resolve().timeoutMs(), 9000);

    env.port("1234");
    CHECK(ConnectionTarget::environmentDefinesAddress());
}

TEST_CASE("describeEnvironment подписывает то, что обещают MPD_*")
{
    CleanEnv env;
    CHECK_EQ(ConnectionTarget::describeEnvironment(), "localhost:6600");

    env.host("env.example");
    CHECK_EQ(ConnectionTarget::describeEnvironment(), "env.example:6600");
    env.port("1234");
    CHECK_EQ(ConnectionTarget::describeEnvironment(), "env.example:1234");
    env.host("env.example:1235");   // порт внутри MPD_HOST
    CHECK_EQ(ConnectionTarget::describeEnvironment(), "env.example:1235");

    env.host("/run/mpd/socket");
    CHECK_EQ(ConnectionTarget::describeEnvironment(), "/run/mpd/socket");
    env.host("@/mpd-abstract");
    env.port("1234");   // порт сокету не пара — в подписи его быть не должно
    CHECK_EQ(ConnectionTarget::describeEnvironment(), "@/mpd-abstract");
}

// ── Подписи адреса ──────────────────────────────────────────────────────────

TEST_CASE("Пустой адрес подписывается дефолтом библиотеки")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setHost(QString());
    Config::instance().setPort(0);

    const ConnectionTarget target;
    CHECK_EQ(target.describe(), "localhost:6600");
}

TEST_CASE("describeEndpoint: хост без порта, сокет, абстрактный сокет")
{
    MpdEndpoint e;
    CHECK_EQ(ConnectionTarget::describeEndpoint(e), "localhost:6600");

    e.host = "mpd.example";
    CHECK_EQ(ConnectionTarget::describeEndpoint(e), "mpd.example:6600");
    e.port = 6611;
    CHECK_EQ(ConnectionTarget::describeEndpoint(e), "mpd.example:6611");

    e.host = "/run/mpd/socket";
    CHECK_EQ(ConnectionTarget::describeEndpoint(e), "/run/mpd/socket");
    e.host = "@/mpd-abstract";   // абстрактный сокет: ведущий '@', не путь
    CHECK_EQ(ConnectionTarget::describeEndpoint(e), "@/mpd-abstract");
}

TEST_CASE("describeProfile подписывает адрес профиля, а не текущий выбор")
{
    ConnectionProfile p;
    CHECK_EQ(ConnectionTarget::describeProfile(p), "localhost:6600");

    p.name = "Work";
    p.host = "172.16.0.5";
    p.port = 6680;
    CHECK_EQ(ConnectionTarget::describeProfile(p), "172.16.0.5:6680");
    p.socketPath = "/var/run/mpd.sock";
    CHECK_EQ(ConnectionTarget::describeProfile(p), "/var/run/mpd.sock");
}

// ── Выбор владельца ─────────────────────────────────────────────────────────

TEST_CASE("Неизвестный профиль не выбирается и ничего не трогает")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setProfiles({profile("Work", "172.16.0.5", 6680)});

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    CHECK_FALSE(target.selectProfile("Ghost"));
    CHECK(Config::instance().activeProfile().isEmpty());
    CHECK(conn.calls.isEmpty());
}

TEST_CASE("Клик по уже выбранному профилю не рвёт живое соединение")
{
    CleanEnv env;
    resetConfig();
    // Адрес профиля совпадает с ручным: выбор обязан смениться, а соединение — нет.
    Config::instance().setProfiles({profile("Work", "10.0.0.1", 6600)});

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());
    REQUIRE_EQ(conn.calls.size(), 2);   // disconnect + connect стартовая пара

    CHECK_FALSE(target.selectProfile("Work"));
    CHECK_EQ(conn.calls.size(), 2);     // переподключения не было
    CHECK_EQ(Config::instance().activeProfile(), "Work");
    CHECK_EQ(target.activeProfile(), "Work");
}

TEST_CASE("Смена профиля подключает его адрес, погасив прежнюю попытку")
{
    CleanEnv env;
    resetConfig();
    ConnectionProfile work = profile("Work", "172.16.0.5", 6680);
    work.password = "work-pass";
    Config::instance().setProfiles({work});

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    CHECK(target.selectProfile("Work"));

    // Порядок здесь и есть проверяемое: отложенная попытка относится к прошлому
    // адресу и пережила бы новое подключение, если бы не была снята заранее.
    REQUIRE_EQ(conn.calls.size(), 2);
    CHECK_EQ(conn.calls[0], "disconnect");
    CHECK_EQ(conn.calls[1], "connect:172.16.0.5:6680");
    CHECK_EQ(conn.lastPassword, "work-pass");
    CHECK_EQ(Config::instance().activeProfile(), "Work");
}

TEST_CASE("Пустое имя возвращает адрес ручным настройкам")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setProfiles({profile("Work", "172.16.0.5", 6680)});
    Config::instance().setActiveProfile("Work");

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());
    REQUIRE_EQ(conn.lastHost, "172.16.0.5");

    CHECK(target.selectProfile(QString()));
    CHECK(Config::instance().activeProfile().isEmpty());
    CHECK_EQ(conn.lastHost, "10.0.0.1");   // из resetConfig
}

TEST_CASE("Автоподключение: у профиля собственный флаг")
{
    CleanEnv env;
    resetConfig();
    ConnectionProfile off = profile("Quiet", "172.16.0.5", 6680);
    off.autoConnect = false;
    Config::instance().setProfiles({off});

    ConnectionTarget target;
    CHECK(Config::instance().autoConnect());   // общее включено
    CHECK(target.autoConnect());               // и правда подключимся

    Config::instance().setActiveProfile("Quiet");
    CHECK_FALSE(target.autoConnect());         // профиль молчит — молчим

    Config::instance().setAutoConnect(false);
    Config::instance().setActiveProfile(QString());
    CHECK_FALSE(target.autoConnect());
}

TEST_CASE("Пункт «окружение» выбирается и переподключает как профиль")
{
    CleanEnv env;
    env.host("env.example");
    env.port("1234");
    resetConfig();

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());
    REQUIRE_EQ(conn.calls, (QStringList{QStringLiteral("disconnect"),
                                        QStringLiteral("connect:10.0.0.1:6600")}));

    CHECK(target.selectProfile(ConnectionTarget::environmentOwnerName()));
    REQUIRE_EQ(conn.calls.size(), 4);
    CHECK_EQ(conn.calls[2], "disconnect");
    CHECK_EQ(conn.calls[3], "connect:env.example:1234");
    CHECK_EQ(Config::instance().activeProfile(),
             ConnectionTarget::environmentOwnerName());

    // Повторный клик по тому же владельцу адрес не меняет: рвать играющий стрим
    // не за что — правило то же, что для профиля.
    const int before = conn.calls.size();
    CHECK_FALSE(target.selectProfile(ConnectionTarget::environmentOwnerName()));
    CHECK_EQ(conn.calls.size(), before);

    // И обратно: окружение — владелец, поэтому сохранённый адрес не должен
    // просочиться в подключение.
    CHECK(target.selectProfile(QString()));
    CHECK_EQ(conn.lastHost, "10.0.0.1");
}

TEST_CASE("Резервное имя владельца нельзя подключиться как профиль")
{
    CleanEnv env;
    env.host("env.example");
    resetConfig();

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    // Самого профиля с таким именем нет — и всё равно выбор действителен: это
    // владелец адреса, а не запись списка.
    CHECK_FALSE(target.hasProfile(ConnectionTarget::environmentOwnerName()));
    CHECK(target.selectProfile(ConnectionTarget::environmentOwnerName()));
    CHECK_EQ(conn.lastHost, "env.example");

    // А имя, которое не зарезервировано и не найдено в списке, по-прежнему мусор.
    CHECK_FALSE(target.selectProfile(QStringLiteral("$environment2")));
}

TEST_CASE("Профиль, названный резервным именем, адресом не владеет")
{
    CleanEnv env;
    env.host("env.example");
    resetConfig();
    // Ручная правка INI может подсунуть запись с зарезервированным именем. Одно
    // значение ключа не имеет права значить два адреса: выигрывает окружение.
    Config::instance().setProfiles({profile(ConnectionTarget::environmentOwnerName(),
                                            "172.16.0.5", 6680)});
    Config::instance().setActiveProfile(ConnectionTarget::environmentOwnerName());

    const ConnectionTarget target;
    CHECK_EQ(target.resolve().host(), "env.example");
    // И флаг автоподключения общий: чужой флаг у «окружения» спрашивать не у чего.
    CHECK(target.autoConnect());
    Config::instance().setAutoConnect(false);
    CHECK_FALSE(target.autoConnect());
}

TEST_CASE("У владельца «окружение» автоподключение общее")
{
    CleanEnv env;
    env.host("env.example");
    resetConfig();
    ConnectionProfile off = profile("Quiet", "172.16.0.5", 6680);
    off.autoConnect = false;
    Config::instance().setProfiles({off});
    Config::instance().setActiveProfile(ConnectionTarget::environmentOwnerName());

    // Переменные окружения про запуск приложения ничего не говорят, поэтому
    // действует общий флаг — а не флаг какого-то непрофильного профиля.
    ConnectionTarget target;
    CHECK(target.autoConnect());
    Config::instance().setAutoConnect(false);
    CHECK_FALSE(target.autoConnect());
}

// ── Переподключение по смене настроек ───────────────────────────────────────

TEST_CASE("Ok в Preferences без смены адреса игру не прерывает")
{
    CleanEnv env;
    resetConfig();

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());
    const int before = conn.calls.size();

    // Правка задержки переподключения к адресу не относится.
    Config::instance().setReconnectDelay(5000);
    CHECK_FALSE(target.reconnectIfChanged());
    CHECK_EQ(conn.calls.size(), before);
}

TEST_CASE("Смена адреса в настройках переподключает сама")
{
    CleanEnv env;
    resetConfig();

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());
    REQUIRE_EQ(conn.lastHost, "10.0.0.1");

    Config::instance().setHost("10.0.0.2");
    Config::instance().setPort(6699);
    CHECK(target.reconnectIfChanged());
    CHECK_EQ(conn.lastHost, "10.0.0.2");
    CHECK_EQ(conn.lastPort, 6699);

    // Второй Ok ничего не менял — и второго переподключения быть не должно.
    const int before = conn.calls.size();
    CHECK_FALSE(target.reconnectIfChanged());
    CHECK_EQ(conn.calls.size(), before);
}

TEST_CASE("Таймаут — часть адреса: его правка тоже переподключает")
{
    CleanEnv env;
    resetConfig();

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    REQUIRE(target.apply());

    // Таймаут ставится при открытии сокета, живое соединение его не принимает.
    Config::instance().setConnectionTimeout(15000);
    CHECK(target.reconnectIfChanged());
    CHECK_EQ(conn.lastTimeout, 15000);
}

TEST_CASE("Без попытки подключения переподключаться не к чему")
{
    CleanEnv env;
    resetConfig();

    RecordingConnection conn;
    ConnectionTarget target(&conn);
    CHECK_FALSE(target.attempted());
    Config::instance().setHost("10.0.0.9");
    CHECK_FALSE(target.reconnectIfChanged());
    CHECK(conn.calls.isEmpty());
}

TEST_CASE("Резолвер живёт и без соединения")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setProfiles({profile("Work", "172.16.0.5", 6680)});
    Config::instance().setActiveProfile("Work");

    ConnectionTarget target;
    CHECK_FALSE(target.apply());        // применять не к чему, но намерение записано
    CHECK(target.attempted());
    CHECK_EQ(target.endpoint().host, "172.16.0.5");
}
