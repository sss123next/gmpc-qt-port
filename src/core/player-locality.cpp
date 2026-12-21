/**
 * @file player-locality.cpp
 * @brief Фоновая проба «файлы плеера — здесь ли они» и вердикт по её результатам.
 */

#include "player-locality.h"

#include "core/mpd-process.h"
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

/** @brief Путь Windows с диском: «C:/…», «C:\…», «C:».
 *
 *  Проверка идёт уже по `QDir::cleanPath`, а он на Windows переводит `\` в `/` —
 *  из-за чего прежний фильтр, смотревший на ведущий `\`, не срабатывал никогда.
 *  UNC (`\\server\share`) в такую нормализацию превращается в `//server/share` и
 *  отсекается проверкой на ведущий слэш.
 */
bool hasDriveLetter(const QString &cleaned)
{
    return cleaned.size() >= 2 && cleaned.at(1) == QLatin1Char(':')
        && cleaned.at(0).isLetter();
}

/** @brief Существует ли относительный путь библиотеки, включая файлы-контейнеры.
 *
 *  MPD индексирует и содержимое архивов (`zipfs`), и тогда URI идёт сквозь ФАЙЛ:
 *  «set.zip/Inside/track.mp3». Обычный exists() такого пути не находит — каталога с
 *  именем архива нет, — и местному плееру хватало одного archived образца, чтобы
 *  получить ложное «Remote» при целой библиотеке на месте. Доказательство здесь чуть
 *  слабее обычного и состоит в том, что контейнер лежит здесь: глубже мы не видим, не
 *  распаковывая, а имя файла внутри архива так же легко совпасть не может, как и обычно.
 */
bool existsThroughContainer(const QDir &music, const QString &clean)
{
    const QStringList parts = clean.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return false;

    QString current = music.path();
    for (int i = 0; i + 1 < parts.size(); ++i) {
        current = QDir(current).absoluteFilePath(parts.at(i));
        const QFileInfo info(current);
        if (!info.exists())
            return false;   // каталога нет — это настоящая оплошность, а не архив
        if (info.isFile())
            return true;    // всё остальное лежит внутри этого файла-контейнера
    }

    return QFileInfo(QDir(current).absoluteFilePath(parts.last())).exists();
}

const char *reasonName(PlayerLocality::Reason r)
{
    using R = PlayerLocality::Reason;
    switch (r) {
    case R::None:                    return "None";
    case R::MusicDirectoryUnknown:   return "MusicDirectoryUnknown";
    case R::MusicDirectoryUnreadable:return "MusicDirectoryUnreadable";
    case R::NothingToCheck:          return "NothingToCheck";
    case R::ServerError:             return "ServerError";
    }
    return "?";
}

} // namespace

class PlayerLocality::Worker : public QObject {
    Q_OBJECT
public:
    explicit Worker(std::shared_ptr<std::atomic<quint64>> generation)
        : generation_(std::move(generation)) {}

    /// Выполняется в потоке worker'а (через queued invokeMethod из refresh()).
    void run(quint64 id, const MpdEndpoint &endpoint, const QString &configuredDir,
             const std::function<MpdProcessInfo()> &processProbe)
    {
        if (isStale(id))
            return;   // пока задача стояла в очереди, подключение сменилось

        // Разведка адреса (интерфейсы, резолвер) блокирует — поэтому она здесь, а не
        // в GUI-потоке. Признак подсказочный: см. host-affinity.h.
        const HostAffinity affinity = hostaffinity::classifyConnectedHost(endpoint.host);
        QString dir = configuredDir;

        // Каталог живёт в одной настройке на все подключения (`server/musicDirectory`),
        // поэтому в нём переживает переезд между серверами: путь, отданный прежним
        // MPD, здесь читаться не может и раньше выносил местному плееру «Remote» до
        // всякой проверки. Конфиг самого процесса надёжнее — он относится ровно к
        // этому экземпляру MPD. Волю пользователя не перекрываем: подменяем только
        // тот каталог, которого на этой машине всё равно нет.
        const bool configuredHere = !dir.isEmpty() && QDir(dir).exists();
        if (!configuredHere && affinity != HostAffinity::DifferentHost) {
            // Каталога нет ни в Preferences, ни в настройке сервера (либо он чужой).
            // Если MPD работает на этой машине, его music_directory лежит в конфиге,
            // с которым он сам запустился, — единственный путь, не угаданный нами.
            const MpdProcessInfo proc = processProbe();
            LOG_INFO("locality #{}: music directory from local process {} [{}]: {}", id,
                     proc.pid, proc.confPath.isEmpty() ? QStringLiteral("no config read")
                                                       : proc.confPath,
                     proc.musicDirectory.isEmpty() ? QStringLiteral("not found")
                                                   : proc.musicDirectory);
            if (!proc.note.isEmpty())
                LOG_INFO("locality #{}: process probe: {}", id, proc.note);
            if (!proc.musicDirectory.isEmpty()) {
                if (!dir.isEmpty())
                    LOG_INFO("locality #{}: configured «{}» is not readable here — going "
                             "with the mpd process directory", id, dir);
                dir = proc.musicDirectory;
            }
        } else if (!dir.isEmpty()) {
            LOG_INFO("locality #{}: using configured music directory: {}", id, dir);
        }

        PlayerLocality::State out;
        out.musicDir = dir;
        out.affinity = affinity;

        if (dir.isEmpty()) {
            // Каталога нет ни в Preferences, ни в ответе сервера, ни в конфиге
            // местного MPD. Это не «далеко» — локальные файлы просто неизвестно где,
            // и round trip за выборкой ничего не добавит: сверять пути не с чем.
            out.verdict = PlayerLocality::Verdict::Unknown;
            out.reason = PlayerLocality::Reason::MusicDirectoryUnknown;
            LOG_INFO("locality #{}: music directory unknown ({})", id,
                     hostaffinity::describe(affinity));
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
            out.reason = PlayerLocality::Reason::ServerError;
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

        out = PlayerLocality::classify(dir, uris, readError);
        out.affinity = affinity;

        // «Remote» — утверждение о том, где живёт плеер, а не о том, что у нас не
        // вышло прочитать диск. Доказательство чужой машины одно: адрес сервера этой
        // машине не принадлежит (DifferentHost). Непрочитываемый каталог про адрес
        // не говорит ничего — он одинаково подходит и чужому серверу, и местному
        // MPD, чей конфиг мы прочесть не смогли (сервис под LocalSystem закрыт для
        // ReadProcessMemory из обычной сессии), и отцепленному диску. Оставлять за
        // таким случаем слово «Remote» — значит во второй раз вынести ложный приговор
        // местному плееру; здесь он становится вопросом, а не точкой.
        if (out.verdict == PlayerLocality::Verdict::Remote
            && out.reason == PlayerLocality::Reason::MusicDirectoryUnreadable
            && affinity != HostAffinity::DifferentHost) {
            out.verdict = PlayerLocality::Verdict::Unknown;
            LOG_INFO("locality #{}: «{}» is unreadable here but the server is {} — "
                     "not calling it Remote", id, dir, hostaffinity::describe(affinity));
        }

        LOG_INFO("locality #{}: {} ({}) — {} из {} прочиталось ({}){}", id,
                 out.verdict == PlayerLocality::Verdict::Local ? "local"
                     : out.verdict == PlayerLocality::Verdict::Remote ? "remote"
                                                                      : "unknown",
                 reasonName(out.reason),
                 out.matched, out.sampled,
                 hostaffinity::describe(out.affinity),
                 readError.isEmpty() ? QString() : QStringLiteral(" с ошибкой"));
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

void PlayerLocality::setProcessProbe(std::function<MpdProcessInfo()> probe)
{
    processProbe_ = std::move(probe);
}

void PlayerLocality::refresh()
{
    if (!endpoint_.isValid())
        return;

    const quint64 id = beginRequest();
    const MpdEndpoint endpoint = endpoint_;
    const QString musicDir = musicDir_;
    // Разрешаем шов здесь, а не в worker'е: тот не должен знать, что умеет быть
    // подменённым, — и не должен звать метод этого объекта из чужого потока.
    const std::function<MpdProcessInfo()> processProbe =
        processProbe_ ? processProbe_ : std::function<MpdProcessInfo()>(mpdprocess::discover);
    Worker *worker = worker_;
    QMetaObject::invokeMethod(worker_, [worker, id, endpoint, musicDir, processProbe] {
        worker->run(id, endpoint, musicDir, processProbe);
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
        s.reason = Reason::ServerError;
        return s;
    }

    if (dir.isEmpty()) {
        // Неизвестно, где искать, — а не «плеер далеко». Разница для пользователя
        // практическая: здесь он может указать каталог в Preferences, а «Remote»
        // ничего не предлагает и выглядит как приговор.
        s.verdict = Verdict::Unknown;
        s.reason = Reason::MusicDirectoryUnknown;
        return s;
    }

    const QDir music(dir);
    if (!music.exists()) {
        // Каталог назван (пользователем или конфигом), но здесь его нет. Для чтения
        // диска это «далеко» честно: путей сервера мы не увидим. А вот почему — в
        // причине: чаще всего каталог относится к другой машине либо не примонтирован.
        // INFO, а не DEBUG: в релизной сборке DEBUG вырезан, а именно эта ветка и
        // ставит ложное «Remote» над местным плеером — без неё пользователь видит
        // приговор и ни одной зацепки, каким каталогом его вынесли.
        LOG_INFO("locality classify: music dir «{}» does not exist here — Remote", dir);
        s.verdict = Verdict::Remote;
        s.reason = Reason::MusicDirectoryUnreadable;
        return s;
    }

    int checkable = 0;
    int filtered = 0;
    QString firstMiss;      // путь, который не прочитался, — главная зацепка при «Remote»
    for (const QString &uri : uris) {
        const QString clean = QDir::cleanPath(uri);
        // URI обязан быть путём внутри music_directory (так и отдаёт listall). Всё,
        // что из каталога наружу или вообще не путь, проверкой не является — считать
        // его совпадением нельзя. Потоки живут в базе наравне с файлами: в очереди и
        // в плейлистах их больше, чем можно подумать, и «тут есть http://…» — не
        // довод ни за, ни против локальности.
        //
        // Абсолютный путь опаснее прочих: на Windows absoluteFilePath() отдал бы его
        // как есть, и файл вне библиотеки («C:/Windows/win.ini») засчитался бы
        // прочитанным — «локальный плеер» на пустом месте.
        if (clean.isEmpty() || clean.startsWith(QLatin1Char('.'))
            || clean.startsWith(QLatin1Char('/'))
            || clean.startsWith(QLatin1Char('\\'))
            || hasDriveLetter(clean)
            || clean.contains(QLatin1String("://"))) {
            ++filtered;
            continue;
        }

        ++checkable;
        const QString abs = music.absoluteFilePath(clean);
        if (existsThroughContainer(music, clean))
            ++s.matched;
        else if (firstMiss.isEmpty())
            firstMiss = abs;
    }
    s.sampled = checkable;
    // INFO: этот отчёт — единственное, что отличает «каталог чужой» от «каталог свой,
    // но индекс отстаёт от диска», и собираться он должен и в релизной сборке.
    LOG_INFO("locality classify: «{}» — {} URI total, {} filtered, {} checkable, "
             "{} matched — {} ({})",
             dir, uris.size(), filtered, checkable, s.matched,
             (checkable > 0 && s.matched == checkable) ? "LOCAL" : "REMOTE",
             firstMiss.isEmpty() ? QStringLiteral("no misses")
                                 : QStringLiteral("first miss: %1").arg(firstMiss));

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
    if (checkable == 0) {
        // Проверять нечем: база пуста либо в ней одни потоки/чужие пути. Локальных
        // обложек в такой базе нет, поэтому диск закрыт, но утверждать про «далеко»
        // не на чем — причина говорит об этом прямо.
        s.verdict = Verdict::Remote;
        s.reason = Reason::NothingToCheck;
        return s;
    }

    s.verdict = s.matched == checkable ? Verdict::Local : Verdict::Remote;
    return s;
}

#include "player-locality.moc"
