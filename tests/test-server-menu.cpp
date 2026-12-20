#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>
#include "trompeloeil-doctest.hpp"

/**
 * @file test-server-menu.cpp
 * @brief Пункты «Server» — одни и те же в строке меню и в трее.
 *
 * ServerMenu вынесен из MainWindow, чтобы список и его активность жили в одном
 * месте, а не в двух копиях, разъезжающихся при первой же правке. Поэтому здесь
 * всегда ДВА разных QMenu и ОДНО соединение: сигнал Connection обязан включить
 * пункты в обоих сразу — включение по состоянию чужого меню выглядело бы зелёным
 * ровно до того момента, как пункты поедут вразнобой.
 *
 * Здесь же и подменю владельцев адреса: оно переехало из меню «File» к «Connect»,
 * который его исполняет, и по той же цене попадает в трей. Значит проверяется оно
 * этими же двумя меню — один список на оба места и перечитывание настроек на
 * открытии, иначе треевский список устарел бы сразу после Ok в настройках.
 */

#include <QAction>
#include <QApplication>
#include <QMenu>
#include <QPair>
#include <QSignalSpy>
#include <QStringList>
#include <QTemporaryDir>

#include "connection-fixture.h"
#include "core/config.h"
#include "core/connection-target.h"
#include "core/mpd-commands.h"
#include "gui/server-menu.h"

using ConnFixture::CleanEnv;
using ConnFixture::profile;
using ConnFixture::resetConfig;

struct OffscreenQpa {
    OffscreenQpa() { qputenv("QT_QPA_PLATFORM", "offscreen"); }
} offscreenQpa;

// Свои настройки на процесс: подменю владельцев читает `profiles/N` и
// `profiles/active`, а это состояние общее на машину — профили разработчика
// въелись бы в ожидания ровно так же, как в test-connection-target.
static QTemporaryDir *g_configHome = new QTemporaryDir();

struct PrivateConfigHome {
    PrivateConfigHome() { qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8()); }
} privateConfigHome;

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QApplication app(argc, &argv);

// ── Подменённое соединение ───────────────────────────────────────────────────
// Команды идут через настоящий MpdCommands: без handle'а libmpdclient он коротко
// замыкается на -1, и это ровно та ветка, которую обязан озвучить пункт меню.

class FakeConnection : public Connection {
public:
    MAKE_CONST_MOCK0(isConnected, bool());
    MAKE_MOCK0(disconnect, void());
};

/// Сервер с готовым списком выходов: ответы из таблицы, команды записываются.
/** `outputs()` на настоящем транспорте читает libmpdclient, а состав выходов и их
 *  состояние меняются и без нас (рестарт сервера, другой клиент).  Проверить, что
 *  меню перечитывает список, а не заучивает его, можно только на подменённом
 *  транспорте — отсюда этот, а не `REQUIRE_CALL` на каждый чих. */
class FakeServer : public MpdCommands {
public:
    explicit FakeServer(Connection *conn) : MpdCommands(conn) {}

    QVector<MpdOutput> outputs() const override { return devices; }

    void requestOutputs() override
    {
        cachedOutputs_ = devices;
        emit outputsReady();
    }

    void setOutputEnabled(int id, bool on) override
    {
        calls.append(qMakePair(id, on));
        // Как настоящий сервер: состояние выставлено — следующее чтение отдаст его.
        for (MpdOutput &dev : devices)
            if (dev.id == id)
                dev.enabled = on;
    }

    QVector<MpdOutput> devices;
    QList<QPair<int, bool>> calls;   ///< (id, включить?) по порядку
};

// ── helpers ─────────────────────────────────────────────────────────────────

/// Тексты пунктов по порядку, разделители — «|»: порядок видно целиком, а не по парам.
static QStringList itemTexts(const QMenu &menu)
{
    QStringList texts;
    const auto actions = menu.actions();
    for (const QAction *act : actions)
        texts << (act->isSeparator() ? QStringLiteral("|") : act->text());
    return texts;
}

static QAction *itemByText(QMenu &menu, const QString &text)
{
    const auto actions = menu.actions();
    for (QAction *act : actions)
        if (act->text() == text)
            return act;
    FAIL("в меню нет пункта «" << text.toStdString() << "»");
    return nullptr;
}

/// Подменю выходов из @a menu — по заголовку: состав списка описан выше по файлу.
static QMenu *outputsMenuOf(QMenu &menu)
{
    QMenu *sub = itemByText(menu, QStringLiteral("Audio &Outputs"))->menu();
    if (sub == nullptr)
        FAIL("пункт «Audio &Outputs» есть, а подменю у него нет");
    return sub;
}

/// Подменю владельцев адреса из @a menu — по заголовку, тем же способом.
static QMenu *ownerMenuOf(QMenu &menu)
{
    QMenu *sub = itemByText(menu, QStringLiteral("Connection"))->menu();
    if (sub == nullptr)
        FAIL("пункт «Connection» есть, а подменю у него нет");
    return sub;
}

/// Сколько пунктов подменю отмечено. Владелец адреса один — значит и отметок
/// обязана быть ровно одна, кем бы этот владелец ни оказался.
static int checkedCount(const QMenu &menu)
{
    int n = 0;
    const auto actions = menu.actions();
    for (const QAction *act : actions)
        if (act->isCheckable() && act->isChecked())
            ++n;
    return n;
}

// ── Состав меню ─────────────────────────────────────────────────────────────

TEST_CASE("ServerMenu вешает один список и в строку меню, и в трей")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);

    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu bar;    // строка меню
    QMenu tray;   // контекстное меню трэя
    server.populate(&bar);
    server.populate(&tray);

    const QStringList expected = {
        QStringLiteral("Update Database"), QStringLiteral("Rescan Database"),
        QStringLiteral("|"),               QStringLiteral("Connection"),
        QStringLiteral("&Connect"),        QStringLiteral("&Disconnect"),
        QStringLiteral("Audio &Outputs"),  QStringLiteral("|"),
        QStringLiteral("Server &Information..."),
    };
    CHECK(itemTexts(bar) == expected);
    // Главное: второй меню-строитель дал тот же список, а не его пересказ.
    CHECK(itemTexts(tray) == itemTexts(bar));
    CHECK_EQ(ServerMenu::title(), QStringLiteral("&Server"));
    // Подменю выходов — настоящее подменю в обоих местах, а не пункт-заглушка.
    CHECK(outputsMenuOf(bar) != nullptr);
    CHECK(outputsMenuOf(tray) != nullptr);
    // Владелец адреса — тоже настоящее подменю и тоже в обоих: трей, где нет
    // окна настроек, обязан уметь выбрать сервер, а не только отключиться.
    CHECK(ownerMenuOf(bar) != nullptr);
    CHECK(ownerMenuOf(tray) != nullptr);
}

// ── Включение по сигналам, а не по чужому меню ──────────────────────────────

TEST_CASE("ServerMenu включает оба меню одним сигналом соединения")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu bar, tray;
    server.populate(&bar);
    server.populate(&tray);

    // Вне соединения: индексировать нечего, отключаться не от чего; Connect — можно.
    for (QMenu *m : { &bar, &tray }) {
        CHECK_FALSE(itemByText(*m, "Update Database")->isEnabled());
        CHECK_FALSE(itemByText(*m, "Rescan Database")->isEnabled());
        CHECK_FALSE(itemByText(*m, "&Disconnect")->isEnabled());
        CHECK(itemByText(*m, "&Connect")->isEnabled());
        CHECK_FALSE(outputsMenuOf(*m)->isEnabled());
        // Статистика сервера не нужна ни живому соединению, ни мёртвому.
        CHECK(itemByText(*m, "Server &Information...")->isEnabled());
    }

    // Одно событие на одном соединении — двигает пункты обоих меню.
    emit conn.connected();
    for (QMenu *m : { &bar, &tray }) {
        CHECK(itemByText(*m, "Update Database")->isEnabled());
        CHECK(itemByText(*m, "Rescan Database")->isEnabled());
        CHECK(itemByText(*m, "&Disconnect")->isEnabled());
        CHECK_FALSE(itemByText(*m, "&Connect")->isEnabled());
        CHECK(outputsMenuOf(*m)->isEnabled());
    }

    emit conn.disconnected();
    for (QMenu *m : { &bar, &tray }) {
        CHECK_FALSE(itemByText(*m, "Update Database")->isEnabled());
        CHECK(itemByText(*m, "&Connect")->isEnabled());
    }
}

TEST_CASE("ServerMenu строит включённое меню, если соединение уже живо")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    // Сигнала не было: состояние читается при построении, иначе трей, открытый
    // после автоподключения, показал бы серые пункты живого сервера.
    QMenu tray;
    server.populate(&tray);
    CHECK(itemByText(tray, "&Disconnect")->isEnabled());
    CHECK_FALSE(itemByText(tray, "&Connect")->isEnabled());
}

// ── Намерения наружу ────────────────────────────────────────────────────────

TEST_CASE("ServerMenu не лезет в чужие слоты, а испускает намерения")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu bar, tray;
    server.populate(&bar);
    server.populate(&tray);

    QSignalSpy connects(&server, &ServerMenu::connectRequested);
    QSignalSpy infos(&server, &ServerMenu::serverInfoRequested);
    QSignalSpy messages(&server, &ServerMenu::statusMessage);

    // Пункт «Connect» не подключается сам — адрес знает только хозяин меню.
    itemByText(tray, "&Connect")->trigger();
    CHECK_EQ(connects.count(), 1);
    CHECK_EQ(infos.count(), 0);
    CHECK_EQ(messages.count(), 0);

    itemByText(bar, "Server &Information...")->trigger();
    CHECK_EQ(infos.count(), 1);
    // Обработчики не перепутаны: чужой пункт не дёрнул «Connect».
    CHECK_EQ(connects.count(), 1);
}

TEST_CASE("ServerMenu сам обрывает соединение, не дожидаясь хозяина")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    QMenu tray;
    server.populate(&tray);
    QSignalSpy connects(&server, &ServerMenu::connectRequested);

    // В отличие от Connect, здесь нечего спрашивать: рвать нужно сейчас, и иначе
    // как через само соединение это не сделать.
    REQUIRE_CALL(conn, disconnect());
    itemByText(tray, "&Disconnect")->trigger();
    CHECK_EQ(connects.count(), 0);
}

// ── Отчёт о команде ─────────────────────────────────────────────────────────

TEST_CASE("ServerMenu докладывает об отказе команды, а не молчит")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    // Флаг «подключено» есть, handle'а libmpdclient нет → updateDatabase()
    // возвращает -1. Молчаливый отказ в трее неотличим от успешно выполненного.
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    QMenu tray;
    server.populate(&tray);
    QSignalSpy messages(&server, &ServerMenu::statusMessage);

    // updateDatabase асинхронна — ждём сигнала.
    itemByText(tray, "Update Database")->trigger();
    CHECK(messages.wait(500));
    REQUIRE_EQ(messages.count(), 1);
    CHECK(messages.takeFirst().at(0).toString()
              .contains(QStringLiteral("not connected")));

    itemByText(tray, "Rescan Database")->trigger();
    CHECK(messages.wait(500));
    REQUIRE_EQ(messages.count(), 1);
    CHECK(messages.takeFirst().at(0).toString()
              .contains(QStringLiteral("not connected")));
}

// ── Выходы сервера ──────────────────────────────────────────────────────────

TEST_CASE("ServerMenu наливает выходы при открытии подменю, галкой — состояние сервера")
{
    FakeConnection conn;
    FakeServer cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);
    cmds.devices = {{3, QStringLiteral("null output"), false},
                    {7, QStringLiteral("ALSA"), true}};

    QMenu bar, tray;
    server.populate(&bar);
    server.populate(&tray);

    // Ни построение, ни открытие чужого меню ничего не читают и не шлют: список
    // наливают у того подменю, которое открывают.
    CHECK_EQ(cmds.calls.count(), 0);
    CHECK_EQ(outputsMenuOf(tray)->actions().count(), 0);

    emit outputsMenuOf(bar)->aboutToShow();

    CHECK(itemTexts(*outputsMenuOf(bar))
          == QStringList{ QStringLiteral("null output"), QStringLiteral("ALSA") });

    const QList<QAction *> acts = outputsMenuOf(bar)->actions();
    REQUIRE_EQ(acts.count(), 2);
    CHECK(acts.at(0)->isCheckable());
    CHECK_FALSE(acts.at(0)->isChecked());   // выключенный выход не должен светиться
    CHECK(acts.at(1)->isChecked());
    // Заливка списка не отправляет серверу ни одной команды: прочитанное с сервера
    // — не правка пользователя.
    CHECK_EQ(cmds.calls.count(), 0);
    // Второе меню всё ещё пусто: читать сервер молча оно не обязано.
    CHECK_EQ(outputsMenuOf(tray)->actions().count(), 0);
}

TEST_CASE("ServerMenu шлёт состояние выхода по идентификатору, а не по имени")
{
    FakeConnection conn;
    FakeServer cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);
    // Имена одинаковые — различает их только id, и команда обязана уйти по id.
    cmds.devices = {{3, QStringLiteral("PulseAudio"), true},
                    {8, QStringLiteral("PulseAudio"), false}};

    QMenu tray;
    server.populate(&tray);
    emit outputsMenuOf(tray)->aboutToShow();

    const QList<QAction *> acts = outputsMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 2);
    REQUIRE(acts.at(0)->text() == acts.at(1)->text());

    acts.at(1)->trigger();
    REQUIRE_EQ(cmds.calls.count(), 1);
    CHECK(cmds.calls.at(0) == qMakePair(8, true));
    CHECK(acts.at(1)->isChecked());

    acts.at(0)->trigger();
    REQUIRE_EQ(cmds.calls.count(), 2);
    CHECK(cmds.calls.at(1) == qMakePair(3, false));
}

TEST_CASE("ServerMenu после переподключения перечитывает выходы, а не помнит старые")
{
    FakeConnection conn;
    FakeServer cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);
    cmds.devices = {{1, QStringLiteral("старый выход"), true}};

    QMenu tray;
    server.populate(&tray);

    emit conn.connected();
    emit outputsMenuOf(tray)->aboutToShow();
    CHECK(itemTexts(*outputsMenuOf(tray)) == QStringList{QStringLiteral("старый выход")});

    // То же меню, то же соединение, а список другой: читаем каждый раз, а не один
    // раз на открытие.  Без этой проверки «перечитывание» свелось бы к тому, что
    // список обновляется только после обрыва — а сервер меняет состав и живом-то
    // соединении (`outputs` меняется рестартом, выходом из каталога и т.п.).
    cmds.devices = {{9, QStringLiteral("HDMI"), true}};
    emit outputsMenuOf(tray)->aboutToShow();
    CHECK(itemTexts(*outputsMenuOf(tray)) == QStringList{QStringLiteral("HDMI")});

    // Сервер перезапустился, состав другой.  Меню это переподключение пережило, и
    // заученный список врал бы в нём до ближайшего перезапуска приложения.
    emit conn.disconnected();
    CHECK_EQ(outputsMenuOf(tray)->actions().count(), 0);   // гаснет — чистится
    cmds.devices = {{2, QStringLiteral("null output"), false},
                    {5, QStringLiteral("HDMI"), true}};
    emit conn.connected();
    emit outputsMenuOf(tray)->aboutToShow();

    CHECK(itemTexts(*outputsMenuOf(tray))
          == QStringList{ QStringLiteral("null output"), QStringLiteral("HDMI") });
    // Галки — тоже свежее чтение, а не наследие прошлого открытия.
    const QList<QAction *> acts = outputsMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 2);
    CHECK_FALSE(acts.at(0)->isChecked());
    CHECK(acts.at(1)->isChecked());
}

TEST_CASE("ServerMenu называет молчавший выход, а не оставляет в меню пустую строку")
{
    FakeConnection conn;
    FakeServer cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);
    cmds.devices = {{0, QString(), true}, {1, QStringLiteral("ALSA"), false}};

    QMenu tray;
    server.populate(&tray);
    emit outputsMenuOf(tray)->aboutToShow();

    // Окно настроек показывает то же имя: `MpdOutput::displayName()` на обоих один,
    // иначе «безымянный» переводился бы в двух местах по-разному.
    CHECK(itemTexts(*outputsMenuOf(tray))
          == QStringList{ QStringLiteral("(unnamed)"), QStringLiteral("ALSA") });
    CHECK_EQ(MpdOutput{}.displayName(), QStringLiteral("(unnamed)"));
}

TEST_CASE("ServerMenu объясняет пустое подменю, а не оставляет молчаливую дыру")
{
    FakeConnection conn;
    FakeServer cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    QMenu tray;
    server.populate(&tray);
    emit outputsMenuOf(tray)->aboutToShow();

    const QList<QAction *> acts = outputsMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 1);
    CHECK_EQ(acts.at(0)->text(), QStringLiteral("No outputs"));
    CHECK_FALSE(acts.at(0)->isEnabled());   // по заглушке не кликают
    CHECK_EQ(cmds.calls.count(), 0);
}

TEST_CASE("Подменю на подменённом соединении без handle'а не роняет приложение")
{
    FakeConnection conn;
    // Настоящий транспорт, флаг «подключено» выставлен мок'ом, mpd_connection нет
    // вовсе.  Чтение обязано проверить handle, а не поверить флагу: libmpdclient на
    // NULL падает, и падает молча для меню — приложение закрывается вместо того
    // чтобы показать пустое подменю.
    FakeServer cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    QMenu tray;
    server.populate(&tray);
    emit outputsMenuOf(tray)->aboutToShow();

    const QList<QAction *> acts = outputsMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 1);
    CHECK_EQ(acts.at(0)->text(), QStringLiteral("No outputs"));
}

// ── Владельцы адреса ────────────────────────────────────────────────────────

TEST_CASE("Подменю владельцев называет ручную настройку, окружение и каждый профиль")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setProfiles({profile("Home", "192.168.0.10", 6600),
                                    profile("Work", "/run/mpd/socket", 0)});

    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu bar, tray;
    server.populate(&bar);
    server.populate(&tray);

    // Ни построение, ни открытие чужого меню настроек не читают: наливается то
    // подменю, которое открывают — тот же порядок, что у выходов сервера.
    CHECK_EQ(ownerMenuOf(bar)->actions().count(), 0);
    emit ownerMenuOf(bar)->aboutToShow();

    CHECK(itemTexts(*ownerMenuOf(bar)) == QStringList{
        QStringLiteral("Manual settings"), QStringLiteral("Environment"),
        QStringLiteral("|"), QStringLiteral("Home"), QStringLiteral("Work") });

    const QList<QAction *> acts = ownerMenuOf(bar)->actions();
    REQUIRE_EQ(acts.count(), 5);
    CHECK(acts.at(0)->isCheckable());
    // Галка на ручных настройках: `profiles/active` записан пустым (выбор делали),
    // а MPD_* молчат — окружение не может отметить себя само.
    CHECK(acts.at(0)->isChecked());
    CHECK_FALSE(acts.at(1)->isChecked());
    // Пустое имя — ручной режим, и это значение данных, а не их отсутствие.
    CHECK(acts.at(0)->data().toString().isEmpty());
    CHECK_EQ(acts.at(1)->data().toString(),
             ConnectionTarget::environmentOwnerName());
    CHECK_EQ(acts.at(3)->data().toString(), QStringLiteral("Home"));
    // Подпись пункта — адрес профиля: меню объясняет, куда поведёт выбор, а не
    // обещает молча подключиться в никуда.
    CHECK(acts.at(3)->toolTip().contains(QStringLiteral("192.168.0.10")));
    CHECK(acts.at(4)->toolTip().contains(QStringLiteral("/run/mpd/socket")));

    // Второе меню всё ещё пусто: читать настройки молча оно не обязано.
    CHECK_EQ(ownerMenuOf(tray)->actions().count(), 0);
    emit ownerMenuOf(tray)->aboutToShow();
    CHECK(itemTexts(*ownerMenuOf(tray)) == itemTexts(*ownerMenuOf(bar)));
}

TEST_CASE("Подменю перечитывает владельцев на открытии, галка уезжает с выбором")
{
    CleanEnv env;
    resetConfig();

    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu tray;
    server.populate(&tray);
    emit ownerMenuOf(tray)->aboutToShow();

    CHECK(itemTexts(*ownerMenuOf(tray)) == QStringList{
        QStringLiteral("Manual settings"), QStringLiteral("Environment"),
        QStringLiteral("|"), QStringLiteral("(no saved profiles)") });
    const QList<QAction *> empty = ownerMenuOf(tray)->actions();
    REQUIRE_EQ(empty.count(), 4);
    CHECK(empty.at(0)->isChecked());
    CHECK_FALSE(empty.at(3)->isEnabled());   // по заглушке не кликают

    // Профиль появился и был выбран, когда меню уже построено: список обязан
    // перечитаться, иначе трей показывал бы «нет профилей» до перезапуска
    // приложения — ровно та болезнь, от которой `aboutToShow` здесь и лечит.
    Config::instance().setProfiles({profile("Home", "192.168.0.10", 6600)});
    Config::instance().setActiveProfile(QStringLiteral("Home"));
    Config::instance().sync();
    emit ownerMenuOf(tray)->aboutToShow();

    const QList<QAction *> acts = ownerMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 4);
    CHECK_EQ(acts.at(3)->text(), QStringLiteral("Home"));
    CHECK(acts.at(3)->isChecked());
    CHECK_FALSE(acts.at(0)->isChecked());
}

TEST_CASE("Пункт владельца называет выбор окну, а соединение не трогает")
{
    CleanEnv env;
    resetConfig();
    Config::instance().setProfiles({profile("Home", "192.168.0.10", 6600),
                                    profile(QString(), QStringLiteral("10.0.0.9"), 6600)});

    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu tray;
    server.populate(&tray);
    QSignalSpy owners(&server, &ServerMenu::ownerSelected);
    QSignalSpy connects(&server, &ServerMenu::connectRequested);
    QSignalSpy messages(&server, &ServerMenu::statusMessage);

    emit ownerMenuOf(tray)->aboutToShow();
    const QList<QAction *> acts = ownerMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 5);

    acts.at(1)->trigger();          // «Environment»
    REQUIRE_EQ(owners.count(), 1);
    CHECK_EQ(owners.takeFirst().at(0).toString(),
             ConnectionTarget::environmentOwnerName());

    acts.at(3)->trigger();          // «Home»
    REQUIRE_EQ(owners.count(), 1);
    CHECK_EQ(owners.takeFirst().at(0).toString(), QStringLiteral("Home"));

    // Ни одного прикосновения к соединению и ни одного слова в строку состояния:
    // `selectProfile` меняет намерение и начинает попытку подключения — этим
    // распоряжается окно. Два хозяина намерения и дали те адреса, что разъехались.
    CHECK_EQ(connects.count(), 0);
    CHECK_EQ(messages.count(), 0);

    // Безымянный профиль не выбирается: его имя и есть данные пункта, а пустое
    // имя значит ручной режим — клик молча уехал бы в ручную настройку.
    CHECK_FALSE(acts.at(4)->isEnabled());
    // ...и не имеет права выглядеть владельцем: пустое имя совпало бы с пустым
    // `active` ручного режима, и галок в меню стало бы две.
    CHECK_FALSE(acts.at(4)->isChecked());
    acts.at(4)->trigger();
    CHECK_EQ(owners.count(), 0);
}

TEST_CASE("Галка «Environment» следует за тем, кому действительно принадлежит адрес")
{
    CleanEnv env;
    resetConfig();
    CleanEnv::host("env.example");
    CleanEnv::port("1234");

    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu tray;
    server.populate(&tray);
    emit ownerMenuOf(tray)->aboutToShow();
    REQUIRE_EQ(ownerMenuOf(tray)->actions().count(), 4);
    // Пустой записанный ключ — выбор, сделанный руками: адресом владеют настройки,
    // и переменные окружения галку себе не ставят.
    CHECK_FALSE(ownerMenuOf(tray)->actions().at(1)->isChecked());

    // Ключа нет вовсе (владельца не выбирали) и MPD_* называют сервер: меню
    // обязано отметить то же, что показывает разрешение адреса.
    Config::instance().clearActiveProfile();
    Config::instance().sync();
    emit ownerMenuOf(tray)->aboutToShow();

    const QList<QAction *> acts = ownerMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 4);
    CHECK_FALSE(acts.at(0)->isChecked());
    CHECK(acts.at(1)->isChecked());
    // Без подсказки «Environment» — пункт в никуда: адрес из переменных не видно.
    CHECK(acts.at(1)->toolTip().contains(QStringLiteral("env.example:1234")));
}

TEST_CASE("Владельца адреса выбирают и вне соединения — оно из него себя и заводит")
{
    CleanEnv env;
    resetConfig();

    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu bar, tray;
    server.populate(&bar);
    server.populate(&tray);

    // «Update Database» и выходы вне соединения гаснут, этот список — нет: иначе
    // из трея нельзя было бы выбрать другой сервер, не разворачивая окно, то есть
    // трей терял бы смысл ровно в тот момент, когда он нужен.
    for (QMenu *m : { &bar, &tray })
        CHECK(ownerMenuOf(*m)->isEnabled());
}

TEST_CASE("Отметка владельца — ровно на одном пункте, каким бы странным ни был INI")
{
    CleanEnv env;
    resetConfig();
    // Набор, каким оставляет ручная правка `profiles/N/*`: два одинаковых имени,
    // профиль без имени и профиль, названный резервным именем владельца.  Диалог
    // настроек такого не запишет, `Config` не проверит, а меню обязано отметить
    // того, чей адрес возьмёт разрешение, а не каждый совпавший пункт.
    Config::instance().setProfiles({
        profile("Home", "192.168.0.10", 6600),
        profile("Home", "10.0.0.5", 6600),
        profile(QString(), QStringLiteral("10.0.0.9"), 6600),
        profile(ConnectionTarget::environmentOwnerName(), "10.0.0.8", 6600)});

    FakeConnection conn;
    MpdCommands cmds(&conn);
    ConnectionTarget target(&conn);
    ServerMenu server(&conn, &cmds, &target);
    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu tray;
    server.populate(&tray);
    auto refill = [&tray] { emit ownerMenuOf(tray)->aboutToShow(); };

    // Ручной режим: `active` пуст — и пустое имя профиля совпадает с ним ровно
    // так же, как с «ручными настройками».  Без различия «пустое имя — не имя»
    // меню показало бы два отмеченных пункта.
    refill();
    CHECK_EQ(checkedCount(*ownerMenuOf(tray)), 1);
    CHECK(ownerMenuOf(tray)->actions().at(0)->isChecked());

    // Дубликаты: разрешение берёт первого совпавшего (`activeProfileData()`),
    // значит и отметка обязана остаться на первом — иначе меню указывает на
    // пункт, чей адрес подключаться не будет.
    Config::instance().setActiveProfile(QStringLiteral("Home"));
    Config::instance().sync();
    refill();
    const QList<QAction *> acts = ownerMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 7);   // Manual, Environment, |, Home, Home, (unnamed), $environment
    CHECK_EQ(checkedCount(*ownerMenuOf(tray)), 1);
    CHECK(acts.at(3)->isChecked());
    CHECK_FALSE(acts.at(4)->isChecked());

    // Резервное имя значит «адрес из MPD_*», а не «вон тот профиль»: пункт-
    // однофамилец не имеет права выглядеть владельцем.
    Config::instance().setActiveProfile(ConnectionTarget::environmentOwnerName());
    Config::instance().sync();
    refill();
    const QList<QAction *> marked = ownerMenuOf(tray)->actions();
    REQUIRE_EQ(marked.count(), 7);
    CHECK_EQ(checkedCount(*ownerMenuOf(tray)), 1);
    CHECK(marked.at(1)->isChecked());
    CHECK_FALSE(marked.at(6)->isChecked());
}
