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
#include "streams/icecast-yp-source.h"
#include "streams/radio-browser-api.h"
#include "streams/radio-browser-source.h"
#include "streams/somafm-source.h"
#include "streams/station-source.h"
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

/** @brief Дожидается, пока фоновая читалка не выложит в таблицу @p rows строк.
 *
 *  Список станций читается вне GUI-потока, поэтому сразу после выбора узла
 *  таблица пуста — это норма, а не поломка.  Ждать не значит соглашаться:
 *  предикат сравнивает точное число, лишняя или недостающая строка тест всё
 *  равно валит, просто уже после того, как ответ успел вернуться. */
bool stationsShown(StreamBrowser &ui, int rows, int budgetMs = 5000)
{
    return waitUntil([&]() { return ui.stationView()->model()->rowCount() == rows; },
                     budgetMs);
}

/** @brief Локальный HTTP-сервер с заготовленными ответами по пути запроса.
 *
 *  Помнит строку запроса: «потолок снят» — утверждение про URL, а не про
 *  намерение в коде, и проверять его надо по тому, что ушло на провод.
 *
 *  Ответ выбирается по префиксу пути: каталогу нужен и индекс, и плейлист, —
 *  один ответ на все запросы, как было у одинокого radio-browser, тут уже не
 *  годится.  Неизвестный путь получает 404: фейк не обязан незаметно изображать
 *  эндпоинт, которого у настоящего каталога нет. */
class FakeSite final : public QTcpServer
{
public:
    FakeSite() { listen(QHostAddress::LocalHost, 0); }

    /// Ответ для пути.  Повторный route того же пути заменяет прежний: каркас
    /// заводит ответ radio-browser сам, а тесту иногда нужно тело поточнее.
    void route(const QString &prefix, const QByteArray &body,
               const QByteArray &type = QByteArrayLiteral("application/json"))
    {
        for (Route &r : routes_) {
            if (r.prefix != prefix)
                continue;
            r.body = framed(body, type);
            return;
        }
        routes_.append({prefix, framed(body, type)});
    }

    QString baseUrl() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(serverPort());
    }
    int requests() const { return requests_; }
    QString lastRequestLine() const { return lastRequest_; }

    /// Станции radio-browser списком (имя, url).  Ответ не зависит от запроса —
    /// как у настоящего поиска, где отбор делает сервер.
    static QByteArray stationsJson(const QVector<QPair<QString, QString>> &rows)
    {
        QJsonArray arr;
        for (const auto &row : rows) {
            QJsonObject o;
            o[QStringLiteral("stationuuid")] = row.second;
            o[QStringLiteral("name")] = row.first;
            o[QStringLiteral("url")] = row.second;
            o[QStringLiteral("tags")] = QStringLiteral("lofi");
            arr.append(o);
        }
        return QJsonDocument(arr).toJson(QJsonDocument::Compact);
    }

    /// Станции «Station 0…N-1»: имена заведомо фильтруются по «station».
    static QByteArray stationsJson(int n)
    {
        QVector<QPair<QString, QString>> rows;
        for (int i = 0; i < n; ++i) {
            rows.append({QStringLiteral("Station %1").arg(i),
                         QStringLiteral("http://example.test/%1").arg(i)});
        }
        return stationsJson(rows);
    }

protected:
    void incomingConnection(qintptr socketDescriptor) override
    {
        ++requests_;
        QTcpSocket sock;
        if (!sock.setSocketDescriptor(socketDescriptor))
            return;
        if (!sock.waitForReadyRead(2000))
            return;
        lastRequest_ = QString::fromUtf8(sock.readLine());
        const QString path = lastRequest_.section(QLatin1Char(' '), 1, 1);
        for (const Route &r : routes_) {
            if (!path.startsWith(r.prefix))
                continue;
            writeAndClose(sock, r.body);
            return;
        }
        writeAndClose(sock, QByteArrayLiteral("HTTP/1.1 404 Not Found\r\n"
                                             "Content-Length: 0\r\n"
                                             "Connection: close\r\n\r\n"));
    }

private:
    struct Route {
        QString prefix;
        QByteArray body;
    };

    static QByteArray framed(const QByteArray &payload, const QByteArray &type)
    {
        return QByteArray("HTTP/1.1 200 OK\r\nContent-Type: ") + type
               + "\r\nContent-Length: " + QByteArray::number(payload.size())
               + "\r\nConnection: close\r\n\r\n" + payload;
    }

    static void writeAndClose(QTcpSocket &sock, const QByteArray &reply)
    {
        sock.write(reply);
        sock.flush();
        sock.waitForBytesWritten(1000);
    }

    QVector<Route> routes_;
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

/** @brief Каркас одной пробы: база, локальный сервис, живой браузер.
 *
 *  Каталог у каркаса ровно один — radio-browser, как у пользователя, который
 *  ничего в настройках не трогал.  Остальные источники наводит addCatalog:
 *  список принимает владение, поэтому тест держит только указатель. */
struct Harness
{
    QTemporaryDir tmp;
    FakeSite server;
    Connection conn;
    MpdCommands cmds;
    StreamCache cache;
    RadioBrowserApi api;
    OnlineCatalogList catalogs;
    StreamBrowser ui;
    StatusLog status;
    /// radio-browser как каталог поиска: тот же объект, что стоит в списке.
    RadioBrowserSource *radio = nullptr;

    explicit Harness(int stations)
        : cmds(&conn)
        , ui(&conn, &cmds, &cache, &api, &catalogs, nullptr)
        , status(ui)
    {
        REQUIRE(tmp.isValid());
        REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
        server.route(QStringLiteral("/json/stations/search"),
                     FakeSite::stationsJson(stations));
        api.setBaseUrl(server.baseUrl());
        radio = new RadioBrowserSource(&api);
        catalogs.add(radio);
        ui.onConnectionChanged(true);
        // Виджет показывается ради geometry: visualRect() над узлом дерева нужен
        // контекстному меню, а нулевой вьюпорт — это провал, а не проверка.
        ui.resize(900, 600);
        ui.show();
        QCoreApplication::processEvents();
    }

    /** @brief Ещё один онлайн-каталог поверх radio-browser.
     *
     *  Индекс каталога живёт в tmp: проба, оставившая его в настоящем кэше,
     * в следующий раз прочитала бы то, что нарисовал предыдущий тест. */
    template <class Src, class... A>
    Src *addCatalog(const QString &cacheSubdir, A &&...args)
    {
        auto *src = new Src(std::forward<A>(args)...);
        src->setCacheDir(tmp.filePath(cacheSubdir));
        catalogs.add(src);
        return src;
    }
};

/// Ответ SomaFM: индекс каналов и плейлист каждого.
/** @brief Адрес потока SomaFM держит не в индексе, а в .pls каждого канала,
 *         поэтому кормить каталог приходится обоими документами — ровно теми
 *         же формами, что отдаёт api.somafm.com.
 *
 *  Файл плейлиста называется по id, а не по заголовку: в заголовке есть
 *  пробелы, QUrl закодирует их в %20, и сервер с путями-префиксами ответил бы
 *  404 там, где каталог ждёт плейлист. */
void routeSomaFm(FakeSite &site, const QVector<QPair<QString, QString>> &channels)
{
    auto slug = [](const QString &name) {
        QString id = name.toLower();
        id.replace(QLatin1Char(' '), QLatin1Char('-'));
        return id;
    };

    QJsonArray list;
    for (const auto &ch : channels) {
        QJsonObject o;
        o[QStringLiteral("id")] = slug(ch.first);
        o[QStringLiteral("title")] = ch.first;
        o[QStringLiteral("genre")] = QStringLiteral("mix");
        QJsonArray pls;
        QJsonObject one;
        one[QStringLiteral("url")] =
            site.baseUrl() + QStringLiteral("/%1.pls").arg(slug(ch.first));
        pls.append(one);
        o[QStringLiteral("playlists")] = pls;
        list.append(o);
    }
    site.route(QStringLiteral("/channels.json"),
               QJsonDocument(QJsonObject{{QStringLiteral("channels"), list}})
                   .toJson(QJsonDocument::Compact));

    for (const auto &ch : channels) {
        const QByteArray body =
            QByteArrayLiteral("[playlist]\r\nFile1=")
            + ch.second.toUtf8()
            + QByteArrayLiteral("\r\nTitle1=") + ch.first.toUtf8()
            + QByteArrayLiteral("\r\nLength1=-1\r\nNumberOfEntries=1\r\nVersion=2\r\n");
        site.route(QStringLiteral("/%1.pls").arg(slug(ch.first)), body,
                   QByteArrayLiteral("audio/x-scpls"));
    }
}

/// Дамп Icecast YP: записи с listen_url и без него.
/** @brief Набор и порядок тегов — как в живом dir.xiph.org/yp.xml
 *         (`server_name`, `server_type`, `bitrate`, `samplerate`, `channels`,
 *         `listen_url`, `current_song`, `genre`, корень `directory`): фикстура,
 *         которая называет теги по-своему, проверяет только собственную
 *         фантазию.  Без адреса поток — зарегистрированный сервер, о котором
 *         ничего не известно, и в живом дампе таких 60 %.  Здесь их ровно две:
 *         «сколько выбросили» — то же число, что считает парсер. */
QByteArray ypXml(const QVector<QPair<QString, QString>> &stations, int emptyUrls = 2)
{
    QByteArray xml = QByteArrayLiteral("<?xml version=\"1.0\"?>\n<directory>\n");
    for (const auto &st : stations) {
        xml += "<entry><server_name>" + st.first.toUtf8()
             + "</server_name><server_type>audio/mpeg</server_type><bitrate>128"
             + "</bitrate><samplerate>44100</samplerate><channels>2</channels>"
             + "<listen_url>" + st.second.toUtf8()
             + "</listen_url><current_song></current_song><genre>mix</genre></entry>\n";
    }
    for (int i = 0; i < emptyUrls; ++i) {
        xml += "<entry><server_name>Silent " + QByteArray::number(i)
             + "</server_name><server_type>audio/mpeg</server_type><bitrate>128"
             + "</bitrate><samplerate>0</samplerate><channels>0</channels>"
             + "<listen_url></listen_url><current_song></current_song>"
             + "<genre>NULL</genre></entry>\n";
    }
    xml += "</directory>\n";
    return xml;
}

/** @brief Ждёт, пока браузер закончит поиск, и возвращает его снимок.
 *
 *  Концом считается момент, когда запрос обзавёлся идентификатором: он
 *  появляется в тот же миг, что и запись в базе.
 *
 *  Корень Online выбирается здесь, а не в тесте: Enter ищет в сети только
 *  под ним (и под узлом сохранённого запроса), вне его та же строка — локальный
 *  фильтр того, что уже в таблице. */
QVector<CachedStation> askAll(Harness &h, const QString &query,
                              int budgetMs = 12000)
{
    selectNode(h.ui, treeModel(h.ui)->index(0, StreamBrowserModel::kName));
    auto *line = lineAt(h.ui, 1);
    line->setText(query);
    Q_EMIT line->returnPressed();
    REQUIRE(waitUntil([&]() { return h.cache.searchIdFor(query) > 0; }, budgetMs));
    return h.cache.searchResults(h.cache.searchIdFor(query));
}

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
    CHECK(stationsShown(h.ui, 3));
    CHECK(h.server.requests() == 0);

    auto *query = lineAt(h.ui, 1);
    query->setText(QStringLiteral("lofi hip hop"));
    Q_EMIT query->returnPressed();

    INFO("доклады в статус: " << h.status.dump().toStdString());
    // Подпись «прошлый ответ» — признак того, что снимок подняли из базы. Её и
    // ждём: читалка асинхронная, и число строк само по себе не отличило бы
    // «подняли» от «ничего не сделали, оставили как было».
    CHECK(waitUntil([&]() {
        return h.status.contains(QStringLiteral("kept from the last update"));
    }, 5000));
    CHECK(h.server.requests() == 0);   // вся проба — один SELECT
    CHECK(h.ui.stationView()->model()->rowCount() == 3);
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
    CHECK(waitUntil([&]() {
        return h.status.contains(QStringLiteral("kept from the last update"));
    }, 5000));
    CHECK(h.server.requests() == asked);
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
    CHECK(stationsShown(h.ui, 2));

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
    CHECK(stationsShown(h.ui, 4));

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
 * Список станций читается вне GUI-потока, и пока читалка в пути, пользователь
 * успевает выбрать другой узел.  Ответ прежнего заказа обязан быть выброшен,
 * иначе таблица останется с узлом, которого на дереве уже нет.
 *
 * Первый снимок нарочно велик (20000 строк — около 58 мс чтения): только так
 * второй выбор попадает внутрь первого заказа, а не ставится после его ответа.
 * Между выборами нет ни одного витка цикла событий — заказ B должен быть отдан
 * раньше, чем вернулся A.
 */
TEST_CASE("сменили узел, пока читалка в пути — старый ответ в таблицу не попадает")
{
    Harness h(0);
    QStringList many;
    many.reserve(20000);
    for (int i = 0; i < 20000; ++i)
        many << QStringLiteral("Slow %1").arg(i);
    const int slow = seedSnapshot(h.ui, h.cache, QStringLiteral("slow"), many);
    const int quick = seedSnapshot(h.ui, h.cache, QStringLiteral("quick"),
                                   {QStringLiteral("One"), QStringLiteral("Two"),
                                    QStringLiteral("Three")});
    REQUIRE(slow > 0);
    REQUIRE(quick > 0);

    auto *tree = treeView(h.ui);
    auto *proxy = qobject_cast<QSortFilterProxyModel *>(tree->model());
    REQUIRE(proxy);
    const auto pick = [&](int id) {
        const QModelIndex src = treeModel(h.ui)->indexForSearchId(id);
        REQUIRE(src.isValid());
        const QModelIndex p = proxy->mapFromSource(src);
        REQUIRE(p.isValid());
        if (p.parent().isValid())
            tree->expand(p.parent());
        tree->setCurrentIndex(p);      // currentChanged → onFacetSelected — всё сразу
    };

    pick(slow);
    pick(quick);

    // Пик строк за время ожидания, а не только финальное число: запоздалый
    // ответ A попадает в таблицу независимо от того, успел ли он вернуться
    // раньше ответа B.  Порядок прихода тут не важен — важен сам факт, что
    // чужой снимок в таблице мелькнул.
    int peak = 0;
    const auto sample = [&]() {
        peak = qMax(peak, h.ui.stationView()->model()->rowCount());
        return h.ui.stationView()->model()->rowCount() == 3;
    };
    const bool settled = waitUntil(sample, 15000);
    // processEvents ничего не ждёт — он разбирает то, что уже в очереди, а
    // запоздалый ответ идёт десятки миллисекунд.  Поэтому хвост читается
    // фиксированным отрезком времени, а не «одним витком».
    QElapsedTimer tail;
    tail.start();
    while (tail.elapsed() < 1500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        sample();
    }

    // Чужой снимок считается по числу строк, а не по их именам: проба, которая
    // провалилась, как раз и показывает 20000 строк, и печать их списка —
    // мегабайты вывода и минуты работы вместо секунд.
    const int rows = h.ui.stationView()->model()->rowCount();
    int stolen = 0;
    for (int r = 0; r < rows; ++r) {
        if (h.ui.stationView()->model()->index(r, 0).data().toString()
                .startsWith(QStringLiteral("Slow")))
            ++stolen;
    }
    INFO("статус: " << statusLabel(h.ui)->text().toStdString());
    CHECK(settled);
    CHECK_MESSAGE(peak == 3, "пик строк в таблице: " << peak);
    CHECK_MESSAGE(rows == 3, "строк в таблице в конце: " << rows);
    CHECK_MESSAGE(stolen == 0, "строк чужого снимка в таблице: " << stolen);
    CHECK(statusLabel(h.ui)->text().contains(QStringLiteral("quick")));
}

/**
 * Три каталога отвечают на один запрос, и один и тот же адрес стоит во всех
 * трёх.  Проверок здесь две, и обе про то, чего не видно по одному каталогу:
 * что спросили каждого (а не одного, как было до интерфейса) и что дубль
 * адреса склеился в одну строку, а не размножился источниками.
 */
TEST_CASE("поиск идёт во все включённые каталоги и склеивает общий адрес в одну строку")
{
    Harness h(0);
    // YP по умолчанию выключен — дамп тяжёл; здесь проба именно про три
    // каталога, поэтому включаем всё, что есть в реестре.
    h.catalogs.setDisabled({});
    h.server.route(QStringLiteral("/json/stations/search"),
                   FakeSite::stationsJson({
                       {QStringLiteral("Station Shared"),
                        QStringLiteral("http://shared.test/stream")},
                       {QStringLiteral("Radio Only"),
                        QStringLiteral("http://radio.test/one")}}));

    FakeSite somafm;
    routeSomaFm(somafm, {{QStringLiteral("Deep Mix"),
                         QStringLiteral("http://shared.test/stream")},
                        {QStringLiteral("Soma Only"),
                         QStringLiteral("http://soma.test/one")}});
    SomaFmSource *soma = h.addCatalog<SomaFmSource>(QStringLiteral("somafm"));
    soma->setBaseUrl(somafm.baseUrl());

    FakeSite yp;
    // Две записи без listen_url — те самые 60 % дампа: в снимок они не выходят,
    // и «четыре строки» ниже значит ровно «четыре строки», а не «шесть».
    yp.route(QStringLiteral("/yp.xml"),
             ypXml({{QStringLiteral("Yp Shared"),
                     QStringLiteral("http://shared.test/stream")},
                    {QStringLiteral("Yp Only"),
                     QStringLiteral("http://yp.test/one")}}));
    IcecastYpSource *ypSrc = h.addCatalog<IcecastYpSource>(QStringLiteral("yp"));
    ypSrc->setBaseUrl(yp.baseUrl());

    const QVector<CachedStation> rows = askAll(h, QStringLiteral("mix"));

    QSet<QString> urls;
    QStringList services;
    for (const CachedStation &s : rows) {
        urls.insert(s.url);
        if (!services.contains(s.source))
            services << s.source;
    }
    INFO("строк: " << rows.size() << "; адресов: " << urls.size()
                   << "; источников: " << services.join(QStringLiteral(", ")).toStdString());
    CHECK(rows.size() == 4);
    CHECK(urls.size() == 4);      // общий адрес — одна строка, не три
    CHECK(services.contains(QString::fromLatin1(kServiceRadioBrowser)));
    CHECK(services.contains(QString::fromLatin1(kServiceSomaFm)));
    CHECK(services.contains(QString::fromLatin1(kServiceIcecastYp)));
    // Каждый каталог спросили один раз: поиск не перебирает источники заново.
    CHECK(h.server.requests() == 1);
    CHECK(somafm.requests() >= 1);   // индекс + плейлисты
    CHECK(yp.requests() == 1);
}

TEST_CASE("выключенный каталог не спрашивают")
{
    Harness h(2);
    FakeSite somafm;
    routeSomaFm(somafm, {{QStringLiteral("Deep Mix"),
                         QStringLiteral("http://soma.test/one")}});
    SomaFmSource *soma = h.addCatalog<SomaFmSource>(QStringLiteral("somafm"));
    soma->setBaseUrl(somafm.baseUrl());
    h.catalogs.setDisabled({QString::fromLatin1(kServiceSomaFm)});

    const QVector<CachedStation> rows = askAll(h, QStringLiteral("mix"));

    CHECK(somafm.requests() == 0);   // выключенный не получил ни одного запроса
    CHECK_FALSE(rows.isEmpty());
    for (const CachedStation &s : rows)
        CHECK(s.source == QString::fromLatin1(kServiceRadioBrowser));
}

TEST_CASE("один каталог лёг, другой ответил — снимок пишется")
{
    Harness h(3);
    SomaFmSource *soma = h.addCatalog<SomaFmSource>(QStringLiteral("somafm"));
    soma->setBaseUrl(QStringLiteral("http://127.0.0.1:1"));   // порт, где никто не слушает

    const QVector<CachedStation> rows = askAll(h, QStringLiteral("station"));

    // Отказ одного источника не обнуляет ответ другого: было бы наоборот, один
    // легший каталог перечеркивал бы всю вкладку.
    CHECK(rows.size() == 3);
    CHECK(h.ui.stationView()->model()->rowCount() == 3);
}

TEST_CASE("все каталоги выключены — «нечего спрашивать», и ни одного запроса")
{
    Harness h(3);
    h.catalogs.setDisabled({QString::fromLatin1(kServiceRadioBrowser)});

    // Тот же корень Online, что и в askAll: без него Enter — локальный фильтр.
    selectNode(h.ui, treeModel(h.ui)->index(0, StreamBrowserModel::kName));
    auto *line = lineAt(h.ui, 1);
    line->setText(QStringLiteral("station"));
    Q_EMIT line->returnPressed();
    QCoreApplication::processEvents();

    CHECK(h.server.requests() == 0);
    INFO("строка состояния: " << statusLabel(h.ui)->text().toStdString());
    CHECK(statusLabel(h.ui)->text().contains(
        QStringLiteral("No online catalog is switched on")));
    CHECK(h.cache.searchIdFor(QStringLiteral("station")) == 0);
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
