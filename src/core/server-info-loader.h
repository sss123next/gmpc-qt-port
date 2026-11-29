#pragma once

/**
 * @file server-info-loader.h
 * @brief Данные окна «Server Information» вне GUI-потока: снимок сервера и таблица по тегам.
 *
 * Замер `count group` на служебной базе в 1088 трэков (build/measure-tag-stats.sh):
 * artist — 22 мс, album — 29 мс, title — 97 мс. Цена растёт вместе с базой, а в окне
 * тег выбирается любой: на библиотеке в десятки тысяч трэков это секунды, и держался бы
 * весь это срок замерший диалог (queue-sync на 65 тыс. позиций — ~914 мс, PLAN.md). Снимок
 * сервера дешевле, но это шесть round-trip: над WAN-линком до MPD и они складываются в
 * заметную задержку. Отсюда — отдельный поток и собственное соединение, как у поиска.
 *
 * libmpdclient не потокобезопасна: одно соединение обслуживает один поток, поэтому
 * worker открывает свой handle (настройки даёт вызывающий) и держит его ровно одну
 * задачу. Окно перечитывают по кнопке, а не потоками запросов — пул соединений стоил бы
 * лишь того, что живой на вид handle отваливается после `connection_timeout` молчания.
 *
 * Таблица не режется потолком: `count` не умеет ни `window`, ни `sort`, зато ответ
 * приходит потоком — строки читаются все, сортируются в worker'е и передаются в GUI
 * порциями, чтобы вставка десятков тысяч строк не подвешивала окно.
 */

#include <QMetaType>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <mpd/tag.h>

#include "core/mpd-endpoint.h"
#include "core/mpd-commands.h"   // ServerStats, MpdDecoder, TagGroupStat

#include <atomic>
#include <memory>

class QThread;

/** @brief Всё, что окно показывает кроме таблицы, — одним ответом на перечитывание.
 *  @param tag тег, по которому за этим снимком придут строки таблицы: запросить можно
 *             и «первый доступный», а выбор обязан сойтись с содержимым таблицы.
 *
 *  Команды читаются одна за одной на одном соединении: отказ любой из них не отменяет
 *  остальные, поэтому ошибка приходит отдельным сообщением, а не пустыми полями.
 */
struct ServerInfoSnapshot {
    ServerStats stats;
    QVector<enum mpd_tag_type> tags;              ///< варианты списка (`tagtypes`)
    enum mpd_tag_type tag = MPD_TAG_UNKNOWN;      ///< по нему идёт таблица
    QVector<MpdDecoder> decoders;
    QStringList allowedCommands;
    QStringList restrictedCommands;
    QStringList partitions;
    QString partition;                            ///< партиция этого соединения
};

// Метотипы здесь не объявлены: с Qt 6.12 структуры и их контейнеры регистрируются
// сами (зонд: qRegisterMetaType + queued-сигнал между потоками доставляется без
// Q_DECLARE_METATYPE), а явное объявление GCC считает повторной специализацией
// QMetaTypeId — авто-специализация видна уже из mpd-commands.h.

/** @brief Загрузка окна: worker-поток с собственным mpd_connection.
 *
 *  Виртуальные запросы — шов для тестов: подставной загрузчик отвечает сразу и без
 *  сервера, а диалог обязан реагировать на сигналы, а не на возвращаемые значения —
 *  ровно так, как ему это делает живой worker.
 */
class ServerInfoLoader : public QObject {
    Q_OBJECT
public:
    /// Настройки сервера для собственного соединения worker'а.
    using Endpoint = MpdEndpoint;

    explicit ServerInfoLoader(QObject *parent = nullptr);
    /// Останавливает worker-поток и закрывает его соединение.
    ~ServerInfoLoader() override;

    void setEndpoint(const Endpoint &endpoint);
    [[nodiscard]] Endpoint endpoint() const { return endpoint_; }

    /** @brief Снимок сервера и таблица по тегу; отменяет предыдущую загрузку.
     *  @param tag MPD_TAG_UNKNOWN — читать по первому доступному тегу: список тегов
     *             знает сервер, а у окна его ещё нет.
     *  @return номер запроса для сопоставления с сигналами либо 0, если адрес не задан.
     */
    virtual quint64 reload(enum mpd_tag_type tag);

    /** @brief Только таблица по тегу: снимок сервера от такой смены не устаревает.
     *  @return номер запроса либо 0, если адрес не задан.
     */
    virtual quint64 reloadTag(enum mpd_tag_type tag);

    /// Отменяет текущую загрузку: worker бросает чтение на ближайшей группе.
    void cancel();

    /** @brief Строки по времени убывания (чистая функция — для тестов).
     *
     *  Сортировка в worker'е, а не в GUI-потоке: переставить 65 тыс. строк — тоже
     *  секунды. Равные значения держат порядок сервера (обход базы идёт алфавитно),
     *  поэтому строкам не «прыгать» на каждом перечитывании.
     */
    static void sortRows(QVector<TagGroupStat> &rows);

signals:
    /** @brief Снимок сервера готов (пустые поля — тоже ответ).
     *  @param requestId номер из reload()
     *  @param error текст отказа хотя бы одной команды либо пустая строка
     */
    void snapshotReady(quint64 requestId, const ServerInfoSnapshot &snapshot,
                       const QString &error);

    /// Прочитано @p valuesRead значений — пока без строк: ответ ещё не отсортирован.
    void tagProgress(quint64 requestId, int valuesRead);

    /** @brief Очередная порция строк таблицы; пустая при @p lastBatch — значит «ничего».
     *
     *  Порции идут уже отсортированными, поэтому вызывающий их просто дописывает.
     *  @param lastBatch дальше строк не будет — по ней окно снимает состояние загрузки
     *  @param error текст отказа либо пустая строка (при @p lastBatch она обязательна)
     */
    void tagRows(quint64 requestId, const QVector<TagGroupStat> &rows, bool lastBatch,
                 const QString &error);

protected:
    /** @brief Отменяет прежний ответ и возвращает номер нового запроса.
     *  Нужен и живому worker'у, и подставному загрузчику из тестов.
     */
    quint64 beginRequest();

    [[nodiscard]] bool isStale(quint64 requestId) const;

private:
    class Worker;

    void postJob(quint64 requestId, enum mpd_tag_type tag, bool withSnapshot);

    /// Номер последнего принятого запроса; worker сверяется с ним на каждой группе.
    std::shared_ptr<std::atomic<quint64>> generation_;

    QThread *thread_ = nullptr;
    Worker *worker_ = nullptr;
    Endpoint endpoint_;
};
