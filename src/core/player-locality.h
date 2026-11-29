#pragma once

/**
 * @file player-locality.h
 * @brief читает ли эта машина файлы того же плеера, к которому подключились.
 *
 * Знание нужно метаданным до первого запроса: обложку из папки песни и теги самого
 * файла имеет смысл читать только когда music_directory — путь этой же машины. Имя
 * каталога об этом не скажет: на удалённом сервере он выглядит ровно так же, как
 * локальный, а у локального MPD, смонтированного на чужой расшаренный каталог, —
 * наоборот. Поэтому проверка фактическая: каталог здесь открывается, и файлы, которые
 * сервер сам записал в свою базу, существуют на диске тут.
 *
 * Вердикт считается один раз на подключение и живёт до обрыва: за время сессии файлы
 * не переезжают, а каждая проба стоит round trip. На новом подключении — в том числе
 * после авто-реконнекта — проба идёт заново. Одно исключение: «удалённый» ставится по
 * индексу MPD, а индекс отстаёт от диска в обе стороны (замер на 0.25.0: `listall`
 * отдаёт уже удалённый файл, а несведённого ещё не отдаёт; сам `update` асинхронен).
 * Такой вердикт переживёт ближайшее `database` и будет переснят — см. reprobeOnDatabase.
 */

#include <QObject>
#include <QString>
#include <QStringList>
#include <QThread>

#include <atomic>
#include <memory>

#include "core/mpd-endpoint.h"

class QTimer;

/// Состояние «локальный плеер / удалённый плеер» на время сессии.
class PlayerLocality : public QObject {
    Q_OBJECT
public:
    enum class Verdict {
        Unknown,  ///< проба не состоялась: сервер не ответил на команды
        Local,    ///< music_directory читается здесь — локальные чтения разрешены
        Remote,   ///< читается не здесь — локальные чтения надо пропускать
    };
    Q_ENUM(Verdict)

    /// Итог пробы: вердикт и всё, чем он объясняется (в лог и в подсказку).
    struct State {
        Verdict verdict = Verdict::Unknown;
        QString musicDir;   ///< каталог, который проверяли
        int sampled = 0;    ///< сколько URI проверили
        int matched = 0;    ///< из них прочиталось на этом диске
        QString error;      ///< отказ сервера, если он был
    };

    explicit PlayerLocality(QObject *parent = nullptr);
    ~PlayerLocality() override;

    /// Адрес сервера, на котором идёт проба (`config` GUI-потоку не отдаётся).
    void setEndpoint(const MpdEndpoint &endpoint);

    /// Что проверяем: каталог из Preferences либо отданный сервером `music_directory`.
    void setMusicDir(const QString &dir);

    /// Запустить пробу. Повторный вызов делает прежний ответ недействительным.
    void refresh();

    /** @brief Перестройка базы на сервере: есть повод попробовать ещё раз.
     *
     *  Касается только «удалённого» — он единственный может быть следствием
     *  отставшего индекса (см. reprobeOnDatabase). Ставится не сразу, а по таймеру:
     *  события `database` идут пачками, пока идёт перестройка, и брать выборку в её
     *  середине — всё равно что получить пустую.
     */
    void databaseChanged();

    /// Отменить пробу и забыть вердикт — на рассоединении.
    void reset();

    [[nodiscard]] const State &state() const { return state_; }

    /// Разрешены ли чтения с диска. Unknown намеренно считается запретом: обложку
    /// из чужого каталога достать дороже, чем не достать вовсе.
    [[nodiscard]] bool diskReadsAllowed() const { return state_.verdict == Verdict::Local; }

    /** @brief Ставить ли этому вердикту пробу в очередь на следующее `database`.
     *
     *  Все «удалённые», без исключений. Причина — замер на MPD 0.25.0: `listall` и
     *  `lsinfo` отдают индекс, а индекс отстаёт от диска в обе стороны. Файла на месте
     *  нет (`rm` — и URI всё ещё в ответе, с `Last-Modified` из базы), файла на диске
     *  уже нет, а `update` с 0.23 ещё и асинхронный: `updating_db: N` возвращается
     *  сразу, до того как обход дошёл. Значит непрочитавшийся URI — не обязательно
     *  чужое дерево: это может быть недавнее удаление, неотмонтированный диск либо
     *  половина библиотеки, до которой обход ещё не дошёл. Диск от этого не
     *  открываем (вердикт прежний), но как только плеер досканирует, проба станет
     *  честной.
     *
     *  Local не перепробуем: он уже опровергнут быть не может, а события `database`
     *  будут идти и дальше — гонять round trip ради вердикта, который не изменится.
     */
    static bool reprobeOnDatabase(const State &state)
    {
        return state.verdict == Verdict::Remote;
    }

    /** @brief Вердикт по каталогу и выборке URI — без MPD, без потоков.
     *  @param dir    проверяемый каталог (может быть пустым)
     *  @param uris   файлы, которые сервер держит в своей базе
     *  @param error  отказ сервера; пусто, если команды прошли
     *
     *  Решение вынесено из worker'а потому, что оно и есть вся проверка: остальное —
     *  транспорт. Так его можно проверить без игрушечного сервера.
     */
    static State classify(const QString &dir, const QStringList &uris,
                          const QString &error);

signals:
    void stateChanged(const PlayerLocality::State &state);

private:
    /// Пробует сервер в своём потоке: блокирующий MPD-read в GUI-потоке — это
    /// подвешенное окно на время round trip до другого конца света.
    class Worker;

    MpdEndpoint endpoint_;
    QString musicDir_;
    State state_;

    QThread *thread_ = nullptr;
    Worker *worker_ = nullptr;
    /// Отложенная повторная проба. Ставится на `database` и не переставляется, пока
    /// шумит перестройка: иначе на пачке событий проба пошла бы на половину базы.
    QTimer *retry_ = nullptr;
    /// Номер пробы: вырос — прежние ответы больше не нам (см. server-info-loader.h).
    std::shared_ptr<std::atomic<quint64>> generation_;

    quint64 beginRequest();
    [[nodiscard]] bool isStale(quint64 requestId) const;
};

Q_DECLARE_METATYPE(PlayerLocality::State)
