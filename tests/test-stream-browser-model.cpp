/**
 * @file test-stream-browser-model.cpp
 * @brief Как дерево красит онлайн-ветку и когда считает сохранённый запрос устаревшим.
 *
 * Иконки проверяются ровно настолько, насколько их можно проверить без живой
 * темы оформления: fromTheme в тестовой среде отдаёт пустой QIcon, так что
 * замеряем не «картинка нарисовалась», а «роль заполнена» — иначе пустой QVariant
 * от удалённой ветки switch'а прошёл бы незамеченным.
 *
 * Возраст сохранённого запроса сдвигается тем же datetime('now'), что пишет его
 * saveSearch, поэтому граница меряется по UTC, а не по местному времени машины:
 * западнее UTC локальное сравнение показало бы «свежо» там, где должно быть
 * «серо», восточнее — наоборот.
 */

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "streams/stream-browser-model.h"
#include "streams/stream-cache.h"
#include "streams/stream-constants.h"

#include <QApplication>
#include <QBrush>
#include <QColor>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QIcon>
#include <QPalette>
#include <QTemporaryDir>

#include <sqlite3.h>

namespace {

/// Прогон одного SQL-запроса мимо кэша — чтобы сдвинуть updated_at в прошлое.
bool runSql(const QString &path, const QString &sql)
{
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(path.toUtf8().constData(), &db, SQLITE_OPEN_READWRITE,
                        nullptr) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        return false;
    }
    const bool ok = sqlite3_exec(db, sql.toUtf8().constData(), nullptr, nullptr,
                                 nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok;
}

/// Откатывает updated_at сохранённого запроса на @p hours часов назад по UTC.
bool backdate(const QString &dbPath, int searchId, int hours)
{
    return runSql(dbPath,
                  QStringLiteral("UPDATE searches SET updated_at = "
                                 "datetime('now','-%1 hours') WHERE id = %2")
                      .arg(hours)
                      .arg(searchId));
}

/// Цвет строки узла; невалидный QVariant (узел красить не надо) — как пустой QColor.
QColor foreOf(const StreamBrowserModel &model, const QModelIndex &node)
{
    const QVariant v = model.data(node, Qt::ForegroundRole);
    return v.isValid() ? v.value<QBrush>().color() : QColor();
}

} // namespace

TEST_CASE("Saved search: fresh is not stale, and the threshold is the threshold") {
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString dbPath = tmp.path() + QStringLiteral("/model.db");

    StreamCache cache;
    REQUIRE(cache.open(dbPath));

    CachedStation row;
    row.stationuuid = QStringLiteral("api-uuid-1");
    row.name = QStringLiteral("Lofi FM");
    row.url = QStringLiteral("http://example.test/lofi");
    const QVector<CachedStation> results = {row};
    const auto id = cache.saveSearch(QStringLiteral("lofi hip hop"),
                                     QStringLiteral("all"), results);
    REQUIRE(id.has_value());

    INFO("смещение пояса машины, ч: "
         << QDateTime::currentDateTime().offsetFromUtc() / 3600);

    StreamBrowserModel model(&cache);

    // Wait for the async build to complete
    {
        QElapsedTimer timer;
        timer.start();
        while (!model.indexForSearchId(*id).isValid() && timer.elapsed() < 10000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }

    const QModelIndex node = model.indexForSearchId(*id);
    REQUIRE(node.isValid());

    CHECK(model.data(node, Qt::ToolTipRole).toString()
              .contains(QStringLiteral("lofi hip hop")));
    CHECK_FALSE(model.data(node, Qt::ToolTipRole).toString()
                    .contains(QStringLiteral("not refreshed")));
    CHECK(foreOf(model, node) == qApp->palette().color(QPalette::Link));
    CHECK(model.data(node, Qt::DecorationRole).canConvert<QIcon>());

    // Час до порога — ещё не устарело.
    REQUIRE(backdate(dbPath, *id, kStreamSearchStaleHours - 1));
    model.reloadSearches();
    // Wait for the async reload to complete
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    const QModelIndex justUnder = model.indexForSearchId(*id);
    REQUIRE(justUnder.isValid());
    CHECK_FALSE(model.data(justUnder, Qt::ToolTipRole).toString()
                    .contains(QStringLiteral("not refreshed")));
    CHECK(foreOf(model, justUnder) == qApp->palette().color(QPalette::Link));

    // Час после порога — серое, и подсказка говорит почему.
    REQUIRE(backdate(dbPath, *id, kStreamSearchStaleHours + 1));
    model.reloadSearches();
    // Wait for the async reload to complete
    {
        QElapsedTimer timer;
        timer.start();
        while (timer.elapsed() < 5000)
            QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    }
    const QModelIndex justOver = model.indexForSearchId(*id);
    REQUIRE(justOver.isValid());
    INFO("цвета палитры, на которых держатся проверки выше: link="
         << qApp->palette().color(QPalette::Link).name().toStdString()
         << " disabled="
         << qApp->palette().color(QPalette::Disabled, QPalette::Text).name().toStdString()
         << "; если они совпали, сравнение цвета ничего не утверждает");
    CHECK(model.data(justOver, Qt::ToolTipRole).toString()
              .contains(QStringLiteral("not refreshed for over %1 hours")
                            .arg(kStreamSearchStaleHours)));
    CHECK(foreOf(model, justOver)
          == qApp->palette().color(QPalette::Disabled, QPalette::Text));
}

TEST_CASE("Online root is tinted, facet roots are left to the theme") {
    // Кэш не открыт — значит, в дереве одни корни и красить больше нечего.
    StreamCache cache;
    StreamBrowserModel model(&cache);

    const QModelIndex online = model.index(0, StreamBrowserModel::kName);
    REQUIRE(online.isValid());
    CHECK(model.data(online, Qt::DisplayRole).toString() == QStringLiteral("Online"));
    CHECK(foreOf(model, online) == qApp->palette().color(QPalette::Link));
    CHECK(model.data(online, Qt::DecorationRole).canConvert<QIcon>());

    for (int row = 1; row < 4; ++row) {
        INFO("граневой корень в строке " << row);
        const QModelIndex root = model.index(row, StreamBrowserModel::kName);
        REQUIRE(root.isValid());
        CHECK_FALSE(model.data(root, Qt::ForegroundRole).isValid());
    }

    // Счётчик станций — вторая колонка: ни цвета, ни иконки на ней нет.
    const QModelIndex count = model.index(0, StreamBrowserModel::kStationCount);
    CHECK_FALSE(model.data(count, Qt::ForegroundRole).isValid());
    CHECK_FALSE(model.data(count, Qt::DecorationRole).isValid());
}

int main(int argc, char *argv[])
{
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    return ctx.run();
}
