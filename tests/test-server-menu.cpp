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
 */

#include <QAction>
#include <QApplication>
#include <QMenu>
#include <QPair>
#include <QSignalSpy>
#include <QStringList>

#include "core/mpd-commands.h"
#include "gui/server-menu.h"

struct OffscreenQpa {
    OffscreenQpa() { qputenv("QT_QPA_PLATFORM", "offscreen"); }
} offscreenQpa;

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

// ── Состав меню ─────────────────────────────────────────────────────────────

TEST_CASE("ServerMenu вешает один список и в строку меню, и в трей")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ServerMenu server(&conn, &cmds);

    ALLOW_CALL(conn, isConnected()).RETURN(false);

    QMenu bar;    // строка меню
    QMenu tray;   // контекстное меню трэя
    server.populate(&bar);
    server.populate(&tray);

    const QStringList expected = {
        QStringLiteral("Update Database"), QStringLiteral("Rescan Database"),
        QStringLiteral("|"),               QStringLiteral("&Connect"),
        QStringLiteral("&Disconnect"),     QStringLiteral("Audio &Outputs"),
        QStringLiteral("|"),               QStringLiteral("Server &Information..."),
    };
    CHECK(itemTexts(bar) == expected);
    // Главное: второй меню-строитель дал тот же список, а не его пересказ.
    CHECK(itemTexts(tray) == itemTexts(bar));
    CHECK_EQ(ServerMenu::title(), QStringLiteral("&Server"));
    // Подменю выходов — настоящее подменю в обоих местах, а не пункт-заглушка.
    CHECK(outputsMenuOf(bar) != nullptr);
    CHECK(outputsMenuOf(tray) != nullptr);
}

// ── Включение по сигналам, а не по чужому меню ──────────────────────────────

TEST_CASE("ServerMenu включает оба меню одним сигналом соединения")
{
    FakeConnection conn;
    MpdCommands cmds(&conn);
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
    // Флаг «подключено» есть, handle'а libmpdclient нет → updateDatabase()
    // возвращает -1. Молчаливый отказ в трее неотличим от успешно выполненного.
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    QMenu tray;
    server.populate(&tray);
    QSignalSpy messages(&server, &ServerMenu::statusMessage);

    itemByText(tray, "Update Database")->trigger();
    REQUIRE_EQ(messages.count(), 1);
    CHECK(messages.takeFirst().at(0).toString()
              .contains(QStringLiteral("not connected")));

    itemByText(tray, "Rescan Database")->trigger();
    REQUIRE_EQ(messages.count(), 1);
    CHECK(messages.takeFirst().at(0).toString()
              .contains(QStringLiteral("not connected")));
}

// ── Выходы сервера ──────────────────────────────────────────────────────────

TEST_CASE("ServerMenu наливает выходы при открытии подменю, галкой — состояние сервера")
{
    FakeConnection conn;
    FakeServer cmds(&conn);
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
    ALLOW_CALL(conn, isConnected()).RETURN(false);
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
    ServerMenu server(&conn, &cmds);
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
    ServerMenu server(&conn, &cmds);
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
    MpdCommands cmds(&conn);
    ServerMenu server(&conn, &cmds);
    ALLOW_CALL(conn, isConnected()).RETURN(true);

    QMenu tray;
    server.populate(&tray);
    emit outputsMenuOf(tray)->aboutToShow();

    const QList<QAction *> acts = outputsMenuOf(tray)->actions();
    REQUIRE_EQ(acts.count(), 1);
    CHECK_EQ(acts.at(0)->text(), QStringLiteral("No outputs"));
}
