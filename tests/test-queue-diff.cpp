#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-queue-diff.cpp
 * @brief Слияние ответа `plchanges` с локальной копией очереди и синхронизатор.
 *
 * Кейсы повторяют замеры на одноразовом MPD 0.25 (очередь из шести треков, сокет в
 * /tmp): дифф разреженный — правка тегов в середине даёт одну запись; удалённый трэк
 * в ответе не упоминается вовсе; после `clear` оба diff-запроса пусты при длине 0.
 * Именно эти три особенности и ломают наивное «префикс + дифф», так что проверяем их
 * отдельно от сервера — чистая функция ничего о сети не знает.
 */

#include "core/queue-diff.h"
#include "core/queue-sync.h"

#include <QCoreApplication>
#include <QDir>
#include <QSignalSpy>
#include <mpd/client.h>

#include <atomic>
#include <csignal>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// QSignalSpy::wait крутит событийный цикл — без приложения он бы не дождался.
static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QCoreApplication app(argc, &argv);

namespace {

SongEntry song(int id, int pos, const QString &title = {}, const QString &uri = {})
{
    SongEntry e;
    e.id = id;
    e.pos = pos;
    e.title = title.isEmpty() ? QStringLiteral("t%1").arg(id) : title;
    e.artist = QStringLiteral("a%1").arg(id);
    e.uri = uri.isEmpty() ? QStringLiteral("f%1.flac").arg(id) : uri;
    e.duration = 60 + id;
    return e;
}

/// Очередь из `count` трэков с идентификаторами от firstId по порядку.
QList<SongEntry> queueOf(int count, int firstId = 1)
{
    QList<SongEntry> q;
    for (int i = 0; i < count; ++i)
        q.append(song(firstId + i, i));
    return q;
}

/// Только идентификаторы очереди — так сравнение нагляднее, чем дамп структур.
QList<int> ids(const QList<SongEntry> &q)
{
    QList<int> out;
    for (const SongEntry &e : q)
        out.append(e.id);
    return out;
}

/// Локальная копия обязана сохранять инвариант «pos == номер строки».
void checkPositions(const QList<SongEntry> &q)
{
    for (int i = 0; i < q.size(); ++i)
        CHECK(q[i].pos == i);
}

/// Крутим цикл, пока предикат не станет истинным или не кончится время.
template <typename Predicate>
bool waitFor(Predicate ready, int totalMs, int stepMs = 20)
{
    for (int waited = 0; waited < totalMs; waited += stepMs) {
        if (ready())
            return true;
        QCoreApplication::processEvents(QEventLoop::AllEvents, stepMs);
    }
    return ready();
}

/// Первый попавшийся файл базы данных — чем наполнить очередь в мутационной проверке.
QString firstUri(const MpdEndpoint &endpoint)
{
    // Отдельное соединение и немедленное закрытие: дочитывать до конца всю базу незачем,
    // а недопитанный ответ вместе с handle'ом всё равно уходит.
    QString uri;
    mpd_connection *conn = openMpdConnection(endpoint, nullptr);
    if (!conn)
        return uri;

    if (mpd_send_list_all_meta(conn, "/")) {
        while (mpd_entity *entity = mpd_recv_entity(conn)) {
            const bool isSong = mpd_entity_get_type(entity) == MPD_ENTITY_TYPE_SONG;
            if (isSong && uri.isEmpty()) {
                const char *raw = mpd_song_get_uri(mpd_entity_get_song(entity));
                if (raw)
                    uri = QString::fromUtf8(raw);
            }
            mpd_entity_free(entity);
            if (!uri.isEmpty())
                break;   // нужен один файл, а не весь список
        }
    } else {
        mpd_connection_clear_error(conn);
    }

    mpd_connection_free(conn);
    return uri;
}

} // namespace

TEST_SUITE("QueueDiff") {

TEST_CASE("пустой дифф при прежней длине — это «ничего не изменилось»") {
    QList<SongEntry> queue = queueOf(4);
    const auto result = applyQueueChanges(queue, {}, 4);

    CHECK(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::None);
    CHECK(result.tagRows.isEmpty());
    CHECK(ids(queue) == ids(queueOf(4)));
}

TEST_CASE("правка тегов в середине очереди трогает ровно одну строку") {
    // Замер на MPD 0.25: правка тегов второго трэка даёт одну запись `cpos: 1` с его
    // же идентификатором — позиция не меняется. Идентификатор обязан совпадать со
    // строкой, иначе это уже перемещение, а не правка тегов.
    QList<SongEntry> queue = queueOf(5, 10);
    const QList<SongEntry> changes{song(11, 1, QStringLiteral("новое имя"))};

    const auto result = applyQueueChanges(queue, changes, 5);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::TagsOnly);
    CHECK(result.tagRows == QList<int>{1});
    CHECK(ids(queue) == ids(queueOf(5, 10)));   // порядок и состав прежние
    CHECK(queue[1].title == QStringLiteral("новое имя"));
    CHECK(queue[0].title != queue[1].title);     // соседей дифф не касался
    checkPositions(queue);
}

TEST_CASE("удаление из середины: в диффе только сдвинувшиеся, хвостовой излишек уходит") {
    // Замер: deleteid из шести строк даёт id 4,5,6 с новыми позициями; удалённый трэк
    // в ответе не упомянут вообще.
    QList<SongEntry> queue = queueOf(6);
    const QList<SongEntry> changes{song(4, 2), song(5, 3), song(6, 4)};

    const auto result = applyQueueChanges(queue, changes, 5);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(ids(queue) == QList<int>{1, 2, 4, 5, 6});
    checkPositions(queue);
}

TEST_CASE("удаление последней строки даёт пустой дифф — очередь всё равно укорачивается") {
    // Замер: delete хвоста уменьшает playlistlength, а diff остаётся пустым.
    QList<SongEntry> queue = queueOf(6);
    const auto result = applyQueueChanges(queue, {}, 5);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(ids(queue) == QList<int>{1, 2, 3, 4, 5});
    checkPositions(queue);
}

TEST_CASE("clear: пустой дифф и нулевая длина") {
    // Замер: после clear оба запроса (plchanges и plchangesposid) отдают пустой ответ.
    QList<SongEntry> queue = queueOf(6);
    const auto result = applyQueueChanges(queue, {}, 0);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(queue.isEmpty());
}

TEST_CASE("добавление в конец: новые трэки в диффе, остальные на своих местах") {
    QList<SongEntry> queue = queueOf(3);
    const QList<SongEntry> changes{song(4, 3), song(5, 4)};

    const auto result = applyQueueChanges(queue, changes, 5);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(ids(queue) == QList<int>{1, 2, 3, 4, 5});
    checkPositions(queue);
}

TEST_CASE("перемещение через начало очереди: все сдвинутые строки приходят в диффе") {
    // moveid 1 4: id 1 уехал в конец, остальные поднялись — сервер обязан сообщить
    // позицию каждого сдвинутого трэка.
    QList<SongEntry> queue = queueOf(5);
    const QList<SongEntry> changes{song(2, 0), song(3, 1), song(4, 2), song(5, 3),
                                   song(1, 4)};

    const auto result = applyQueueChanges(queue, changes, 5);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(ids(queue) == QList<int>{2, 3, 4, 5, 1});
    checkPositions(queue);
}

TEST_CASE("версия из будущего: сервер вернул всю очередь вместо диффа") {
    // Замер: нулевая или «будущая» версия ACK не дают — приходит весь список позиций.
    // Случай, когда наша копия уже устарела и трэков стало меньше.
    QList<SongEntry> queue = queueOf(5);
    const QList<SongEntry> whole{song(1, 0), song(2, 1), song(3, 2)};

    const auto result = applyQueueChanges(queue, whole, 3);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(ids(queue) == QList<int>{1, 2, 3});
    checkPositions(queue);

    // Если же очередь просто выросла, полный список тоже сворачивается без потерь.
    QList<SongEntry> grown = queueOf(3);
    const auto grownResult = applyQueueChanges(grown, {song(1, 0), song(2, 1), song(3, 2),
                                                       song(4, 3)}, 4);
    REQUIRE(grownResult.ok);
    CHECK(ids(grown) == QList<int>{1, 2, 3, 4});
}

TEST_CASE("дифф обязан описывать разные строки: повторы и выход за длину — отказ") {
    const QList<SongEntry> dupPosition{song(7, 0), song(8, 0)};
    QList<SongEntry> queue = queueOf(3);
    CHECK_FALSE(applyQueueChanges(queue, dupPosition, 2).ok);

    QList<SongEntry> other = queueOf(3);
    CHECK_FALSE(applyQueueChanges(other, {song(7, 5)}, 3).ok);   // позиция за концом

    QList<SongEntry> third = queueOf(3);
    const QList<SongEntry> sameId{song(1, 0), song(1, 1)};
    CHECK_FALSE(applyQueueChanges(third, sameId, 3).ok);

    // Отказ не должен оставлять копию в полураспечатанном состоянии.
    CHECK(ids(queue) == ids(queueOf(3)));
    CHECK(ids(other) == ids(queueOf(3)));
    CHECK(ids(third) == ids(queueOf(3)));

    QList<SongEntry> fourth = queueOf(3);
    CHECK_FALSE(applyQueueChanges(fourth, {}, -1).ok);           // длины не существует
}

TEST_CASE("строк меньше, чем свободных мест: дифф не покрывает очередь") {
    // Наша копия из двух трэков, сервер говорит про шесть строк и принёс одну запись —
    // четыре строки нам неоткуда взять, выдумывать их нельзя.
    QList<SongEntry> queue = queueOf(2);
    const auto result = applyQueueChanges(queue, {song(9, 5)}, 6);

    CHECK_FALSE(result.ok);
    CHECK(ids(queue) == ids(queueOf(2)));   // вызывающий поедет за полным listqueue
}

TEST_CASE("копия без идентификаторов не свёртывается ни с чем") {
    QList<SongEntry> queue = queueOf(3);
    queue[1].id = -1;   // так выглядит очередь, прочитанная без songid

    CHECK_FALSE(applyQueueChanges(queue, {song(2, 1)}, 3).ok);
}

TEST_CASE("пустая локальная копия принимает полный список очереди") {
    QList<SongEntry> empty;
    const auto result = applyQueueChanges(empty, {song(1, 0), song(2, 1)}, 2);

    REQUIRE(result.ok);
    CHECK(result.kind == QueueApplyResult::Kind::Structural);
    CHECK(ids(empty) == QList<int>{1, 2});
}

} // TEST_SUITE

/*
 * Интеграционные прогонки на живом MPD, выключены по умолчанию:
 *   GMPC_QT_TEST_MPD=/home/sss/.mpd/sock ctest --test-dir build -R test-queue-diff
 * читает только status и список очереди — чужую очередь тест не трогает.
 *
 * Мутационная прогонка добавляет и удаляет трэк, поэтому требует одноразового сервера
 * и отдельного переключателя:
 *   GMPC_QT_TEST_MPD=/tmp/gmpc-scratch-mpd/sock GMPC_QT_TEST_MPD_MUTATE=1 \
 *       ctest --test-dir build -R test-queue-diff
 */
TEST_SUITE("QueueSync") {

namespace {

MpdEndpoint endpointFromEnv()
{
    MpdEndpoint e;
    e.host = qEnvironmentVariable("GMPC_QT_TEST_MPD");
    e.port = 0;
    e.timeoutMs = 5000;
    return e;
}

/// Состояние очереди глазами сервера: версия (`playlist:`) и длина.
struct ServerState {
    quint32 version = 0;
    int length = -1;
};

ServerState readServerState(mpd_connection *conn)
{
    ServerState s;
    mpd_status *status = mpd_run_status(conn);
    if (!status) {
        mpd_connection_clear_error(conn);
        return s;
    }
    s.version = static_cast<quint32>(mpd_status_get_queue_version(status));
    s.length = static_cast<int>(mpd_status_get_queue_length(status));
    mpd_status_free(status);
    return s;
}

/// То же состояние, но из отдельного соединения: сверять надо не с собой же.
ServerState serverState(const MpdEndpoint &endpoint, QString *error)
{
    ServerState state;
    mpd_connection *conn = openMpdConnection(endpoint, error);
    if (!conn)
        return state;
    state = readServerState(conn);
    mpd_connection_free(conn);
    return state;
}

/** @brief Игрушечный MPD на unix-сокете: ровно то, что читает QueueSync.
 *
 *  Живой сервер не даёт поймать момент, когда он закрыл наше соединение:
 *  синхронизатор узнаёт об этом только следующей записью, то есть в момент, которого
 *  нельзя дождаться. Здесь момент назначает тест — `dropNext()` закрывает следующее
 *  соединение сразу за приветствием, и дальше видно, замечает ли worker обрыв сам.
 *
 *  Приветствие, `status` и `listqueue` — весь протокол, которым пользуется
 *  синхронизатор; ответы заканчиваются `OK` безусловно и на каждую команду: worker
 *  сидит в блокирующем recv без таймаута на чтение, и недоданный `OK` дал бы не
 *  падение теста, а вечно висящий поток.
 */
class FakeMpd {
public:
    explicit FakeMpd(const QString &path)
        : path_(path.toStdString()) {}

    ~FakeMpd()
    {
        if (listen_ >= 0) {
            ::shutdown(listen_, SHUT_RDWR);   // разбудить accept()
            ::close(listen_);
            listen_ = -1;
        }
        if (thread_.joinable())
            thread_.join();
        ::unlink(path_.c_str());
    }

    FakeMpd(const FakeMpd &) = delete;
    FakeMpd &operator=(const FakeMpd &) = delete;

    [[nodiscard]] bool start()
    {
        ::unlink(path_.c_str());   // файл от прошлого прогона bind() не принимает
        listen_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (listen_ < 0)
            return false;

        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path_.c_str(), sizeof(addr.sun_path) - 1);
        if (::bind(listen_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0
            || ::listen(listen_, 8) < 0) {
            ::close(listen_);
            listen_ = -1;
            return false;
        }

        thread_ = std::thread([this] { acceptLoop(); });
        return true;
    }

    /// Следующие `n` соединений сервер оборвёт сразу после приветствия.
    void dropNext(int n = 1) { dropLeft_ = n; }

    /** @brief Закрыть соединение, ответив на `n`-ю по счёту команду.
     *
     *  В отличие от `dropNext` рвёт не приём, а уже установленное соединение — ровно то,
     *  что делают `timeout` из mpd.conf, перезапуск демона или оборванный сетевой путь.
     *  Для клиента это выглядит как обрыв на первой команде после простоя.
     */
    void closeAfterCommands(int n) { closeAfter_ = n; }

    /** @brief Сколько соединений сервер принял.
     *
     *  По нему видно, что мёртвый handle выброшен и открыт новый, а не латается
     *  бесконечными записями в закрытый сокет.
     */
    [[nodiscard]] int connections() const { return accepted_.load(); }

    /// Что сервер успел прочитать: по числу `status` видно, было ли лишнее перечтение.
    std::vector<std::string> commands() const
    {
        std::lock_guard<std::mutex> guard(mutex_);
        return received_;
    }

private:
    void acceptLoop()
    {
        for (;;) {
            const int fd = ::accept(listen_, nullptr, nullptr);
            if (fd < 0)
                return;   // listen_ закрыт деструктором — поток сворачивается

            accepted_.fetch_add(1);
            sendAll(fd, greeting_);
            if (dropLeft_ > 0 && dropLeft_.fetch_sub(1) > 0) {
                ::shutdown(fd, SHUT_RDWR);   // FIN: клиент увидит обрыв на записи
                ::close(fd);
                continue;
            }
            serve(fd);
        }
    }

    void serve(int fd)
    {
        std::string pending;
        char chunk[1024];
        for (;;) {
            const ssize_t got = ::read(fd, chunk, sizeof(chunk));
            if (got <= 0)
                break;   // 0 — клиент закрыл handle, <0 — нас прервали
            pending.append(chunk, size_t(got));

            for (size_t nl = pending.find('\n'); nl != std::string::npos;
                 nl = pending.find('\n')) {
                const std::string command = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    received_.push_back(command);
                }
                const bool alive = sendAll(fd, respond(command));
                if (command == "close" || !alive) {
                    ::close(fd);
                    return;
                }
                if (closeAfter_ > 0 && served_.fetch_add(1) + 1 >= closeAfter_) {
                    ::shutdown(fd, SHUT_RDWR);   // сервер сам бросает живое соединение
                    ::close(fd);
                    return;
                }
            }
        }
        ::close(fd);
    }

    static std::string respond(const std::string &command)
    {
        // Аргументов синхронизатор не шлёт ни на одной из команд, так что сравниваем
        // префикс. Позиции и идентификаторы — те, что ждут проверки ниже.
        //
        // Список очереди отвечаем на оба написания: `mpd_send_list_queue_meta()` в
        // libmpdclient 2.24 при нашем приветствии отправляет `playlistinfo`, а не
        // `listqueue` (замер), и отвечать надо тому, что реально пришло. Пустой `OK`
        // здесь выглядел бы как «очередь перечиталась, 0 строк» — тест бы это поймал,
        // но ловил бы себя на ровном месте.
        if (command.rfind("listqueue", 0) == 0
            || command.rfind("playlistinfo", 0) == 0
            || command.rfind("plchanges", 0) == 0)
            return "file: a.flac\nTitle: A\nArtist: AA\nTime: 61\nPos: 0\nId: 1\n"
                   "file: b.flac\nTitle: B\nArtist: BB\nTime: 62\nPos: 1\nId: 2\n"
                   "OK\n";
        if (command.rfind("status", 0) == 0)
            // Версия очереди живёт в `playlist:`, длина — в `playlistlength:`.
            return "volume: 50\nrepeat: 0\nrandom: 0\nsingle: 0\nconsume: 0\n"
                   "playlist: 3\nplaylistlength: 2\nmixtime: 0\nstate: stop\nOK\n";
        return "OK\n";
    }

    static bool sendAll(int fd, const std::string &text)
    {
        size_t off = 0;
        while (off < text.size()) {
            const ssize_t put = ::write(fd, text.data() + off, text.size() - off);
            if (put <= 0)
                return false;   // клиент ушёл посреди ответа — это и есть проверяемый обрыв
            off += size_t(put);
        }
        return true;
    }

    std::string path_;
    int listen_ = -1;
    std::thread thread_;
    std::atomic<int> dropLeft_{0};
    std::atomic<int> closeAfter_{0};
    std::atomic<int> served_{0};
    std::atomic<int> accepted_{0};
    mutable std::mutex mutex_;
    std::vector<std::string> received_;
    std::string greeting_ = "OK MPD 0.26.0\n";
};

/// Одноразовый путь сокета: параллельные прогоны не должны цеплять чужой сервер.
QString scratchSocketPath(const char *name)
{
    return QDir::tempPath() + QStringLiteral("/gmpc-qt-%1-%2.sock")
        .arg(QString::fromLatin1(name))
        .arg(QCoreApplication::applicationPid());
}

} // namespace

TEST_CASE("без адреса синхронизатор молчит и не пытается подключаться") {
    QueueSync sync;
    QSignalSpy replaced(&sync, &QueueSync::queueReplaced);
    QSignalSpy failed(&sync, &QueueSync::syncFailed);

    CHECK_FALSE(sync.endpoint().isValid());
    sync.reload();
    sync.syncNow();   // без адреса задача не ставится: ошибок быть не должно
    QCoreApplication::processEvents(QEventLoop::AllEvents, 200);

    CHECK(replaced.isEmpty());
    CHECK(failed.isEmpty());

    sync.reset();     // на несуществующем соединении — просто ничего
}

TEST_CASE("живой MPD: версия и длина перечитанной очереди совпадают со status") {
    const MpdEndpoint endpoint = endpointFromEnv();
    if (!endpoint.isValid()) {
        MESSAGE("GMPC_QT_TEST_MPD не задан — интеграционная проверка пропущена");
        return;
    }

    QueueSync sync;
    sync.setEndpoint(endpoint);
    QSignalSpy replaced(&sync, &QueueSync::queueReplaced);
    sync.reload();

    REQUIRE_MESSAGE(waitFor([&replaced] { return !replaced.isEmpty(); }, 15000),
                    "очередь не перечиталась с " << endpoint.host.toStdString());

    const auto songs = replaced.last().at(0).value<QList<SongEntry>>();
    const quint32 version = replaced.last().at(1).toUInt();

    QString error;
    const ServerState state = serverState(endpoint, &error);
    REQUIRE_MESSAGE(state.length >= 0, "status не прочитан: " << error.toStdString());

    CHECK(songs.size() == state.length);
    CHECK(version == state.version);
    for (int i = 0; i < songs.size(); ++i)
        CHECK(songs[i].pos == i);   // pos обязан совпадать с номером строки

    // Повторная синхронизация на неизменённой очереди не должна ничего переписывать:
    // иначе каждое событие idle стоило бы сброса модели и потери выделения.
    const int before = replaced.count();
    QSignalSpy tags(&sync, &QueueSync::tagsRefreshed);
    sync.syncNow();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 1000);
    CHECK(replaced.count() == before);
    CHECK(tags.isEmpty());

    // Тот же результат без обращения к сети: синхронизатор помнит версию очереди.
    sync.syncNow();
    QCoreApplication::processEvents(QEventLoop::AllEvents, 500);
    CHECK(replaced.count() == before);
}

TEST_CASE("живой MPD (одноразовый): изменение очереди другим клиентом доходит само") {
    const MpdEndpoint endpoint = endpointFromEnv();
    if (!endpoint.isValid() || qEnvironmentVariable("GMPC_QT_TEST_MPD_MUTATE").isEmpty()) {
        MESSAGE("нужны GMPC_QT_TEST_MPD и GMPC_QT_TEST_MPD_MUTATE на одноразовом сервере");
        return;
    }

    mpd_connection *prober = openMpdConnection(endpoint, nullptr);
    REQUIRE(prober);
    const QString uri = firstUri(endpoint);
    REQUIRE_MESSAGE(!uri.isEmpty(), "в базе тестового MPD нет ни одного файла");

    QueueSync sync;
    sync.setEndpoint(endpoint);
    QSignalSpy replaced(&sync, &QueueSync::queueReplaced);
    sync.reload();
    REQUIRE(waitFor([&replaced] { return !replaced.isEmpty(); }, 15000));

    const int initialLength = readServerState(prober).length;

    // ── добавление: дифф обязан прийти одной записью, без перечтения очереди ──────
    REQUIRE_MESSAGE(mpd_run_add(prober, uri.toUtf8().constData()),
                    "add не прошёл — тестовый сервер недоступен для записи");
    sync.syncNow();
    const bool addDelivered = waitFor([&replaced, initialLength] {
        return !replaced.isEmpty()
            && replaced.last().at(0).value<QList<SongEntry>>().size() == initialLength + 1;
    }, 15000);
    REQUIRE_MESSAGE(addDelivered, "добавленный трэк не появился в очереди");

    const QList<SongEntry> afterAdd = replaced.last().at(0).value<QList<SongEntry>>();
    CHECK(afterAdd.size() == initialLength + 1);
    CHECK(afterAdd.last().uri == uri);   // новые строки встают на свои позиции, а не в начало

    const int addedId = afterAdd.last().id;
    REQUIRE(addedId >= 0);

    // ── удаление: сервер про удалённый трэк молчит совсем ────────────────────────
    // Тот же плановый тест «изменение очереди другим клиентом видно без переключения
    // вкладок», только в обе стороны: здесь дифф сообщает лишь сдвинувшиеся строки.
    REQUIRE(mpd_run_delete_id(prober, static_cast<unsigned>(addedId)));
    sync.syncNow();
    const bool removeDelivered = waitFor([&replaced, initialLength] {
        return !replaced.isEmpty()
            && replaced.last().at(0).value<QList<SongEntry>>().size() == initialLength;
    }, 15000);
    REQUIRE_MESSAGE(removeDelivered, "удаление трэка не отразилось в очереди");

    const QList<SongEntry> afterDelete = replaced.last().at(0).value<QList<SongEntry>>();
    CHECK(afterDelete.size() == initialLength);
    for (const SongEntry &e : afterDelete)
        CHECK(e.id != addedId);   // фантомный трэк из прореженного диффа не должен остаться

    mpd_connection_free(prober);
}

/*
 * Обрыв соединения, который сервер устроил сам. Наружу это выглядело как
 * «queue-sync: Обрыв канала» в логе и ошибка в статус-баре на каждую смену трэка:
 * libmpdclient замечает закрытый пиром сокет только по записи в него, то есть на
 * первой команде после простоя.
 */

TEST_CASE("сервер не принял первое соединение: задача доделывается на втором молча") {
    std::signal(SIGPIPE, SIG_IGN);   // write() в закрытый сокет иначе убьёт процесс

    FakeMpd server(scratchSocketPath("stale"));
    REQUIRE_MESSAGE(server.start(), "не удалось поднять игрушечный MPD");

    MpdEndpoint endpoint;
    endpoint.host = scratchSocketPath("stale");
    endpoint.port = 0;
    endpoint.timeoutMs = 1000;

    QueueSync sync;
    QSignalSpy replaced(&sync, &QueueSync::queueReplaced);
    QSignalSpy failed(&sync, &QueueSync::syncFailed);

    server.dropNext();   // первое же соединение сервер оборвёт за приветствием
    sync.setEndpoint(endpoint);
    sync.reload();

    REQUIRE_MESSAGE(waitFor([&replaced] { return !replaced.isEmpty(); }, 10000),
                    "синхронизатор не восстановился после обрыва соединения");

    // Пользователь не обязан ничего замечать: переподключение — рабочая рутина.
    CHECK(failed.isEmpty());

    const auto songs = replaced.last().at(0).value<QList<SongEntry>>();
    CHECK(ids(songs) == QList<int>{1, 2});
    CHECK(replaced.last().at(1).toUInt() == 3);   // версия из `playlist:` второго status
    for (int i = 0; i < songs.size(); ++i)
        CHECK(songs[i].pos == i);

    // Сорвавшуюся попытку сервер даже не прочитал: её байты ушли в сокет, где читателя
    // не было. Значит на стороне сервера ровно два `status` (снимок до перечтения и
    // после) и ровно одно чтение очереди. Именно это и проверяем: вторая попытка
    // доделывает задачу, а не размножает перечтения — для очереди из 65k строк лишний
    // обход стоит примерно секунду.
    const std::vector<std::string> commands = server.commands();
    size_t statuses = 0;
    size_t queue_reads = 0;
    for (const std::string &command : commands) {
        if (command.rfind("status", 0) == 0)
            ++statuses;
        else if (command.rfind("listqueue", 0) == 0
                 || command.rfind("playlistinfo", 0) == 0)
            ++queue_reads;
    }
    CHECK(statuses == 2);
    CHECK(queue_reads == 1);
}

TEST_CASE("сервер недоступен и на второй попытке: ошибка ровно одна") {
    std::signal(SIGPIPE, SIG_IGN);

    FakeMpd server(scratchSocketPath("dead"));
    REQUIRE_MESSAGE(server.start(), "не удалось поднять игрушечный MPD");

    MpdEndpoint endpoint;
    endpoint.host = scratchSocketPath("dead");
    endpoint.port = 0;
    endpoint.timeoutMs = 1000;

    QueueSync sync;
    QSignalSpy replaced(&sync, &QueueSync::queueReplaced);
    QSignalSpy failed(&sync, &QueueSync::syncFailed);

    server.dropNext(5);   // не переживёт ни одну попытку
    sync.setEndpoint(endpoint);
    sync.reload();

    REQUIRE(waitFor([&failed] { return !failed.isEmpty(); }, 10000));
    CHECK(replaced.isEmpty());
    // Повтор — не второй отчёт: задача отдаёт одну ошибку, а не шёст по числу попыток,
    // и не уходит в бесконечный цикл переподключений.
    CHECK(failed.size() == 1);
}

TEST_CASE("задача не переиспользует соединение предыдущей: закрытый сервером сокет безопасен") {
    std::signal(SIGPIPE, SIG_IGN);

    FakeMpd server(scratchSocketPath("idle"));
    REQUIRE_MESSAGE(server.start(), "не удалось поднять игрушечный MPD");

    MpdEndpoint endpoint;
    endpoint.host = scratchSocketPath("idle");
    endpoint.port = 0;
    endpoint.timeoutMs = 1000;

    QueueSync sync;
    QSignalSpy replaced(&sync, &QueueSync::queueReplaced);
    QSignalSpy failed(&sync, &QueueSync::syncFailed);

    // Полное перечитывание — это ровно три команды (`status`, список очереди, `status`);
    // после третьей сервер сам бросает соединение — так в бою умирает handle, который
    // молчал. Разница с dropNext() в том, что здесь сервер закрыл сокет, уже ответив на
    // всё: клиент об этом не узнает, пока не соберётся писать снова.
    server.closeAfterCommands(3);
    sync.setEndpoint(endpoint);
    sync.reload();

    REQUIRE_MESSAGE(waitFor([&replaced] { return !replaced.isEmpty(); }, 10000),
                    "первое перечитывание очереди не дошло");
    CHECK(failed.isEmpty());
    CHECK(server.connections() == 1);

    // Следующая задача не находит прежний сокет живым на вид и не пишет в него: она
    // приходит со своим соединением, поэтому писать в закрытый пиром сокет некому.
    sync.syncNow();

    const bool settled = waitFor([&server] { return server.connections() > 1; }, 10000);
    CHECK_MESSAGE(settled, "вторая задача не открыла собственное соединение");
    // Успех здесь бесшумен — версия и длина не изменились, сигналов нет, — так что
    // даём потоку worker'а долететь до конца задачи, прежде чем судить об ошибке.
    waitFor([&failed] { return !failed.isEmpty(); }, 500);

    CHECK(failed.isEmpty());
    CHECK(server.connections() == 2);   // одна задача — одно соединение
    // Копия очереди уцелела: сверяться по-прежнему с чем, полного перечтения не было бы
    // и в очереди из 65k строк — там оно стоит примерно секунду.
    CHECK(replaced.size() == 1);
    CHECK(ids(replaced.last().at(0).value<QList<SongEntry>>()) == QList<int>{1, 2});
}

} // TEST_SUITE
