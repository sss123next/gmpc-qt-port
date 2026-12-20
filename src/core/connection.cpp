/**
 * @file connection.cpp
 * @brief Implementation of the MPD Connection wrapper.
 */

#include "connection.h"
#include "core/mpd-error.h"
#include "tools/log.h"

#include <QtConcurrent>
#include <cstring>
#include <algorithm>

// ── Async connect: runs in QThreadPool, does blocking I/O ───────────────────

using AsyncResult = QPair<mpd_connection*, QString>;

static AsyncResult doMpdConnectBlocking(const QString &host, int port,
                                         const QString &password, int timeoutMs)
{
    mpd_connection *conn = mpd_connection_new(
        host.toUtf8().constData(), port, timeoutMs);

    if (!conn) {
        return {nullptr, QStringLiteral("Failed to create MPD connection object")};
    }

    if (mpd_connection_get_error(conn) != MPD_ERROR_SUCCESS) {
        QString err = QString::fromUtf8(mpd_connection_get_error_message(conn));
        mpd_connection_free(conn);
        return {nullptr, err};
    }

    if (!password.isEmpty()) {
        mpd_run_password(conn, password.toUtf8().constData());
        if (mpd_connection_get_error(conn) != MPD_ERROR_SUCCESS) {
            QString err = QString::fromUtf8(mpd_connection_get_error_message(conn));
            mpd_connection_free(conn);
            return {nullptr, err};
        }
    }

    return {conn, QString{}};
}

Connection::Connection(QObject *parent)
    : QObject(parent)
    , pollTimer_(new QTimer(this))
{
    pollTimer_->setInterval(kDefaultPollMs);
    connect(pollTimer_, &QTimer::timeout,
            this, &Connection::pollStatus);
}

Connection::~Connection()
{
    disconnect();
}

bool Connection::connectToServer(const QString &host, int port,
                                  const QString &password, int timeoutMs)
{
    // Free existing handle if any (synchronous, non-blocking)
    if (conn_) {
        mpd_connection_free(conn_);
        conn_ = nullptr;
    }
    connected_ = false;
    lastStatus_ = Status{};
    pollTimer_->stop();

    host_ = host;
    port_ = port;
    password_ = password;
    timeoutMs_ = timeoutMs;

    // Start async connection attempt (increments connectGen_ internally).
    // Any previous attempt's result will be discarded.
    startAsyncConnect();
    return true; // attempt started
}

bool Connection::failConnect(const QString &message)
{
    autoReconnecting_ = false;
    emit errorOccurred(message);
    scheduleReconnect();
    return false;
}

void Connection::disconnect()
{
    // Invalidate any in-flight async connection attempt
    ++connectGen_;
    connectWatcher_ = nullptr;

    pollTimer_->stop();
    if (reconnectTimer_)
        reconnectTimer_->stop();
    // Задержку сбрасывает только успешное подключение: при автопереподключении
    // disconnect() вызывается до connectToServer(), и обнуление превратило бы
    // экспоненциальную задержку в вечный повтор раз в секунду.
    if (!autoReconnecting_)
        reconnectDelayMs_ = 0;

    if (conn_) {
        mpd_connection_free(conn_);
        conn_ = nullptr;
    }
    const bool wasConnected = connected_;
    lastStatus_ = Status{};
    connected_ = false;
    if (wasConnected)
        emit disconnected();
}

bool Connection::isConnected() const
{
    return conn_ != nullptr && connected_;
}

QString Connection::consumeError(const char *context)
{
    if (!conn_)
        return {};

    // Всегда завершаем ответ, а не только при ошибке: недочитанный ответ —
    // единственная причина безвозвратного MPD_ERROR_STATE (замеры rf_probe.c).
    // На уже прочитанном или не начатом ответе mpd_response_finish() — no-op.
    mpd_response_finish(conn_);

    const enum mpd_error code = mpd_connection_get_error(conn_);
    if (code == MPD_ERROR_SUCCESS)
        return {};

    // get_server_error() валиден только для MPD_ERROR_SERVER — вне его он
    // утверждает ассертом.
    QString message = QString::fromUtf8(mpd_connection_get_error_message(conn_));
    if (code == MPD_ERROR_SERVER) {
        message = tr("MPD error %1: %2")
                      .arg(static_cast<int>(mpd_connection_get_server_error(conn_)))
                      .arg(message);
    }

    const MpdErrorAction action = classifyMpdError(static_cast<int>(code));
    mpd_connection_clear_error(conn_);

    LOG_WARN("MPD command failed ({}): {}",
             context ? context : "mpd", message);
    emit commandFailed(context ? tr("%1: %2").arg(QString::fromUtf8(context), message)
                              : message);

    // Осталась ошибка => недочитанный ответ: штатными средствами не лечится.
    if (action == MpdErrorAction::Reconnect
        || mpd_connection_get_error(conn_) != MPD_ERROR_SUCCESS) {
        dropAndReconnect();
    }

    return message;
}

Connection::Status Connection::fetchStatus()
{
    Status s;
    if (!conn_)
        return s;

    mpd_status *status = mpd_run_status(conn_);
    if (!status) {
        consumeError("status");
        return s;
    }
    s.state         = mpd_status_get_state(status);
    s.volume        = mpd_status_get_volume(status);
    s.songId        = mpd_status_get_song_id(status);
    s.songPos       = mpd_status_get_song_pos(status);
    s.queueLength   = mpd_status_get_queue_length(status);
    s.queueVersion  = mpd_status_get_queue_version(status);
    s.elapsed       = mpd_status_get_elapsed_time(status);
    s.totalDuration = mpd_status_get_total_time(status);
    s.bitRate       = mpd_status_get_kbit_rate(status);
    {
        const mpd_audio_format *af = mpd_status_get_audio_format(status);
        if (af) {
            s.sampleRate = af->sample_rate;
            s.bits       = af->bits;
            s.channels   = af->channels;
        }
    }
    s.repeat        = mpd_status_get_repeat(status);
    s.random        = mpd_status_get_random(status);
    s.single        = mpd_status_get_single(status);
    s.consume       = mpd_status_get_consume(status);
    s.crossfade     = mpd_status_get_crossfade(status);
    s.updateId      = mpd_status_get_update_id(status);

    mpd_status_free(status);
    return s;
}

mpd_entity *Connection::nextEntity()
{
    return conn_ ? mpd_recv_entity(conn_) : nullptr;
}

QList<QPair<QString, QString>> Connection::rawCommand(const QString &cmd)
{
    QList<QPair<QString, QString>> result;
    if (!conn_ || !connected_)
        return result;

    // Деструктор завершает ответ и снимает error-state — в том числе на ветках
    // с ранним return, где раньше соединение и оставалось клинить.
    ResponseScope scope(*this, "command");

    if (!mpd_send_command(conn_, cmd.toUtf8().constData(), nullptr))
        return {};

    // Read all response pairs
    while (auto *pair = mpd_recv_pair(conn_)) {
        result.append({ QString::fromUtf8(pair->name),
                        QString::fromUtf8(pair->value) });
        mpd_return_pair(conn_, pair);
    }

    if (!mpd_response_finish(conn_))
        return {};

    return result;
}

void Connection::pollStatus()
{
    // Соединение уже сброшено consumeError(); повторное подключение ведёт
    // reconnectTimer_.
    if (!isConnected())
        return;

    Status s = fetchStatus();
    bool changed = (s.state        != lastStatus_.state        ||
                    s.volume       != lastStatus_.volume       ||
                    s.songId       != lastStatus_.songId       ||
                    s.queueVersion != lastStatus_.queueVersion ||
                    s.elapsed      != lastStatus_.elapsed      ||
                    s.repeat       != lastStatus_.repeat       ||
                    s.random       != lastStatus_.random       ||
                    s.updateId     != lastStatus_.updateId);

    if (changed) {
        lastStatus_ = s;
        emit statusChanged(s);
    }

    // Адаптивный шаг: при воспроизведении тики нужны прогресс-бару (idle о
    // прошедших секундах не сообщает), в простое опрос — подстраховка, и пока
    // события приходят из слушателя, достаточно редкого тика.
    if (s.state == MPD_STATE_PLAY)
        pollTimer_->setInterval(kDefaultPollMs);
    else
        pollTimer_->setInterval(idleWatched_ ? kIdleWatchedPollMs : kStoppedPollMs);
}

void Connection::refreshNow()
{
    // Таймер не трогаем: pollStatus() сам выставит интервал по состоянию, а
    // остановка превратила бы разовый опрос в прекращение опроса вообще.
    if (!isConnected())
        return;

    pollStatus();
}

void Connection::setIdleWatched(bool watched)
{
    if (idleWatched_ == watched)
        return;

    idleWatched_ = watched;

    // При потере событий интервал возвращаем сразу: ждать следующий редкий тик,
    // чтобы начать опрашивать часто, — ровно тот промах, которого избегаем.
    if (!watched && isConnected()) {
        pollTimer_->setInterval(lastStatus_.state == MPD_STATE_PLAY ? kDefaultPollMs
                                                                   : kStoppedPollMs);
        refreshNow();   // всё, что случилось за время молчания слушателя
    }
}

bool Connection::reconnectPending() const
{
    return reconnectTimer_ && reconnectTimer_->isActive();
}

void Connection::setReconnectBaseDelay(int ms)
{
    reconnectBaseMs_ = ms > 0 ? ms : 0;
}

void Connection::dropAndReconnect()
{
    if (conn_) {
        mpd_connection_free(conn_);
        conn_ = nullptr;
    }
    const bool wasConnected = connected_;
    lastStatus_ = Status{};
    connected_ = false;
    pollTimer_->stop();

    if (wasConnected)
        emit disconnected();

    scheduleReconnect();
}

void Connection::scheduleReconnect()
{
    if (!reconnectTimer_) {
        reconnectTimer_ = new QTimer(this);
        reconnectTimer_->setSingleShot(true);
        connect(reconnectTimer_, &QTimer::timeout,
                this, &Connection::tryReconnect);
    }

    // База берётся из настроек («Server» → «Reconnect delay»), а не из
    // встроенной секунды: иначе спиннер в Preferences рисовал бы число, которое
    // никто не читает. Потолок — чтобы правка INI руками не превратила первую
    // попытку в получасовое ожидание.
    const int base = reconnectBaseMs_ > 0
        ? std::min(reconnectBaseMs_, kReconnectMaxMs) : kReconnectBaseMs;

    reconnectDelayMs_ = reconnectDelayMs_ <= 0
        ? base
        : std::min(reconnectDelayMs_ * 2, kReconnectMaxMs);

    LOG_INFO("Reconnecting to MPD in {} ms", reconnectDelayMs_);
    reconnectTimer_->start(reconnectDelayMs_);
}

// ── Async connect ──────────────────────────────────────────────────────────

void Connection::startAsyncConnect()
{
    // Отменить предыдущий watcher (если его будущее ещё не завершилось)
    if (connectWatcher_) {
        connectWatcher_->disconnect();
        connectWatcher_->cancel();
        connectWatcher_->deleteLater();
        connectWatcher_ = nullptr;
    }

    ++connectGen_;
    const int startedGen = connectGen_;

    auto *watcher = new QFutureWatcher<AsyncResult>(this);
    connect(watcher, &QFutureWatcher<AsyncResult>::finished, this,
            [this, watcher, startedGen]() {
        // Если с тех пор был ещё один connectToServer() или disconnect(),
        // watcher устарел — чистим и выходим.
        if (connectWatcher_ != watcher) {
            watcher->deleteLater();
            return;
        }
        connectWatcher_ = nullptr;

        const AsyncResult result = watcher->result();
        watcher->deleteLater();

        // Вторая проверка: генерация могла измениться между захватом
        // connectWatcher_ и чтением результата — при синхронном вызове
        // внутри этого лямбда-слота такого не случится, но страховка
        // лишней не бывает.
        if (startedGen != connectGen_)
            return;

        mpd_connection *conn = result.first;
        const QString error = result.second;

        if (conn) {
            conn_ = conn;
            connected_ = true;
            autoReconnecting_ = false;
            reconnectDelayMs_ = 0;
            if (reconnectTimer_)
                reconnectTimer_->stop();
            pollTimer_->start();
            LOG_INFO("Connected to MPD at {} (port {})",
                     host_.isEmpty() ? "<from environment>" : host_,
                     port_);
            emit connected();
        } else {
            failConnect(error);
        }
    });

    auto future = QtConcurrent::run([host = host_, port = port_,
                                     password = password_,
                                     timeoutMs = timeoutMs_]() {
        return doMpdConnectBlocking(host, port, password, timeoutMs);
    });
    watcher->setFuture(future);
    connectWatcher_ = watcher;
}

void Connection::onAsyncConnectFinished()
{
    // Заглушка: реальная обработка — в лямбде внутри startAsyncConnect().
    // Оставлен для связи сигнала watcher'а со слотом, если понадобится
    // переподключение вручную.
}

void Connection::tryReconnect()
{
    autoReconnecting_ = true;
    connectToServer(host_, port_, password_, timeoutMs_);
    // autoReconnecting_ остаётся true до завершения async-попытки:
    //   – успех → очищается в onAsyncConnectFinished;
    //   – неудача → очищается в failConnect (который зовёт scheduleReconnect).
}
