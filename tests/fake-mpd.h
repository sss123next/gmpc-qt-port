#pragma once

/**
 * @file fake-mpd.h
 * @brief Игрушечный MPD на unix-сокете: момент обрыва соединения назначает тест.
 *
 *  Живой сервер не даёт поймать момент, когда он закрыл наше соединение: клиент узнаёт
 *  об этом только следующей записью, то есть в момент, которого нельзя дождаться. Здесь
 *  момент выбирает сам тест:
 *   - `dropNext()` — сервер рвёт приём сразу за приветствием (так выглядит сервер,
 *     лёгший до первой команды);
 *   - `dropLive()` — закрывает уже установленное соединение прямо сейчас, ровно как
 *     `connection_timeout` из mpd.conf закрывает молчаливого клиента: клиент получает
 *     FIN и падает на первой же следующей записи, до неё он об обрыве не знает;
 *   - `closeAfterCommands(n)` — рвёт, ответив на n-ю по счёту команду.
 *
 *  Ответы задаёт тестируемый (`setResponder()`); дефолт отвечает то, чем пользуются
 *  тесты QueueSync. Ответ обязан заканчиваться `OK` безусловно и на каждую команду:
 *  worker сидит в блокирующем recv без таймаута на чтение, и недоданный `OK` дал бы не
 *  падение теста, а вечно висящий поток. На строки-буферы (`searchadd…`, `window`)
 *  отвечают пустой строкой: сервер на них не отвечает, отвечает только завершающая
 *  команда (`search`, `searchcount`).
 */

#include <QCoreApplication>
#include <QDir>
#include <QString>

#include <atomic>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

class FakeMpd {
public:
    /// Текст ответа на прочитанную строку; пустая строка — ответа нет.
    using Responder = std::function<std::string(const std::string &command)>;

    explicit FakeMpd(const QString &path)
        : path_(path.toStdString()) {}

    ~FakeMpd()
    {
        if (listen_ >= 0) {
            ::shutdown(listen_, SHUT_RDWR);   // разбудить accept()
            ::close(listen_);
            listen_ = -1;
        }
        // Живое соединение надо повесить и здесь: `accept()` разбужен, но поток
        // мог успеть уйти в `serve()`, где сидит в блокирующем `read()` до
        // закрытия сокета клиентом. Если клиент ещё жив — а порядок разрушения
        // в тесте как раз такой, когда сервер объявлен позже соединения, — `join`
        // ждал бы клиента, которого никто не собирался убивать.
        const int fd = live_.exchange(-1);
        if (fd >= 0)
            ::shutdown(fd, SHUT_RDWR);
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
     *
     *  Счётчик команд общий на время жизни сервера и не сбрасывается, так что «после
     *  третьей» означает и все последующие соединения тоже. Тестам, где второе
     *  соединение должно выжить, проще позвать `dropLive()`.
     */
    void closeAfterCommands(int n) { closeAfter_ = n; }

    /** @brief Ровно сейчас закрыть установленное соединение.
     *
     *  Это и есть `connection_timeout` из mpd.conf: сервер молча вешает трубку, а
     *  клиент обнаруживает обрыв только следующей записью. Развести «до» и «после»
     *  в моменте, которого нельзя дождаться, — ради этого весь сервер и поднят.
     */
    void dropLive()
    {
        const int fd = live_.exchange(-1);
        if (fd >= 0)
            ::shutdown(fd, SHUT_RDWR);   // FIN; закроет serve(), когда read() вернёт 0
    }

    /// Ответы на прочитанные команды; по умолчанию — протокол, нужный QueueSync.
    void setResponder(Responder responder) { responder_ = std::move(responder); }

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
        live_.store(fd);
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
                const bool alive = sendAll(fd, responder_(command));
                if (command == "close" || !alive) {
                    ::close(fd);
                    live_.store(-1);
                    return;
                }
                if (closeAfter_ > 0 && served_.fetch_add(1) + 1 >= closeAfter_) {
                    ::shutdown(fd, SHUT_RDWR);   // сервер сам бросает живое соединение
                    ::close(fd);
                    live_.store(-1);
                    return;
                }
            }
        }
        int expected = fd;
        live_.compare_exchange_strong(expected, -1);   // чужое соединение не трогаем
        ::close(fd);
    }

    /// Ответ по умолчанию: то, что читает QueueSync (см. `setResponder`).
    static std::string defaultRespond(const std::string &command)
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
    std::atomic<int> live_{-1};   ///< последнее принятое соединение — мишень dropLive()
    mutable std::mutex mutex_;
    std::vector<std::string> received_;
    std::string greeting_ = "OK MPD 0.26.0\n";
    Responder responder_ = &FakeMpd::defaultRespond;
};

/// Одноразовый путь сокета: параллельные прогоны не должны цеплять чужой сервер.
inline QString scratchSocketPath(const char *name)
{
    return QDir::tempPath() + QStringLiteral("/gmpc-qt-%1-%2.sock")
        .arg(QString::fromLatin1(name))
        .arg(QCoreApplication::applicationPid());
}
