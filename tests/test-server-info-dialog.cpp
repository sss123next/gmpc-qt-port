#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-server-info-dialog.cpp
 * @brief Тесты окна «Server Information»: снимок сервера, возможности соединения,
 *        таблица времени по тегам и правила её наполнения.
 *
 * Сервер в юнит-кейсах не нужен: ServerInfoLoader подменён наследником с готовыми
 * ответами (запросы виртуальны ровно для этого). Подстава отвечает не сразу, а следующим
 * оборотом цикла событий: живой worker читает в своём потоке, и синхронная подстава
 * проверяла бы порядок «запрос → ответ», которого в природе не бывает. Отсюда и
 * waitUntil() вместо прямых проверок. *
 * Отдельно проверяется то, из-за чего секция и сломалась: таблица обязана наполняться
 * при открытии окна, а не только после первого `idle database`. Живой кейс включается
 * GMPC_QT_TEST_MPD и проверяет, что настоящие `stats`/`decoders`/`count group`
 * разбираются слоем mpdread.
 */

#include <algorithm>

#include <QApplication>
#include <QComboBox>
#include <QDateTime>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHeaderView>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QTableWidget>

#include "core/connection.h"
#include "core/mpd-commands.h"
#include "core/mpd-server-reads.h"
#include "core/server-info-loader.h"
#include "gui/server-info-dialog.h"

namespace {

/// Крутит событийный цикл, пока не наступит @p pred либо не пройдёт @p timeoutMs.
template <typename Predicate>
bool waitUntil(Predicate &&pred, int timeoutMs = 2000)
{
    QElapsedTimer timer;
    timer.start();
    while (!pred() && timer.elapsed() < timeoutMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
    return pred();
}

/// Загрузчик с подставными ответами: ни одного обращения к сети, но с отложенным
/// ответом — окно обязано вести себя одинаково, приходит ответ сейчас или через секунду.
class FakeLoader final : public ServerInfoLoader {
public:
    FakeLoader()
    {
        snapshot.tags = {MPD_TAG_ARTIST, MPD_TAG_ALBUM};
        snapshot.tag = MPD_TAG_ARTIST;
        snapshot.stats.version = QStringLiteral("0.26.0");
        snapshot.partition = QStringLiteral("default");
        snapshot.partitions = {QStringLiteral("default")};
        rows = {TagGroupStat{QStringLiteral("Alpha"), 10, 600},
                TagGroupStat{QStringLiteral("Beta"), 2, 60}};
    }

    quint64 reload(enum mpd_tag_type tag) override
    {
        ++reloadCalls;
        lastRequestedTag = tag;
        Job job = capture();
        job.withSnapshot = true;
        job.snapshot = snapshot;
        // Тег таблицы разрешает исполнитель, а не заказчик: так же делает worker.
        job.snapshot.tag = resolve(tag);
        return post(job);
    }

    quint64 reloadTag(enum mpd_tag_type tag) override
    {
        ++reloadTagCalls;
        lastRequestedTag = tag;
        Job job = capture();
        job.withSnapshot = false;
        return post(job);
    }

    /// Раздать накопленные ответы, пропустив отменённые — ровно как живой worker.
    void answer()
    {
        for (const Job &job : jobs_) {
            if (isStale(job.id))
                continue;   // запрос отменили (или заменили новым): ответа не было

            if (job.withSnapshot)
                emit snapshotReady(job.id, job.snapshot, QString());

            if (job.rows.isEmpty()) {
                emit tagRows(job.id, QVector<TagGroupStat>{}, true, job.error);
                continue;
            }
            emit tagProgress(job.id, job.rows.size());
            for (int from = 0; from < job.rows.size(); from += batchSize) {
                const bool last = from + batchSize >= job.rows.size();
                // Отказ бывает только у последней реплики: раньше строки шли бы в
                // таблицу, которой не должно существовать.
                emit tagRows(job.id, job.rows.mid(from, batchSize), last,
                             last ? job.error : QString());
            }
        }
        jobs_.clear();
    }

    /// Сервер, который не может открыться: ни номера запроса, ни ответа.
    bool usable = true;
    /// false — отвечать вручную (answer()): нужно, чтобы запрос висел в полёте.
    bool autoAnswer = true;
    /// Строк в одной порции: у живого worker'а 400, здесь — чтобы резать наглядно.
    int batchSize = 400;

    ServerInfoSnapshot snapshot;
    QVector<TagGroupStat> rows;
    QString error;                    ///< что положить в отказ вместо таблицы

    int reloadCalls = 0;
    int reloadTagCalls = 0;
    quint64 lastId = 0;
    enum mpd_tag_type lastRequestedTag = MPD_TAG_UNKNOWN;

private:
    struct Job {
        quint64 id = 0;
        bool withSnapshot = false;
        ServerInfoSnapshot snapshot;
        QVector<TagGroupStat> rows;   ///< снимок на момент запроса, как у живого чтения
        QString error;
    };

    [[nodiscard]] enum mpd_tag_type resolve(enum mpd_tag_type wanted) const
    {
        if (snapshot.tags.isEmpty())
            return MPD_TAG_UNKNOWN;
        return snapshot.tags.contains(wanted) ? wanted : snapshot.tags.first();
    }

    [[nodiscard]] Job capture() const
    {
        Job job;
        job.rows = rows;
        job.error = error;
        return job;
    }

    quint64 post(const Job &ready)
    {
        if (!usable)
            return 0;

        Job job = ready;
        job.id = beginRequest();
        lastId = job.id;
        jobs_ << job;
        if (autoAnswer) {
            // Ответ — следующая итерация цикла событий, не этот вызов.
            QMetaObject::invokeMethod(this, [this] { answer(); }, Qt::QueuedConnection);
        }
        return job.id;
    }

    QVector<Job> jobs_;
};

QLabel *label(ServerInfoDialog &dlg, const char *name)
{
    auto *found = dlg.findChild<QLabel *>(QString::fromLatin1(name));
    REQUIRE(found != nullptr);
    return found;
}

QLabel *labelOrNull(ServerInfoDialog &dlg, const char *name)
{
    return dlg.findChild<QLabel *>(QString::fromLatin1(name));
}

QTableWidget *table(ServerInfoDialog &dlg)
{
    auto *found = dlg.findChild<QTableWidget *>(QStringLiteral("statsTable"));
    REQUIRE(found != nullptr);
    return found;
}

QComboBox *combo(ServerInfoDialog &dlg)
{
    auto *found = dlg.findChild<QComboBox *>(QStringLiteral("tagCombo"));
    REQUIRE(found != nullptr);
    return found;
}

QPushButton *refreshButton(ServerInfoDialog &dlg)
{
    auto *found = dlg.findChild<QPushButton *>(QStringLiteral("refreshButton"));
    REQUIRE(found != nullptr);
    return found;
}

/// Дождаться, пока окно примет все отложенные ответы.
void settled(ServerInfoDialog &dlg, int rows)
{
    if (!waitUntil([&] { return table(dlg)->rowCount() == rows; })) {
        QLabel *hint = labelOrNull(dlg, "scanHint");
        MESSAGE("в таблице " << table(dlg)->rowCount() << " строк вместо " << rows
                             << ", подпись: «"
                             << (hint ? hint->text().toStdString() : std::string("<нет>")
                             ) << "»");
    }
    REQUIRE(table(dlg)->rowCount() == rows);
    REQUIRE(waitUntil([&] { return refreshButton(dlg)->isEnabled(); }));
}

} // namespace

TEST_CASE("подпись времени опускает нулевые компоненты и не врёт про ноль")
{
    CHECK_EQ(formatSpan(0), QStringLiteral("0 s"));
    CHECK_EQ(formatSpan(45), QStringLiteral("45 s"));
    CHECK_EQ(formatSpan(125), QStringLiteral("2 m 5 s"));
    // Ровный час — без «0 s» на хвосте: подпись должна читаться как есть.
    CHECK_EQ(formatSpan(3600), QStringLiteral("1 h"));
    CHECK_EQ(formatSpan(90061), QStringLiteral("1 d 1 h 1 m 1 s"));
}

TEST_CASE("таблица статистики: избыток ширины у «Value», последнее — по тексту")
{
    ServerInfoDialog dlg(nullptr);
    auto *header = table(dlg)->horizontalHeader();

    // Включённый по умолчанию `stretchLastSection` отдавал половину избытка
    // «Share»: 397 px вместо 78 по её же ResizeToContents, и `resizeSection` её
    // не брал — столбец выглядел неубираемым. Заполнять обязан один «Value».
    CHECK_FALSE(header->stretchLastSection());
    CHECK_EQ(header->sectionResizeMode(0), QHeaderView::Stretch);
    CHECK_EQ(header->sectionResizeMode(2), QHeaderView::ResizeToContents);
}

TEST_CASE("снимок сервера заполняет все поля окна")
{
    ServerInfoDialog dlg(nullptr);

    ServerInfoSnapshot snap;
    snap.stats.version       = QStringLiteral("0.25.6");
    snap.stats.uptimeSec     = 125;
    snap.stats.playtimeSec   = 3600;
    snap.stats.dbPlaytimeSec = 90061;
    snap.stats.artists       = 7;
    snap.stats.albums        = 9;
    snap.stats.songs         = 42;
    dlg.applySnapshot(0, snap, QString());

    CHECK_EQ(label(dlg, "version")->text(), QStringLiteral("0.25.6"));
    CHECK_EQ(label(dlg, "uptime")->text(), QStringLiteral("2 m 5 s"));
    CHECK_EQ(label(dlg, "playtime")->text(), QStringLiteral("1 h"));
    CHECK_EQ(label(dlg, "dbPlaytime")->text(), QStringLiteral("1 d 1 h 1 m 1 s"));
    CHECK_EQ(label(dlg, "artists")->text(), QStringLiteral("7"));
    CHECK_EQ(label(dlg, "albums")->text(), QStringLiteral("9"));
    CHECK_EQ(label(dlg, "songs")->text(), QStringLiteral("42"));
    // Схем нет — пишем «N/A», а не пустую строку: так делал оригинал.
    CHECK_EQ(label(dlg, "urlHandlers")->text(), QStringLiteral("N/A"));
    CHECK(label(dlg, "hintLabel")->text().isEmpty());

    snap.stats.urlHandlers = {QStringLiteral("http://"), QStringLiteral("https://")};
    dlg.applySnapshot(0, snap, QString());
    CHECK_EQ(label(dlg, "urlHandlers")->text(), QStringLiteral("http://, https://"));
}

TEST_CASE("ответ чужого запроса окно выбрасывает целиком")
{
    // Номера запросов — единственное, чем ответ отличается от ответа прежнего
    // перечитывания: молча принять его значило бы наложить старые числа на новые.
    ServerInfoDialog dlg(nullptr);

    ServerInfoSnapshot snap;
    snap.stats.version = QStringLiteral("0.25.6");
    dlg.applySnapshot(17, snap, QStringLiteral("stale"));

    CHECK(label(dlg, "version")->text().isEmpty());
    CHECK(label(dlg, "hintLabel")->text().isEmpty());
}

TEST_CASE("время последней переиндексации: нет данных — нет и даты")
{
    ServerInfoDialog dlg(nullptr);

    ServerInfoSnapshot snap;
    dlg.applySnapshot(0, snap, QString());
    CHECK_EQ(label(dlg, "lastScan")->text(), QStringLiteral("N/A"));

    // `db_update` приходит unix-временем: окно обязано показать момент, а не сырые секунды.
    snap.stats.dbUpdatedSec = QDateTime::currentSecsSinceEpoch() - 3600;
    dlg.applySnapshot(0, snap, QString());
    CHECK_NE(label(dlg, "lastScan")->text(), QStringLiteral("N/A"));
    // Время обязано быть: «переиндексировано 29.11» сегодня утром ни о чём не говорит.
    CHECK(label(dlg, "lastScan")->text().contains(QLatin1Char(':')));
    CHECK(label(dlg, "lastScan")->toolTip().contains(QStringLiteral("ago")));
}

TEST_CASE("без соединения окно говорит об этом и очищает значения")
{
    ServerInfoDialog dlg(nullptr);

    ServerInfoSnapshot snap;
    snap.stats.version = QStringLiteral("0.25.6");
    snap.stats.songs   = 3;
    dlg.applySnapshot(0, snap, QString());
    CHECK_FALSE(label(dlg, "songs")->text().isEmpty());

    dlg.showDisconnected();

    CHECK_EQ(label(dlg, "hintLabel")->text(), QStringLiteral("Not connected"));
    CHECK(label(dlg, "version")->text().isEmpty());
    CHECK(label(dlg, "songs")->text().isEmpty());
    CHECK(label(dlg, "decoders")->text().isEmpty());
    CHECK_EQ(combo(dlg)->count(), 0);
    CHECK_EQ(table(dlg)->rowCount(), 0);
    // Загрузка не должна оставаться включённой: кнопка обязана слушаться.
    CHECK(refreshButton(dlg)->isEnabled());
}

TEST_CASE("адрес сервера не задан — заглушка вместо зависшей загрузки")
{
    FakeLoader loader;
    loader.usable = false;
    ServerInfoDialog dlg(&loader);

    CHECK_EQ(label(dlg, "hintLabel")->text(), QStringLiteral("Not connected"));
    CHECK_EQ(loader.reloadCalls, 1);
    CHECK_EQ(table(dlg)->rowCount(), 0);
    CHECK(refreshButton(dlg)->isEnabled());
}

TEST_CASE("окно читает сервер само при открытии — прежняя поломка")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);

    // До починки конструктор звал только `stats`, а таблица наполнялась из метода,
    // который никто не вызывал: секция жила пустой до первого `idle database`.
    CHECK_EQ(loader.reloadCalls, 1);
    settled(dlg, 2);

    // Списка тегов у окна на открытии нет — оно просит «первый доступный», а разрешает
    // его исполнитель по `tagtypes`.
    CHECK_EQ(loader.lastRequestedTag, MPD_TAG_UNKNOWN);
    REQUIRE_EQ(combo(dlg)->count(), 2);
    CHECK_EQ(combo(dlg)->itemText(0), QStringLiteral("Artist"));
    CHECK_EQ(combo(dlg)->itemText(1), QStringLiteral("Album"));
    CHECK_EQ(combo(dlg)->currentText(), QStringLiteral("Artist"));
    CHECK_EQ(label(dlg, "tagTypes")->text(), QStringLiteral("2 type(s)"));
}

TEST_CASE("кнопка Refresh перечитывает сервер, смена тега — только таблицу")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    const int reloadBefore = loader.reloadCalls;
    refreshButton(dlg)->click();
    REQUIRE(waitUntil([&] { return loader.reloadCalls > reloadBefore; }));
    settled(dlg, 2);

    // Выбор тега не должен тянуть за собой снимок сервера с его редкими командами.
    const int snapshots = loader.reloadCalls;
    combo(dlg)->setCurrentIndex(1);
    REQUIRE(waitUntil([&] { return loader.reloadTagCalls == 1; }));
    settled(dlg, 2);
    CHECK_EQ(loader.reloadCalls, snapshots);
    CHECK_EQ(loader.lastRequestedTag, MPD_TAG_ALBUM);
    CHECK_EQ(combo(dlg)->currentIndex(), 1);   // снимок не приходил — список не перестроен
}

TEST_CASE("выбранный тег переживает перечитывание, а исчезнувший заменяется")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    combo(dlg)->setCurrentIndex(1);
    refreshButton(dlg)->click();
    settled(dlg, 2);
    CHECK_EQ(combo(dlg)->currentIndex(), 1);
    CHECK_EQ(loader.lastRequestedTag, MPD_TAG_ALBUM);

    // Сервер перестал объявлять Album (другое соединение, disabled tag types): окно
    // обязано взять первый доступный, а не стоять с пустой таблицей под мёртвым тегом.
    loader.snapshot.tags = {MPD_TAG_ARTIST};
    refreshButton(dlg)->click();
    settled(dlg, 2);
    REQUIRE_EQ(combo(dlg)->count(), 1);
    CHECK_EQ(combo(dlg)->currentIndex(), 0);
    CHECK_EQ(combo(dlg)->currentText(), QStringLiteral("Artist"));
    CHECK_EQ(loader.lastRequestedTag, MPD_TAG_ALBUM);   // запросило-то окно прежний тег
}

TEST_CASE("секция Connection: декодеры, форматы, права, партиции")
{
    FakeLoader loader;
    loader.snapshot.decoders = {
        {QStringLiteral("mad"), {QStringLiteral("mp3"), QStringLiteral("mp2")}, {}},
        {QStringLiteral("oggflac"), {QStringLiteral("ogg"), QStringLiteral("flac"),
                                     QStringLiteral("mp3")}, {}},
    };
    loader.snapshot.allowedCommands = {QStringLiteral("status"), QStringLiteral("stats"),
                                       QStringLiteral("play")};
    loader.snapshot.restrictedCommands = {QStringLiteral("kill")};
    loader.snapshot.partitions = {QStringLiteral("default"), QStringLiteral("studio")};
    loader.snapshot.partition = QStringLiteral("default");
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    CHECK_EQ(label(dlg, "decoders")->text(), QStringLiteral("2 plugin(s)"));
    // «mp3» декодируют оба плагина — в списке форматов он обязан стоять один раз.
    CHECK_EQ(label(dlg, "formats")->text(), QStringLiteral("4 format(s)"));
    CHECK(label(dlg, "formats")->toolTip().contains(QStringLiteral("flac")));

    CHECK_EQ(label(dlg, "commands")->text(), QStringLiteral("3 allowed · 1 forbidden"));
    CHECK(label(dlg, "commands")->toolTip().contains(QStringLiteral("kill")));

    CHECK_EQ(label(dlg, "partition")->text(), QStringLiteral("default (of 2 partitions)"));
}

TEST_CASE("сервер без деления на отделы не подписывает «of 1 partitions»")
{
    FakeLoader loader;
    loader.snapshot.decoders = {
        {QStringLiteral("mad"), {QStringLiteral("mp3")}, {}},
    };
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    CHECK_EQ(label(dlg, "partition")->text(), QStringLiteral("default"));
}

TEST_CASE("сервер без возможностей не оставляет пустых строк")
{
    FakeLoader loader;
    loader.snapshot.decoders.clear();
    loader.snapshot.allowedCommands.clear();
    loader.snapshot.restrictedCommands.clear();
    loader.snapshot.partitions.clear();
    loader.snapshot.partition.clear();
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    CHECK_EQ(label(dlg, "decoders")->text(), QStringLiteral("N/A"));
    CHECK_EQ(label(dlg, "formats")->text(), QStringLiteral("N/A"));
    CHECK_EQ(label(dlg, "partition")->text(), QStringLiteral("N/A"));
}

TEST_CASE("строки таблицы сортируются по времени убывания, равные не прыгают")
{
    QVector<TagGroupStat> rows{
        {QStringLiteral("A"), 1, 60},
        {QStringLiteral("B"), 1, 600},
        {QStringLiteral("C"), 1, 60},
    };

    ServerInfoLoader::sortRows(rows);

    REQUIRE_EQ(rows.size(), 3);
    CHECK_EQ(rows[0].value, QStringLiteral("B"));
    // A и C равны: устойчивая сортировка обязана сохранить порядок сервера (алфавит).
    CHECK_EQ(rows[1].value, QStringLiteral("A"));
    CHECK_EQ(rows[2].value, QStringLiteral("C"));
}

TEST_CASE("таблица по тегам: порядок строк, доля от максимума, подпись")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    auto *tbl = table(dlg);
    REQUIRE_EQ(tbl->rowCount(), 2);
    CHECK_EQ(tbl->item(0, 0)->text(), QStringLiteral("Alpha"));
    CHECK_EQ(tbl->item(1, 0)->text(), QStringLiteral("Beta"));

    // Доля считается от самого длинного значения: у Alpha это все сто процентов.
    CHECK_EQ(tbl->item(0, 2)->text(), QStringLiteral("100 %"));
    CHECK_EQ(tbl->item(1, 2)->text(), QStringLiteral("10 %"));
    // Число трэков живёт в подсказке — в таблице для него колонки нет.
    CHECK_EQ(tbl->item(0, 0)->toolTip(), QStringLiteral("10 track(s)"));
    // Сортировка по колонке включена, и время сортируется как число, а не как «10 h» против «9 h».
    CHECK(tbl->isSortingEnabled());
    CHECK_EQ(tbl->item(0, 1)->data(Qt::UserRole).toULongLong(), 600ull);

    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("2 value(s), longest first"));
}

TEST_CASE("сортировка по колонке сравнивает числа, а не подписи «9 h» против «10 h»")
{
    FakeLoader loader;
    loader.rows = {
        TagGroupStat{QStringLiteral("day"), 1, 86400},      // «1 d»
        TagGroupStat{QStringLiteral("ten"), 1, 36000},      // «10 h»
        TagGroupStat{QStringLiteral("nine"), 1, 32400},     // «9 h»
        TagGroupStat{QStringLiteral("hour"), 1, 3600},      // «1 h»
    };
    ServerInfoDialog dlg(&loader);
    settled(dlg, 4);

    auto *tbl = table(dlg);
    tbl->sortItems(1, Qt::AscendingOrder);
    QStringList order;
    for (int i = 0; i < tbl->rowCount(); ++i)
        order << tbl->item(i, 0)->text();
    // По тексту было бы «day, ten, nine, hour» — то есть ровно навыворот: QTableWidget
    // сравнивает DisplayRole, и подписи «1 d»/«10 h»/«9 h» идут по алфавиту.
    CHECK_EQ(order.join(QLatin1Char(' ')), QStringLiteral("hour nine ten day"));

    tbl->sortItems(2, Qt::DescendingOrder);
    order.clear();
    for (int i = 0; i < tbl->rowCount(); ++i)
        order << tbl->item(i, 0)->text();
    CHECK_EQ(order.join(QLatin1Char(' ')), QStringLiteral("day ten nine hour"));
}

TEST_CASE("пустое значение тега подписывается, а не остаётся пустой строкой")
{
    FakeLoader loader;
    loader.rows = {TagGroupStat{QString(), 5, 300}, TagGroupStat{QStringLiteral("Alpha"), 1, 600}};
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    // Файлы без тега — легальная группа `count group`; без подписи она выглядит багом.
    auto *tbl = table(dlg);
    REQUIRE_EQ(tbl->rowCount(), 2);
    CHECK_EQ(tbl->item(0, 0)->text(), QStringLiteral("Alpha"));
    CHECK_EQ(tbl->item(1, 0)->text(), QStringLiteral("(no value)"));
}

TEST_CASE("все значения тега дописываются порциями — потолка у таблицы нет")
{
    FakeLoader loader;
    loader.batchSize = 400;
    loader.rows.clear();
    // Исполнитель уже отсортировал ответ по убыванию времени — так его приносит worker.
    for (int i = 0; i < 1000; ++i)
        loader.rows << TagGroupStat{QString::number(i), 1, static_cast<quint64>(1000 - i)};

    ServerInfoDialog dlg(&loader);
    settled(dlg, 1000);

    // Прежний потолок резал вывод на 500 строках: «показать все» было нельзя, а
    // пагинации сервер не даёт (`count` не умеет ни `window`, ни `sort`).
    auto *tbl = table(dlg);
    REQUIRE_EQ(tbl->rowCount(), 1000);
    CHECK_EQ(tbl->item(0, 0)->text(), QStringLiteral("0"));
    CHECK_EQ(tbl->item(999, 0)->text(), QStringLiteral("999"));
    CHECK_EQ(tbl->item(0, 2)->text(), QStringLiteral("100 %"));
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("1000 value(s), longest first"));
    CHECK(refreshButton(dlg)->isEnabled());
}

TEST_CASE("ответ отменённого запроса в таблицу не попадает")
{
    FakeLoader loader;
    loader.rows = {TagGroupStat{QStringLiteral("Alpha"), 1, 600}};
    ServerInfoDialog dlg(&loader);
    settled(dlg, 1);                          // первый ответ принят, кнопка снова активна

    loader.autoAnswer = false;                // второй запрос должен повиснуть в полёте
    loader.rows = {TagGroupStat{QStringLiteral("Beta"), 1, 700},
                   TagGroupStat{QStringLiteral("Gamma"), 1, 100}};
    const quint64 stale = loader.lastId;
    refreshButton(dlg)->click();              // отменяет прежний запрос

    // Запоздалый ответ прежнего запроса: таблица к этому моменту очищена новой
    // загрузкой, и чужая строка не имеет права в неё вернуться.
    loader.tagRows(stale, {TagGroupStat{QStringLiteral("Ghost"), 1, 900}}, true, QString());
    CHECK_EQ(table(dlg)->rowCount(), 0);
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("Loading…"));

    loader.answer();
    settled(dlg, 2);
    auto *tbl = table(dlg);
    CHECK_EQ(tbl->item(0, 0)->text(), QStringLiteral("Beta"));
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("2 value(s), longest first"));
}

TEST_CASE("прогресс чтения подписывается, чужой прогресс игнорируется")
{
    FakeLoader loader;
    loader.autoAnswer = false;
    loader.rows = {TagGroupStat{QStringLiteral("Alpha"), 10, 600}};
    ServerInfoDialog dlg(&loader);

    // Пока worker читает и сортирует, наружу ходит только счётчик: алфавитный порядок
    // сервера окно показало бы как готовую таблицу «longest first».
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("Loading…"));
    CHECK_NE(loader.lastId, 0u);
    dlg.showTagProgress(loader.lastId, 2000);
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("Read 2000 values…"));

    dlg.showTagProgress(loader.lastId + 1, 5);   // ответ прежнего запроса
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("Read 2000 values…"));

    // Он же обязан пройти, когда таблица принята: загрузка кончена, счётчик не нужен.
    loader.answer();
    settled(dlg, 1);
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("1 value(s), longest first"));
}

TEST_CASE("отказ сервера: причина в окне, кнопка снова слушается")
{
    FakeLoader loader;
    loader.rows.clear();
    loader.error = QStringLiteral("ACK [5@0] {} unknown command \"count\"");
    ServerInfoDialog dlg(&loader);
    settled(dlg, 0);

    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("No values"));
    // Слова сервера, а не наша догадка: их переносят в баг-репорт.
    CHECK_EQ(label(dlg, "hintLabel")->text(), loader.error);
    // Снимок сервера при этом пришёл — показывать «нет соединения» не за чем.
    CHECK_EQ(label(dlg, "version")->text(), QStringLiteral("0.26.0"));
}

TEST_CASE("ни тегов, ни значений — окно не выдумывает строки")
{
    FakeLoader noTags;
    noTags.snapshot.tags.clear();
    noTags.rows.clear();
    ServerInfoDialog dlg(&noTags);
    settled(dlg, 0);

    CHECK_EQ(label(dlg, "tagTypes")->text(), QStringLiteral("N/A"));
    CHECK_EQ(combo(dlg)->count(), 0);
    CHECK_EQ(label(dlg, "scanHint")->text(), QStringLiteral("No values"));

    FakeLoader noValues;
    noValues.rows.clear();
    ServerInfoDialog dlg2(&noValues);
    settled(dlg2, 0);
    CHECK_EQ(table(dlg2)->rowCount(), 0);
    CHECK_EQ(label(dlg2, "scanHint")->text(), QStringLiteral("No values"));
}

TEST_CASE("markStale предупреждает, ничего не перечитывая и не стирая значения")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    const int before = loader.reloadCalls + loader.reloadTagCalls;
    dlg.markStale();

    CHECK_EQ(label(dlg, "hintLabel")->text(),
             QStringLiteral("The database changed — press Refresh"));
    CHECK_EQ(loader.reloadCalls + loader.reloadTagCalls, before);
    CHECK_EQ(label(dlg, "version")->text(), QStringLiteral("0.26.0"));

    // Следующий refresh обязан убрать предупреждение.
    refreshButton(dlg)->click();
    REQUIRE(waitUntil([&] {
        const QLabel *hint = labelOrNull(dlg, "hintLabel");
        return hint != nullptr && hint->text().isEmpty();
    }));
}

// ── Фильтр таблицы тегов и превью по клику ──────────────────────────────

TEST_CASE("фильтр таблицы тегов создан и скрывает несовпадающие строки")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    auto *filter = dlg.findChild<QLineEdit *>(QStringLiteral("tagFilter"));
    REQUIRE(filter != nullptr);
    CHECK(filter->isClearButtonEnabled());
    CHECK(filter->placeholderText().contains(QStringLiteral("Filter")));

    // По умолчанию все строки видимы.
    auto *tbl = table(dlg);
    REQUIRE_EQ(tbl->rowCount(), 2);
    CHECK_FALSE(tbl->isRowHidden(0));
    CHECK_FALSE(tbl->isRowHidden(1));

    // Фильтр «Alpha»: первая строка остаётся, вторая скрывается.
    filter->setText(QStringLiteral("Alpha"));
    dlg.applyTagFilter();   // доступно дружественному тесту (.h не экспортирует — зовём через dlg)
    CHECK_FALSE(tbl->isRowHidden(0));
    CHECK(tbl->isRowHidden(1));

    // Пустой фильтр показывает все.
    filter->clear();
    dlg.applyTagFilter();
    CHECK_FALSE(tbl->isRowHidden(0));
    CHECK_FALSE(tbl->isRowHidden(1));

    // Фильтр «zzz»: все строки скрыты.
    filter->setText(QStringLiteral("zzz"));
    dlg.applyTagFilter();
    CHECK(tbl->isRowHidden(0));
    CHECK(tbl->isRowHidden(1));
}

TEST_CASE("setSearchAsType: returnPressed не срабатывает от textChanged")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    // Умолчание — returnPressed (выставлено в setupUi).
    dlg.setSearchAsType(false);

    auto *filter = dlg.findChild<QLineEdit *>(QStringLiteral("tagFilter"));
    REQUIRE(filter != nullptr);
    auto *tbl = table(dlg);

    filter->setText(QStringLiteral("Alpha"));
    // После установки текста без Enter строки НЕ скрыты (returnPressed mode).
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    CHECK_FALSE(tbl->isRowHidden(0));
    CHECK_FALSE(tbl->isRowHidden(1));

    // Enter — фильтр применяется.
    QKeyEvent press(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
    QApplication::sendEvent(filter, &press);
    CHECK_FALSE(tbl->isRowHidden(0));
    CHECK(tbl->isRowHidden(1));
}

TEST_CASE("setSearchAsType: textChanged с дебаунсом фильтрует живьём")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    dlg.setSearchAsType(true);

    auto *filter = dlg.findChild<QLineEdit *>(QStringLiteral("tagFilter"));
    REQUIRE(filter != nullptr);
    auto *tbl = table(dlg);

    // Вводим «Beta» — через дебаунс (200 ms) строка Alpha скрывается.
    filter->setText(QStringLiteral("Beta"));
    REQUIRE(waitUntil([&] { return tbl->isRowHidden(0); }, 1000));
    CHECK_FALSE(tbl->isRowHidden(1));

    // Очищаем — все снова видимы.
    filter->clear();
    REQUIRE(waitUntil([&] { return !tbl->isRowHidden(0) && !tbl->isRowHidden(1); }, 1000));
}

TEST_CASE("серверный блок: клик по полю версии открывает окно с информацией")
{
    FakeLoader loader;
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    QLabel *verLabel = label(dlg, "version");
    REQUIRE(verLabel != nullptr);
    CHECK_EQ(verLabel->text(), QStringLiteral("0.26.0"));

    // Симулируем клик по полю версии (внутри serverBox_).
    const QPoint pos = verLabel->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, pos, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(verLabel, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, pos, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(verLabel, &release);

    // Должно появиться модельное окно с заголовком «Server Information».
    QDialog *preview = nullptr;
    for (QWidget *w : QApplication::topLevelWidgets()) {
        if (auto *d = qobject_cast<QDialog *>(w);
            d != nullptr && d != &dlg && d->windowTitle().contains(QStringLiteral("Server Information"))) {
            preview = d;
            break;
        }
    }
    REQUIRE_MESSAGE(preview != nullptr, "TextPreviewDialog для блока Server не появился");
    preview->close();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
}

TEST_CASE("поле URL handlers: клик открывает полный список")
{
    FakeLoader loader;
    loader.snapshot.stats.urlHandlers = {QStringLiteral("http://"),
                                          QStringLiteral("https://"),
                                          QStringLiteral("mms://")};
    ServerInfoDialog dlg(&loader);
    settled(dlg, 2);

    QLabel *urlLabel = label(dlg, "urlHandlers");
    REQUIRE(urlLabel != nullptr);
    CHECK(urlLabel->text().contains(QStringLiteral("http://")));

    // Симулируем клик по полю.
    const QPoint pos = urlLabel->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, pos, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(urlLabel, &press);
    QMouseEvent release(QEvent::MouseButtonRelease, pos, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(urlLabel, &release);

    QDialog *preview = nullptr;
    for (QWidget *w : QApplication::topLevelWidgets()) {
        if (auto *d = qobject_cast<QDialog *>(w);
            d != nullptr && d != &dlg && d->windowTitle().contains(QStringLiteral("URL handlers"))) {
            preview = d;
            break;
        }
    }
    REQUIRE_MESSAGE(preview != nullptr, "TextPreviewDialog для URL handlers не появился");
    preview->close();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
}

// ── Живой кейс: настоящие stats, возможности и агрегат по тегу ──────────────

TEST_CASE("живой сервер отдаёт статистику, возможности и агрегат по тегу")
{
    if (qEnvironmentVariableIsEmpty("GMPC_QT_TEST_MPD")) {
        MESSAGE("GMPC_QT_TEST_MPD не задан — интеграционная проверка пропущена");
        return;
    }

    Connection conn;
    REQUIRE(conn.connectToServer(qEnvironmentVariable("GMPC_QT_TEST_MPD"), 0, QString(), 5000));
    mpd_connection *raw = conn.raw();
    REQUIRE(raw != nullptr);

    // Разбор проверяется слоем mpdread — тем же кодом пользуются GUI-поток и worker.
    QString error;
    const auto stats = mpdread::serverStats(raw, &error);
    REQUIRE(stats.has_value());
    CHECK_FALSE(stats->version.isEmpty());   // версия приходит из приветствия сервера
    CHECK_GE(stats->songs, 1);               // в служебной базе есть файлы
    // `db_update` появляется у сервера только после первой переиндексации.
    CHECK_GT(stats->dbUpdatedSec, 0);

    // Окно показывает эти строки как «N/A», если команда не ответила; здесь она обязана ответить.
    const QVector<MpdDecoder> devs = mpdread::decoders(raw, &error);
    CHECK_FALSE(devs.isEmpty());
    bool hasMp3 = false;
    for (const MpdDecoder &dev : devs)
        hasMp3 = hasMp3 || dev.suffixes.contains(QStringLiteral("mp3"));
    CHECK(hasMp3);

    CHECK(mpdread::commandNames(raw, true, &error).contains(QStringLiteral("status")));
    const QStringList parts = mpdread::partitions(raw, &error);
    REQUIRE_FALSE(parts.isEmpty());
    CHECK_EQ(mpdread::currentPartition(raw, &error), QStringLiteral("default"));

    const QVector<enum mpd_tag_type> tags = mpdread::tagTypes(raw, &error);
    REQUIRE_FALSE(tags.isEmpty());
    if (tags.contains(MPD_TAG_ARTIST)) {
        // Один ответ вместо обхода: сервер сам раскладывает базу по значениям.
        QVector<TagGroupStat> rows;
        CHECK(mpdread::groupedCount(raw, MPD_TAG_ARTIST, {}, rows, nullptr, &error));
        REQUIRE_FALSE(rows.isEmpty());

        quint64 songs = 0;
        quint64 play = 0;
        for (const TagGroupStat &row : rows) {
            CHECK_GT(row.songs, 0);
            songs += row.songs;
            play += row.playTimeSec;
        }
        // Группы покрывают всю базу: ни одна песня не должна теряться между группами.
        CHECK_EQ(static_cast<int>(songs), stats->songs);
        CHECK_LE(play, stats->dbPlaytimeSec);
    }

    // Ни одна команда выше не ошиблась: иначе mpdread оставил бы текст на соединении.
    CHECK(error.isEmpty());
    conn.disconnect();
}

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    doctest::Context ctx;
    ctx.applyCommandLine(argc, argv);
    const int result = ctx.run();
    return result;
}
