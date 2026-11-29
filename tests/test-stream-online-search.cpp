#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-stream-online-search.cpp
 * @brief Онлайн-поиск стримов: повторный запрос из базы, фильтр снимка без сети.
 *
 * Здесь настоящий StreamBrowser за локальным TCP «radio-browser» — тот же
 * расклад, что у test-stream-preflight: во внешнюю сеть проба не ходит.
 * Проверяется то, ради чего всё затевалось, а именно — какое действие
 * пользователя стоит запроса, а какое только чтения SQLite:
 *
 *   • Enter по тексту, который уже спрашивали, поднимает снимок из базы;
 *   • в сеть ходят ⟳ над узлом и «Update all» — и больше ничего;
 *   • запрос сервиса больше не содержит `limit`, то есть снимок = весь ответ;
 *   • поле фильтра режет уже загруженный снимок, режим ввода (Enter или по
 *     мере ввода) берётся из глобальной настройки search-as-you-type.
 *
 * Ответ сервера подменяется локальным сокетом, а строка запроса, которую он
 * увидел, — и есть проверка «потолка нет»: намерение в коде проверяют по тому,
 * что ушло на провод, а не по комментарию над ним.
 */

#include <QAction>
#include <QApplication>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QModelIndex>
#include <QSortFilterProxyModel>
#include <QTableView>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTest>
#include <QTimer>
#include <QTreeView>

#include "core/connection.h"
#include "core/mpd-commands.h"
#include "streams/radio-browser-api.h"
#include "streams/stream-browser.h"
#include "streams/stream-browser-model.h"
#include "streams/stream-cache.h"
#include "streams/stream-constants.h"

namespace {

/// Дожидается, пока предсказание не сбудется (или не кончится запас времени).
template <typename Predicate>
bool waitUntil(Predicate pred, int budgetMs)
{
    QElapsedTimer clock;
    clock.start();
    while (!pred() && clock.elapsed() < budgetMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return pred();
}

/** @brief Локальный «radio-browser»: на любой запрос — 200 и заготовленный
 *         массив станций.
 *
 *  Помнит строку запроса: «потолок снят» — утверждение про URL, а не про
 *  намерение в коде, и проверять его надо по тому, что ушло на провод. */
class FakeApi final : public QTcpServer
{
public:
    explicit FakeApi(int stations)
    {
        const QByteArray payload = stationsJson(stations);
        reply_ = QByteArray("HTTP/1.1 200 OK\r\n"
                            "Content-Type: application/json\r\n"
                            "Content-Length: ")
                 + QByteArray::number(payload.size())
                 + "\r\nConnection: close\r\n\r\n" + payload;
        listen(QHostAddress::LocalHost, 0);
    }

    QString baseUrl() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(serverPort());
    }
    int requests() const { return requests_; }
    QString lastRequestLine() const { return lastRequest_; }

    /// Станции с заведомо разными именами: «Station 0…N» фильтруются по «station».
    static QByteArray stationsJson(int n)
    {
        QJsonArray arr;
        for (int i = 0; i < n; ++i) {
            QJsonObject o;
            o[QStringLiteral("stationuuid")] = QStringLiteral("uuid-%1").arg(i);
            o[QStringLiteral("name")] = QStringLiteral("Station %1").arg(i);
            o[QStringLiteral("url")] =
                QStringLiteral("http://example.test/%1").arg(i);
            o[QStringLiteral("tags")] = QStringLiteral("lofi");
            arr.append(o);
        }
        return QJsonDocument(arr).toJson(QJsonDocument::Compact);
    }

protected:
    void incomingConnection(qintptr socketDescriptor) override
    {
        ++requests_;
        QTcpSocket sock;
        if (!sock.setSocketDescriptor(socketDescriptor))
            return;
        if (sock.waitForReadyRead(2000))
            lastRequest_ = QString::fromUtf8(sock.readLine());
        sock.write(reply_);
        sock.flush();
        sock.waitForBytesWritten(1000);
    }

private:
    QByteArray reply_;
    int requests_ = 0;
    QString lastRequest_;
};

/// Три строки тулбара в порядке создания: фильтр дерева, строка запроса, поле
/// фильтра снимка.  objectName у них нет — так же, как у кнопок стримов.
QLineEdit *lineAt(StreamBrowser &ui, int n)
{
    const QList<QLineEdit *> lines = ui.findChildren<QLineEdit *>();
    REQUIRE_MESSAGE(lines.size() == 3,
                    "строк в тулбаре стало " << lines.size());
    return lines.at(n);
}

QTreeView *treeView(StreamBrowser &ui)
{
    auto *view = ui.findChild<QTreeView *>();
    REQUIRE_MESSAGE(view, "дерево фасетов не найдено");
    return view;
}

StreamBrowserModel *treeModel(StreamBrowser &ui)
{
    auto *proxy = qobject_cast<QSortFilterProxyModel *>(treeView(ui)->model());
    REQUIRE(proxy);
    REQUIRE(proxy->sourceModel());
    auto *model = qobject_cast<StreamBrowserModel *>(proxy->sourceModel());
    REQUIRE_MESSAGE(model, "модель дерева не того типа");
    return model;
}

/// Строка состояния вкладки — единственный QLabel браузера.
QLabel *statusLabel(StreamBrowser &ui)
{
    auto *label = ui.findChild<QLabel *>();
    REQUIRE_MESSAGE(label, "строки состояния нет");
    return label;
}

/// Кладёт снимок @p names под запросом @p query прямо в базу — без сервиса,
/// потому что тест про чтение, а не про запись.  Дерево перекладывается тут же:
/// именно так поступает браузер, записав ответ сервиса (reloadSearches), и без
/// этого узла в дереве просто не было бы по чему кликать.
int seedSnapshot(StreamBrowser &ui, StreamCache &cache, const QString &query,
                 const QStringList &names)
{
    QVector<CachedStation> rows;
    int n = 0;
    for (const QString &name : names) {
        CachedStation s;
        s.stationuuid = QStringLiteral("seed-%1").arg(++n);
        s.name = name;
        s.url = QStringLiteral("http://example.test/seed-%1").arg(n);
        rows.append(s);
    }
    const auto id = cache.saveSearch(query, QStringLiteral("all"), rows);
    treeModel(ui)->reloadSearches();
    return id.value_or(0);
}

/// Кликает узел дерева — ровно то же самое, что делает пользователь мышью.
void selectNode(StreamBrowser &ui, const QModelIndex &sourceIndex)
{
    REQUIRE(sourceIndex.isValid());
    auto *proxy = qobject_cast<QSortFilterProxyModel *>(treeView(ui)->model());
    REQUIRE(proxy);
    const QModelIndex proxyIndex = proxy->mapFromSource(sourceIndex);
    REQUIRE(proxyIndex.isValid());
    if (proxyIndex.parent().isValid())
        treeView(ui)->expand(proxyIndex.parent());
    treeView(ui)->setCurrentIndex(proxyIndex);
    treeView(ui)->scrollTo(proxyIndex);
    QCoreApplication::processEvents();
}

/** @brief Открывает контекстное меню над @p sourceIndex и выбирает в нём
 *         действие с подписью @p actionText.
 *
 *  QMenu::exec() крутит вложенный цикл событий, поэтому ответчик заводится
 *  таймером ДО вызова — тот же приём, что у модального диалога предпроверки. */
bool pickContextAction(StreamBrowser &ui, const QModelIndex &sourceIndex,
                       const QString &actionText, int budgetMs = 8000)
{
    auto *view = treeView(ui);
    auto *proxy = qobject_cast<QSortFilterProxyModel *>(view->model());
    REQUIRE(proxy);
    const QModelIndex proxyIndex = proxy->mapFromSource(sourceIndex);
    REQUIRE(proxyIndex.isValid());

    bool picked = false;
    QTimer poll;
    poll.setInterval(20);
    QObject::connect(&poll, &QTimer::timeout, [&]() {
        const QList<QWidget *> tops = QApplication::topLevelWidgets();
        for (QWidget *w : tops) {
            auto *menu = qobject_cast<QMenu *>(w);
            if (!menu || !menu->isVisible())
                continue;
            poll.stop();
            for (QAction *a : menu->actions()) {
                if (a->text() != actionText)
                    continue;
                picked = true;
                // Настоящий клик по пункту, а не QAction::trigger(): у trigger()
                // только сигнал, а QMenu::exec() возвращает действие из своей
                // активации — без неё onTreeContextMenu увидит «ничего не
                // выбрано» и уйдёт, проверив вместо ⟳ пустоту.
                QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier,
                                  menu->actionGeometry(a).center());
                return;
            }
            menu->close();      // меню без такого действия — проверять нечего
            return;
        }
    });

    poll.start();
    view->setCurrentIndex(proxyIndex);
    view->scrollTo(proxyIndex);
    QCoreApplication::processEvents();
    const QPoint where = view->visualRect(proxyIndex).center();
    Q_EMIT view->customContextMenuRequested(where);

    QElapsedTimer clock;
    clock.start();
    while (poll.isActive() && clock.elapsed() < budgetMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    poll.stop();
    return picked;
}

/// Сборщик того, что браузер докладывал в статус окна.
class StatusLog
{
public:
    explicit StatusLog(StreamBrowser &ui)
    {
        QObject::connect(&ui, &StreamBrowser::statusMessage,
                         [this](const QString &msg, int) { lines_ << msg; });
    }
    bool contains(const QString &needle) const
    {
        for (const QString &line : lines_)
            if (line.contains(needle))
                return true;
        return false;
    }
    QString dump() const { return lines_.join(QStringLiteral(" | ")); }

private:
    QStringList lines_;
};

/// Каркас одной пробы: база, локальный сервис, живой браузер.
struct Harness
{
    QTemporaryDir tmp;
    FakeApi server;
    Connection conn;
    MpdCommands cmds;
    StreamCache cache;
    RadioBrowserApi api;
    StreamBrowser ui;
    StatusLog status;

    explicit Harness(int stations)
        : server(stations)
        , cmds(&conn)
        , ui(&conn, &cmds, &cache, &api, nullptr)
        , status(ui)
    {
        REQUIRE(tmp.isValid());
        REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
        api.setBaseUrl(server.baseUrl());
        ui.onConnectionChanged(true);
        // Виджет показывается ради geometry: visualRect() над узлом дерева нужен
        // контекстному меню, а нулевой вьюпорт — это провал, а не проверка.
        ui.resize(900, 600);
        ui.show();
        QCoreApplication::processEvents();
    }
};

} // namespace

TEST_CASE("онлайн-поиск: тот же текст поднимается из базы, а не из сервиса")
{
    Harness h(5);
    const int id = seedSnapshot(h.ui, h.cache, QStringLiteral("lofi hip hop"),
                                {QStringLiteral("Alpha FM"),
                                 QStringLiteral("Beta FM"),
                                 QStringLiteral("Gamma")});
    REQUIRE(id > 0);

    selectNode(h.ui, treeModel(h.ui)->indexForSearchId(id));
    CHECK(h.ui.stationView()->model()->rowCount() == 3);
    CHECK(h.server.requests() == 0);

    auto *query = lineAt(h.ui, 1);
    query->setText(QStringLiteral("lofi hip hop"));
    Q_EMIT query->returnPressed();
    QCoreApplication::processEvents();

    INFO("доклады в статус: " << h.status.dump().toStdString());
    CHECK(h.server.requests() == 0);   // вся проба — один SELECT
    CHECK(h.ui.stationView()->model()->rowCount() == 3);
    CHECK(h.status.contains(QStringLiteral("kept from the last update")));
    CHECK(statusLabel(h.ui)->text().contains(QStringLiteral("lofi hip hop")));
}

TEST_CASE("онлайн-поиск: новый запрос уходит без limit, повтор — уже нет")
{
    Harness h(2);
    auto *query = lineAt(h.ui, 1);

    // Корень Online: под ним показывать нечего, пока не спросили сервис.
    selectNode(h.ui, treeModel(h.ui)->index(0, StreamBrowserModel::kName));
    CHECK(h.ui.stationView()->model()->rowCount() == 0);

    query->setText(QStringLiteral("rock"));
    Q_EMIT query->returnPressed();
    REQUIRE(waitUntil([&]() { return h.server.requests() >= 1; }, 8000));
    REQUIRE(waitUntil([&]() { return h.cache.searchIdFor(QStringLiteral("rock")) > 0; },
                      8000));

    const QString line = h.server.lastRequestLine();
    INFO("строка запроса, ушедшая на провод: " << line.toStdString());
    CHECK_FALSE(line.contains(QStringLiteral("limit=")));
    CHECK(line.contains(QStringLiteral("name=rock")));

    const int id = h.cache.searchIdFor(QStringLiteral("rock"));
    // Снимок = весь ответ, а не его первая сотня.
    CHECK(h.cache.searchResults(id).size() == 2);
    CHECK(h.ui.stationView()->model()->rowCount() == 2);

    const int asked = h.server.requests();
    Q_EMIT query->returnPressed();
    QCoreApplication::processEvents();
    CHECK(h.server.requests() == asked);
    CHECK(h.status.contains(QStringLiteral("kept from the last update")));
}

TEST_CASE("онлайн-поиск: ⟳ над узлом переспрашивает, хотя снимок лежит в базе")
{
    Harness h(5);
    const int id = seedSnapshot(h.ui, h.cache, QStringLiteral("jazz"),
                                {QStringLiteral("Old One"),
                                 QStringLiteral("Old Two")});
    REQUIRE(id > 0);

    const QModelIndex node = treeModel(h.ui)->indexForSearchId(id);
    selectNode(h.ui, node);
    CHECK(h.ui.stationView()->model()->rowCount() == 2);

    auto *query = lineAt(h.ui, 1);
    query->setText(QStringLiteral("jazz"));
    Q_EMIT query->returnPressed();
    QCoreApplication::processEvents();
    REQUIRE(h.server.requests() == 0);

    INFO("доклады в статус: " << h.status.dump().toStdString());
    REQUIRE(pickContextAction(h.ui, node, QStringLiteral("\u21bb Update")));
    INFO("строка состояния: "
         << statusLabel(h.ui)->text().toStdString()
         << "; запросов: " << h.server.requests());
    REQUIRE(waitUntil([&]() { return h.server.requests() >= 1; }, 8000));
    REQUIRE(waitUntil([&]() { return h.cache.searchResults(id).size() == 5; },
                      8000));
    CHECK_FALSE(h.server.lastRequestLine().contains(QStringLiteral("limit=")));
}

TEST_CASE("фильтр снимка: режет локально, Enter или по вводу — как настроено")
{
    Harness h(0);
    const int id = seedSnapshot(h.ui, h.cache, QStringLiteral("jazz"),
                                {QStringLiteral("Alpha FM"),
                                 QStringLiteral("Alpha One"),
                                 QStringLiteral("Beta FM"),
                                 QStringLiteral("Zeta")});
    REQUIRE(id > 0);

    selectNode(h.ui, treeModel(h.ui)->indexForSearchId(id));
    auto *filter = lineAt(h.ui, 2);
    CHECK_FALSE(filter->isHidden());   // поле нужно ровно этому узлу
    CHECK(h.ui.stationView()->model()->rowCount() == 4);

    // Поиск по мере ввода включён: буква — и таблица уже порезана.
    h.ui.setSearchAsType(true);
    filter->setText(QStringLiteral("alpha"));
    QCoreApplication::processEvents();
    CHECK(h.ui.stationView()->model()->rowCount() == 2);
    CHECK(statusLabel(h.ui)->text().contains(QStringLiteral("2 of 4")));

    filter->clear();
    QCoreApplication::processEvents();
    CHECK(h.ui.stationView()->model()->rowCount() == 4);

    // Выключен: по нажатию клавиши тишина, работает Enter.
    h.ui.setSearchAsType(false);
    filter->setText(QStringLiteral("beta"));
    QCoreApplication::processEvents();
    CHECK(h.ui.stationView()->model()->rowCount() == 4);
    Q_EMIT filter->returnPressed();
    QCoreApplication::processEvents();
    CHECK(h.ui.stationView()->model()->rowCount() == 1);
    CHECK(statusLabel(h.ui)->text().contains(QStringLiteral("1 of 4")));

    // Уход с узла: чужой фильтр не должен остаться висеть на следующем снимке.
    selectNode(h.ui, treeModel(h.ui)->index(0, StreamBrowserModel::kName));
    CHECK(filter->text().isEmpty());
    CHECK(filter->isHidden());
}

/**
 * Порядок объявления видов здесь важен не меньше, чем в test-stream-preflight:
 * статический QApplication даёт SIGSEGV после «Status: SUCCESS!» (код 139, и
 * ctest валит зелёный на словах сьют). Здесь и приложение, и временный
 * XDG_CONFIG_HOME живут на стеке main(), а doctest::Context объявлен раньше
 * QApplication — значит приложение умирает и до контекста, и до статиков.
 */
int main(int argc, char **argv)
{
    doctest::Context ctx(argc, argv);

    // Уводим QSettings до первого Config::instance(): приём test-status,
    // чтобы сьют не трогал пользовательский INI.
    QTemporaryDir configHome;
    if (!configHome.isValid())
        return 2;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());

    QApplication app(argc, argv);
    return ctx.run();
}
