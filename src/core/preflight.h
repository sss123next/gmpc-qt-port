#pragma once

/**
 * @file preflight.h
 * @brief Каркас предпроверок: «есть ли чем делать работу, прежде чем звать пользователя».
 *
 * Проверка (PreflightCheck) отвечает на один вопрос — «жив ли эндпоинт»,
 * «есть ли программа в PATH», «хватает ли места» — и формулирует ответ
 * (PreflightFinding) вместе с тем, что с этим делать.  Регистр
 * (PreflightRunner) гоняет проверки по очереди и собирает отчёт.
 *
 * Как добавить новую проверку:
 *   1. потомок PreflightCheck: name() — идентификатор, по нему вызывающий
 *      спросит verdictOf(); label() — как назвать объект в диалоге;
 *      needs() — имена проверок, без которых эта не имеет смысла (регистр
 *      пропустит её молча); run(reply) обязан вызвать reply() ровно один раз;
 *   2. add(new MyCheck) там, где собирается набор для конкретной операции.
 *
 * Регистр намеренно не знает ни про стримы, ни про MPD и не производит ни
 * одной пользовательской строки: «без API ещё можно жить» — политика
 * вызывающего, а тексты принадлежат проверкам и вызывающему.  Так один и тот
 * же каркас годится и для предпроверки обновления стримов, и для проверки
 * перед загрузкой обложек.
 *
 * Порядок — последовательный, дешёвые и синхронные проверки первыми:
 * зависимым от них рано стартовать.  Суммарный тайм-аут (setTimeoutMs)
 * страхует от зависшей проверки — предпроверка не имеет права держать кнопку
 * нажатой вечно.
 */

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>
#include <functional>
#include <memory>
#include <vector>

/// Итог одной проверки.
enum class PreflightVerdict {
    Ok,        ///< всё в наличии, можно работать
    Degraded,  ///< часть работы не выполнится, но продолжать есть ради чего
    Fatal,     ///< продолжать нечем
    Skipped,   ///< проверка не запускалась (зависимость не прошла или тайм-аут)
};

/// Что проверка увидела и что с этим делать.  Тексты уже переведены: их
/// пишет проверка, каркас только раскладывает их по полочкам.
struct PreflightFinding {
    QString name;      ///< идентификатор проверки (не для показа)
    QString label;     ///< как назвать объект в диалоге
    PreflightVerdict verdict = PreflightVerdict::Ok;
    QString problem;   ///< что не так
    QString remedy;    ///< что сделать; пусто — если предложить нечего
    QString technical; ///< сырая деталь (код ответа, путь, вывод программы)
};

Q_DECLARE_METATYPE(PreflightFinding)

/// Одна проверка.  QObject ради сигнала completed() и ради tr().
class PreflightCheck : public QObject {
    Q_OBJECT
public:
    explicit PreflightCheck(QObject *parent = nullptr) : QObject(parent) {}

    /// Идентификатор для verdictOf().  Не переводится.
    virtual QString name() const = 0;

    /// Как назвать объект в диалоге («Radio-Browser API», «git»).
    virtual QString label() const = 0;

    /// Имена проверок, которые обязаны отработать в Ok, иначе эту надо
    /// пропускать (бессмысленно звать `git ls-remote`, когда git не нашли).
    /// Имя «requires» занятo ключевым словом C++20, отсюда «needs».
    virtual QStringList needs() const { return {}; }

    /** @brief Обязан вызвать @p reply ровно один раз — сейчас или позже.
     *  Звать можно из чужого потока: находка зарегистрируется на потоке
     *  регистра.  Молчание карается тайм-аутом прогона, а не зависанием. */
    virtual void run(std::function<void(PreflightFinding)> reply) = 0;

signals:
    /// Служебный: run() докладывает о находке через него, чтобы попасть на
    /// поток регистра.  Напрямую его никто не трогает.
    void completed(PreflightFinding finding);
};

/// Результат прогона: находки в порядке запуска проверок.
class PreflightReport {
public:
    void add(PreflightFinding finding);

    /// Verdict проверки по имени; Skipped, если такой проверки не было.
    PreflightVerdict verdictOf(const QString &name) const;

    const QVector<PreflightFinding> &findings() const { return findings_; }

    /// Строки для диалога: «• <label>: <problem> — <remedy>».  Ok молчит,
    /// Skipped без текста тоже: пользователю неинтересно, о чём мы не
    /// успели побеспокоиться.
    QStringList problemLines() const;

    /// Строки для списка «что в порядке»: «✓ <label>».
    QStringList okLines() const;

private:
    QVector<PreflightFinding> findings_;
};

/// Прогон набора проверок.  finished() — ровно один раз, даже если какая-то
/// проверка не ответила: она попадает в отчёт как Skipped.
class PreflightRunner final : public QObject {
    Q_OBJECT
public:
    explicit PreflightRunner(QObject *parent = nullptr);
    ~PreflightRunner() override;

    /// Проверки выполнятся в порядке добавления.
    void add(std::unique_ptr<PreflightCheck> check);

    /// Суммарный запас на весь прогон.  Ставится до start().
    void setTimeoutMs(int ms) { timeoutMs_ = ms; }

    /// Текст для проверки, которая не успела ответить (его переводит
    /// вызывающий — каркас строк не пишет).
    void setTimeoutText(const QString &text) { timeoutText_ = text; }

    /// Запуск.  Повторный вызов во время прогона игнорируется.
    void start();

    bool isRunning() const { return running_; }
    const PreflightReport &report() const { return report_; }

signals:
    void finished();

private:
    void runNext();
    void onTimeout();
    void finish();
    int count() const { return static_cast<int>(checks_.size()); }

    struct Entry {
        std::unique_ptr<PreflightCheck> check;
        PreflightFinding finding;
        Entry() = default;
        Entry(Entry &&) = default;
        Entry &operator=(Entry &&) = default;
    };

    // Не QVector: Entry перемещаем, но не копируем (в нём unique_ptr),
    // а QVector при росте требует именно копирования.
    std::vector<Entry> checks_;
    PreflightReport report_;
    int index_ = 0;
    /// Слот проверки, ждущей ответа; -1 — таких нет. Тайм-аут обязан закрыть
    /// и её: index_ к моменту зависания уже указывает на следующий слот.
    int runningSlot_ = -1;
    bool running_ = false;
    int timeoutMs_ = 30000;
    QString timeoutText_;
    class Watchdog;
    Watchdog *watchdog_ = nullptr;
};
