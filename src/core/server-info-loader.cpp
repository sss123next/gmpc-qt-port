/**
 * @file server-info-loader.cpp
 * @brief Фоновая загрузка окна «Server Information»: worker, порции строк, отмена.
 */

#include "server-info-loader.h"

#include "core/mpd-endpoint.h"
#include "core/mpd-server-reads.h"
#include "tools/log.h"

#include <QMetaObject>
#include <QThread>
#include <mpd/client.h>

#include <algorithm>

namespace {

/// Строк таблицы в одной порции GUI-потоку.
///
/// Вставка 400 строк QTableWidget — единицы миллисекунд, и окно успевает отрисовать
/// кадр между порциями. Меньше — больше сообщений и перерисовок, больше — длиннее
/// одиночный кадр: на десятках тысяч значений размер порции виден глазами.
constexpr int kBatchRows = 400;

/// Как часто сообщать о прочитанном: 2000 значений — реальный прогресс, а не лавина
/// сигналов на каждой группе большой базы.
constexpr int kProgressStep = 2000;

/// handle освобождается на любом выходе из задачи, включая ранний return по отмене.
struct ConnectionGuard {
    mpd_connection *conn = nullptr;
    ~ConnectionGuard() { if (conn != nullptr) mpd_connection_free(conn); }
};

/// Тег, по которому читаем: запрошенный либо первый доступный, если такой отключён.
enum mpd_tag_type resolveTag(enum mpd_tag_type wanted,
                             const QVector<enum mpd_tag_type> &tags)
{
    if (tags.isEmpty())
        return MPD_TAG_UNKNOWN;
    return tags.contains(wanted) ? wanted : tags.first();
}

} // namespace

/// Задача worker'у: что читать и на каких настройках сервера.
struct ServerInfoJob {
    quint64 id = 0;
    ServerInfoLoader::Endpoint endpoint;
    enum mpd_tag_type tag = MPD_TAG_UNKNOWN;
    bool withSnapshot = true;   ///< false — только таблица по тегу
};

class ServerInfoLoader::Worker : public QObject {
    Q_OBJECT
public:
    explicit Worker(std::shared_ptr<std::atomic<quint64>> generation)
        : generation_(std::move(generation)) {}

    /// Выполняется в потоке worker'а (вызывается через queued invokeMethod).
    void run(const ServerInfoJob &job)
    {
        if (isStale(job.id))
            return;   // пока стояло в очереди, уже устарело

        QString connectError;
        ConnectionGuard guard;
        guard.conn = openMpdConnection(job.endpoint, &connectError);
        if (guard.conn == nullptr) {
            // Окно обязано показать причину, а не молча пустые поля.
            emit rowBatch(job.id, QVector<TagGroupStat>{}, true,
                          connectError.isEmpty() ? QStringLiteral("MPD: no connection")
                                                 : connectError);
            return;
        }

        ServerInfoSnapshot snapshot;
        if (job.withSnapshot) {
            if (!readSnapshot(job, guard.conn, snapshot))
                return;   // отменено
        }

        const enum mpd_tag_type tag = job.withSnapshot ? snapshot.tag : job.tag;
        if (tag == MPD_TAG_UNKNOWN) {
            // Ни одного включённого тега (или сервер их не перечислил): таблицы нет,
            // но это ответ, а не отказ — список тегов окно показывает по снимку.
            emit rowBatch(job.id, QVector<TagGroupStat>{}, true, QString());
            return;
        }

        readTable(job, guard.conn, tag);
    }

signals:
    void snapshot(quint64 requestId, const ServerInfoSnapshot &snapshot,
                  const QString &error);
    void reading(quint64 requestId, int valuesRead);
    /// Имя — не `rows`: локальный список с таким же именем в readTable() затенил бы
    /// сигнал, и `emit rows(...)` перестал бы компилироваться.
    void rowBatch(quint64 requestId, const QVector<TagGroupStat> &rows, bool lastBatch,
                  const QString &error);

private:
    [[nodiscard]] bool isStale(quint64 id) const
    {
        return id != generation_->load(std::memory_order_acquire);
    }

    /** @brief Снимок сервера: команды одна за одной на одном соединении.
     *  @return false, если задачу отменили и отвечать уже не надо.
     *
     *  Отказ одной команды не перечёркивает остальные: сервер, которому закрыли
     *  `decoders` правами, честно отвечает на `stats`. Ошибку складываем в первую —
     *  окну довольно одной подписи, а что именно не ответило, видно в логе.
     */
    bool readSnapshot(const ServerInfoJob &job, mpd_connection *conn,
                      ServerInfoSnapshot &out)
    {
        QString error;

        out.tags = mpdread::tagTypes(conn, &error);
        out.tag = resolveTag(job.tag, out.tags);

        if (const auto stats = mpdread::serverStats(conn, &error); stats.has_value())
            out.stats = *stats;

        out.decoders = mpdread::decoders(conn, &error);
        out.allowedCommands = mpdread::commandNames(conn, true, &error);
        out.restrictedCommands = mpdread::commandNames(conn, false, &error);
        out.partitions = mpdread::partitions(conn, &error);
        out.partition = mpdread::currentPartition(conn, &error);

        if (!error.isEmpty())
            LOG_WARN("server info #{}: {}", job.id, error);

        if (isStale(job.id))
            return false;

        emit snapshot(job.id, out, error);
        return true;
    }

    /** @brief Таблица по тегу: весь ответ, сортировка и порции в GUI.
     *
     *  Строки читаются все до единой — `count` не умеет окно, и «показать первые N»
     *  было бы враньём про базу. Пока идёт чтение, наружу уходит только счётчик:
     *  до сортировки порядок сервера (алфавитный) показал бы таблицу, которая на
     *  глазах перескакивает, и пользователь принял бы её за готовую.
     */
    void readTable(const ServerInfoJob &job, mpd_connection *conn,
                   enum mpd_tag_type tag)
    {
        QVector<TagGroupStat> rows;
        QString error;
        int reported = 0;

        const bool complete = mpdread::groupedCount(
            conn, tag, {}, rows, [this, &job, &rows, &reported] {
                if (isStale(job.id))
                    return true;
                if (rows.size() - reported >= kProgressStep) {
                    reported = rows.size();
                    emit reading(job.id, rows.size());
                }
                return false;
            }, &error);

        // Ответ брошен недочитанным (отмена) — на соединении останется MPD_ERROR_STATE,
        // и его текст не должен уйти в окно как отказ сервера.
        const QString drained = mpdread::drain(conn);
        if (isStale(job.id))
            return;

        LOG_DEBUG("server info #{}: тег {}, {} значений{}", job.id,
                  mpd_tag_name(tag), rows.size(),
                  error.isEmpty() ? "" : " с ошибкой");

        if (!complete) {
            emit rowBatch(job.id, QVector<TagGroupStat>{}, true,
                          error.isEmpty() ? drained : error);
            return;
        }

        // Вложенный класс не наследует имена объёмлющего: только полным именем.
        ServerInfoLoader::sortRows(rows);
        if (rows.isEmpty()) {
            emit rowBatch(job.id, QVector<TagGroupStat>{}, true, QString());   // пустой тег — тоже ответ
            return;
        }

        for (int from = 0; from < rows.size(); from += kBatchRows) {
            // Ответ мог устареть на середине: новые строки в уже перечитываемое окно
            // нести нельзя — они встанут поверх свежего содержимого.
            if (isStale(job.id))
                return;
            const bool last = from + kBatchRows >= rows.size();
            emit rowBatch(job.id, rows.mid(from, kBatchRows), last, QString());
        }
    }

    std::shared_ptr<std::atomic<quint64>> generation_;
};

// ── Загрузчик ────────────────────────────────────────────────────────────────

ServerInfoLoader::ServerInfoLoader(QObject *parent)
    : QObject(parent), thread_(new QThread(this))
{
    qRegisterMetaType<TagGroupStat>("TagGroupStat");
    qRegisterMetaType<QVector<TagGroupStat>>("QVector<TagGroupStat>");
    qRegisterMetaType<ServerInfoSnapshot>("ServerInfoSnapshot");

    generation_ = std::make_shared<std::atomic<quint64>>(0);
    worker_ = new Worker(generation_);
    worker_->moveToThread(thread_);

    // Ответы фильтруются дважды: здесь — по номеру запроса, и в окне. Фильтр нужен
    // и worker'у, и подставному загрузчику из тестов, а последний ничего про worker
    // не знает.
    connect(worker_, &Worker::snapshot, this,
            [this](quint64 id, const ServerInfoSnapshot &snapshot,
                   const QString &error) {
        if (isStale(id)) return;
        emit snapshotReady(id, snapshot, error);
    });
    connect(worker_, &Worker::reading, this, [this](quint64 id, int valuesRead) {
        if (isStale(id)) return;
        emit tagProgress(id, valuesRead);
    });
    connect(worker_, &Worker::rowBatch, this,
            [this](quint64 id, const QVector<TagGroupStat> &rows, bool lastBatch,
                   const QString &error) {
        if (isStale(id)) return;
        emit tagRows(id, rows, lastBatch, error);
    });

    thread_->start();
}

ServerInfoLoader::~ServerInfoLoader()
{
    // Отменяем всё живое и ждём, пока worker дочитает/бросит текущий ответ: после
    // wait() он гарантированно не трогает наши члены.
    cancel();
    thread_->quit();
    if (!thread_->wait(5000))
        LOG_WARN("ServerInfoLoader: worker-поток не завершился за 5 с");

    delete worker_;
}

void ServerInfoLoader::setEndpoint(const Endpoint &endpoint)
{
    if (endpoint_ == endpoint)
        return;

    // Сменившийся сервер делает текущий ответ чужим: worker откроет соединение под
    // новые настройки, а старый результат в окно не должен уйти.
    const bool changedServer = !endpoint_.isValid() || endpoint_.host != endpoint.host
        || endpoint_.port != endpoint.port;
    endpoint_ = endpoint;
    if (changedServer)
        cancel();
}

quint64 ServerInfoLoader::reload(enum mpd_tag_type tag)
{
    if (!endpoint_.isValid())
        return 0;

    const quint64 id = beginRequest();
    postJob(id, tag, true);
    return id;
}

quint64 ServerInfoLoader::reloadTag(enum mpd_tag_type tag)
{
    if (!endpoint_.isValid())
        return 0;

    const quint64 id = beginRequest();
    postJob(id, tag, false);
    return id;
}

void ServerInfoLoader::cancel()
{
    generation_->fetch_add(1, std::memory_order_acq_rel);
}

void ServerInfoLoader::sortRows(QVector<TagGroupStat> &rows)
{
    // std::stable_sort: равные длительности сохраняют порядок сервера (алфавитный).
    std::stable_sort(rows.begin(), rows.end(),
                     [](const TagGroupStat &a, const TagGroupStat &b) {
                         return a.playTimeSec > b.playTimeSec;
                     });
}

quint64 ServerInfoLoader::beginRequest()
{
    return generation_->fetch_add(1, std::memory_order_acq_rel) + 1;
}

bool ServerInfoLoader::isStale(quint64 requestId) const
{
    return requestId != generation_->load(std::memory_order_acquire);
}

void ServerInfoLoader::postJob(quint64 requestId, enum mpd_tag_type tag, bool withSnapshot)
{
    const ServerInfoJob job{requestId, endpoint_, tag, withSnapshot};
    Worker *worker = worker_;
    QMetaObject::invokeMethod(worker_, [worker, job] {
        worker->run(job);
    }, Qt::QueuedConnection);
}

#include "server-info-loader.moc"
