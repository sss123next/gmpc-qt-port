/**
 * @file player-locality.cpp
 * @brief Фоновая проба «файлы плеера — здесь ли они» и вердикт по её результатам.
 */

#include "player-locality.h"

#include "core/mpd-server-reads.h"
#include "tools/log.h"

#include <QDir>
#include <QFileInfo>
#include <QMetaObject>
#include <QTimer>

#include <mpd/client.h>

namespace {

/// Сколько файлов просим у сервера. Двух хватает, чтобы отличить своё дерево от
/// чужого с тем же именем каталога, третий — страховка от редкого совпадения имён.
constexpr int kSampleFiles = 3;

/// Пауза перед повторной пробой после `database`. Перестройка базы шумит событиями
/// пачками, а выборка, снятая в середине обновления, неполная — ровно то, из-за чего
/// проба и дала «далеко». 30 с хватает на обычный `update`, а цена просрочки — ещё
/// одно событие, которое поставит пробу заново.
constexpr int kRetryMs = 30000;

/// handle освобождается на любом выходе из пробы, включая ранний return.
struct ConnectionGuard {
    mpd_connection *conn = nullptr;
    ~ConnectionGuard() { if (conn != nullptr) mpd_connection_free(conn); }
};

} // namespace

class PlayerLocality::Worker : public QObject {
    Q_OBJECT
public:
    explicit Worker(std::shared_ptr<std::atomic<quint64>> generation)
        : generation_(std::move(generation)) {}

    /// Выполняется в потоке worker'а (через queued invokeMethod из refresh()).
    void run(quint64 id, const MpdEndpoint &endpoint, const QString &musicDir)
    {
        if (isStale(id))
            return;   // пока задача стояла в очереди, подключение сменилось

        PlayerLocality::State out;

        if (musicDir.isEmpty()) {
            // Каталога нет ни в Preferences, ни в ответе сервера: читать локально
            // нечего независимо от того, где живёт плеер. Round trip за этим тратать
            // не на что.
            out.verdict = PlayerLocality::Verdict::Remote;
            out.musicDir = musicDir;
            LOG_DEBUG("locality #{}: music directory unknown", id);
            emit probed(id, out);
            return;
        }

        QString connectError;
        ConnectionGuard guard;
        guard.conn = openMpdConnection(endpoint, &connectError);
        if (guard.conn == nullptr) {
            // До сервера не достучались — о его файлах неизвестно ровно ничего.
            // Писать «удалённый» значило бы выдумывать вердикт из обрыва связи.
            out.verdict = PlayerLocality::Verdict::Unknown;
            out.musicDir = musicDir;
            out.error = connectError;
            emit probed(id, out);
            return;
        }

        QStringList uris;
        QString readError;
        // Одна команда на весь заход: `listall` рекурсивен на стороне сервера, так что
        // за файлом из «Artist/Album/файл» не надо спускаться самим и платить round
        // trip за каждый уровень дерева. Ответ бросаем на трёх URI — база целиком не
        // нужен, а handle после обрыва годится только на закрытие (он и закрывается).
        if (!mpdread::dbFiles(guard.conn, kSampleFiles, uris, &readError))
            uris.clear();

        out = PlayerLocality::classify(musicDir, uris, readError);
        LOG_DEBUG("locality #{}: {} — {} из {} прочиталось{}", id,
                  out.verdict == PlayerLocality::Verdict::Local ? "local"
                      : out.verdict == PlayerLocality::Verdict::Remote ? "remote"
                                                                       : "unknown",
                  out.matched, out.sampled,
                  readError.isEmpty() ? "" : " с ошибкой");
        emit probed(id, out);
    }

signals:
    void probed(quint64 requestId, const PlayerLocality::State &state);

private:
    [[nodiscard]] bool isStale(quint64 id) const
    {
        return id != generation_->load(std::memory_order_acquire);
    }

    std::shared_ptr<std::atomic<quint64>> generation_;
};

// ── Пробник ──────────────────────────────────────────────────────────────────

PlayerLocality::PlayerLocality(QObject *parent)
    : QObject(parent), thread_(new QThread(this))
{
    qRegisterMetaType<State>();

    generation_ = std::make_shared<std::atomic<quint64>>(0);
    worker_ = new Worker(generation_);
    worker_->moveToThread(thread_);

    // Фильтр по номеру пробы здесь, а не в приёмнике: worker может ответить на
    // отменённую пробу, и этот ответ не должен дойти до интерфейса.
    connect(worker_, &Worker::probed, this, [this](quint64 id, const State &state) {
        if (isStale(id))
            return;
        state_ = state;
        emit stateChanged(state);
    });

    // Одиночный и не переставляемый: пачка `database` от идущей перестройки должна
    // дать одну пробу, а не пробу на каждое событие.
    retry_ = new QTimer(this);
    retry_->setObjectName(QStringLiteral("locality-retry"));
    retry_->setSingleShot(true);
    retry_->setInterval(kRetryMs);
    connect(retry_, &QTimer::timeout, this, &PlayerLocality::refresh);

    thread_->start();
}

PlayerLocality::~PlayerLocality()
{
    // Отменяем живую пробу и ждём, пока worker закроет своё соединение: после
    // wait() он гарантированно не трогает наши члены.
    generation_->fetch_add(1, std::memory_order_acq_rel);
    thread_->quit();
    if (!thread_->wait(5000))
        LOG_WARN("PlayerLocality: worker-поток не завершился за 5 с");

    delete worker_;
}

void PlayerLocality::setEndpoint(const MpdEndpoint &endpoint)
{
    // Сменившийся сервер делает текущую пробу чужой, а старый вердикт — неверным:
    // каталог прежней машины здесь может читаться, а на новой — нет.
    if (endpoint_ == endpoint)
        return;
    endpoint_ = endpoint;
    retry_->stop();   // отложенная проба была про прежний сервер
    generation_->fetch_add(1, std::memory_order_acq_rel);
}

void PlayerLocality::setMusicDir(const QString &dir)
{
    musicDir_ = dir;
}

void PlayerLocality::refresh()
{
    if (!endpoint_.isValid())
        return;

    const quint64 id = beginRequest();
    const MpdEndpoint endpoint = endpoint_;
    const QString musicDir = musicDir_;
    Worker *worker = worker_;
    QMetaObject::invokeMethod(worker_, [worker, id, endpoint, musicDir] {
        worker->run(id, endpoint, musicDir);
    }, Qt::QueuedConnection);
}

void PlayerLocality::reset()
{
    retry_->stop();
    generation_->fetch_add(1, std::memory_order_acq_rel);
    state_ = State{};
    emit stateChanged(state_);
}

void PlayerLocality::databaseChanged()
{
    if (!reprobeOnDatabase(state_))
        return;
    if (retry_->isActive())
        return;
    retry_->start();
}

quint64 PlayerLocality::beginRequest()
{
    return generation_->fetch_add(1, std::memory_order_acq_rel) + 1;
}

bool PlayerLocality::isStale(quint64 requestId) const
{
    return requestId != generation_->load(std::memory_order_acquire);
}

PlayerLocality::State PlayerLocality::classify(const QString &dir,
                                               const QStringList &uris,
                                               const QString &error)
{
    State s;
    s.musicDir = dir;
    s.error = error;

    if (!error.isEmpty()) {
        // Команды не прошли — доказательств нет ни за, ни против; интерфейс честно
        // покажет причину вместо выдуманного вердикта.
        s.verdict = Verdict::Unknown;
        return s;
    }

    const QDir music(dir);
    if (dir.isEmpty() || !music.exists()) {
        LOG_DEBUG("locality classify: music dir «{}» {} — treating as Remote",
                  dir, dir.isEmpty() ? "empty" : "does not exist");
        s.verdict = Verdict::Remote;
        return s;
    }

    int checkable = 0;
    int filtered = 0;
    for (const QString &uri : uris) {
        const QString clean = QDir::cleanPath(uri);
        // URI обязан быть путём внутри music_directory (так и отдаёт listall). Всё,
        // что из каталога наружу или вообще не путь, проверкой не является — считать
        // его совпадением нельзя. Потоки живут в базе наравне с файлами: в очереди и
        // в плейлистах их больше, чем можно подумать, и «тут есть http://…» — не
        // довод ни за, ни против локальности.
        if (clean.isEmpty() || clean.startsWith(QLatin1Char('.'))
            || clean.startsWith(QLatin1Char('/'))
            || clean.contains(QLatin1String("://"))) {
            ++filtered;
            continue;
        }

#ifdef Q_OS_WIN
        // Windows: абсолютные пути с ведущим '\' (корень диска) или буквой диска
        // (X:\...) не являются относительными URI внутри music_directory.
        if (clean.startsWith(QLatin1Char('\\'))) {
            ++filtered;
            continue;
        }
        // Буква диска: "X:" или "X:\" (и "X:/" после cleanPath — но cleanPath
        // на Windows нормализует / в \, так что проверяем '\\').
        if (clean.length() >= 2 && clean.at(1) == QLatin1Char(':')
            && (clean.length() == 2 || clean.at(2) == QLatin1Char('\\'))) {
            ++filtered;
            continue;
        }
#endif

        ++checkable;
        if (QFileInfo::exists(music.absoluteFilePath(clean)))
            ++s.matched;
    }
    s.sampled = checkable;
    LOG_DEBUG("locality classify: {} URI total, {} filtered, {} checkable, {} matched — {}",
              uris.size(), filtered, checkable, s.matched,
              (checkable > 0 && s.matched == checkable) ? "LOCAL" : "REMOTE");

    // Обязаны прочесться все образцы, и хотя бы один должен быть. Выборка взята из
    // индекса MPD — это то, что плеер сам записал в свою базу, т.е. его собственное
    // представление о дереве. Непрочитавшийся образец — чужое дерево с тем же именем
    // каталога либо отцепленный диск; читать по этим путям нельзя в обоих случаях.
    //
    // Строгость здесь не самоцель, а страховка с известной ценой: индекс отстаёт от
    // диска (замер: удалённый файл остаётся в `listall` до `update`, и сам `update`
    // асинхронен), так что один свежий URI способен дать ложное «далеко». Платим за
    // это закрытым диском, а не чужой обложкой — и переждём: `database` вернёт пробу
    // в очередь (см. reprobeOnDatabase), досканированная база отдаст уже свои файлы.
    //
    // Пустая выборка — тот же Remote, но поставленный вообще не на чём: локальных
    // обложек в пустой базе не бывает, а такую базу чаще просто ещё не строили.
    s.verdict = (checkable > 0 && s.matched == checkable) ? Verdict::Local
                                                          : Verdict::Remote;
    return s;
}

#include "player-locality.moc"
