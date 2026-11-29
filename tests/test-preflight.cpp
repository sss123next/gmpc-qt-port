#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "core/preflight.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <memory>

/**
 * Каркас предпроверок проверяется на подставных проверках: настоящие
 * (git, radio-browser) требуют сети и PATH, а здесь важны правила регистра —
 * порядок, зависимости, единственность ответа и тайм-аут.
 */

namespace {

/// Ответ сразу, в том же вызове run().
class ImmediateCheck final : public PreflightCheck
{
public:
    ImmediateCheck(QString name, PreflightVerdict v, QStringList need = {})
        : name_(std::move(name)), verdict_(v), need_(std::move(need)) {}

    QString name() const override { return name_; }
    QString label() const override { return name_.toUpper(); }
    QStringList needs() const override { return need_; }

    void run(std::function<void(PreflightFinding)> reply) override
    {
        PreflightFinding f;
        f.name = name_;
        f.label = label();
        f.verdict = verdict_;
        if (verdict_ != PreflightVerdict::Ok) {
            f.problem = QStringLiteral("%1 лежит").arg(name_);
            f.remedy = QStringLiteral("почини %1").arg(name_);
        }
        order.append(name_);
        reply(f);
    }

    static QStringList order;

private:
    QString name_;
    PreflightVerdict verdict_;
    QStringList need_;
};

QStringList ImmediateCheck::order;

/// Ответ позже — как сетевая проверка: только после поворота цикла событий.
class DeferredCheck final : public PreflightCheck
{
public:
    explicit DeferredCheck(QString name) : name_(std::move(name)) {}

    QString name() const override { return name_; }
    QString label() const override { return name_.toUpper(); }

    void run(std::function<void(PreflightFinding)> reply) override
    {
        ImmediateCheck::order.append(name_);
        QTimer::singleShot(0, this, [this, reply]() {
            PreflightFinding f;
            f.name = name_;
            f.verdict = PreflightVerdict::Ok;
            reply(f);
        });
    }

private:
    QString name_;
};

/// Молчит вечно — так ведёт себя зависшая проверка.
class SilentCheck final : public PreflightCheck
{
public:
    explicit SilentCheck(QString name) : name_(std::move(name)) {}
    QString name() const override { return name_; }
    QString label() const override { return name_.toUpper(); }
    void run(std::function<void(PreflightFinding)>) override {}

private:
    QString name_;
};

/**
 * Дожидается finished() — либо страховочного таймера, если прогон не закрылся.
 * Пустой цикл на processEvents не годится: тот не спит, а опрашивает очередь,
 * и таймер регистра при «прогоне вслепую» просто не успевает наступить.
 */
bool runToEnd(PreflightRunner &runner, int budgetMs = 3000)
{
    bool finished = false;
    QEventLoop loop;
    QObject::connect(&runner, &PreflightRunner::finished,
                     [&loop, &finished]() {
                         finished = true;
                         loop.quit();
                     });
    QTimer bail;
    bail.setSingleShot(true);
    QObject::connect(&bail, &QTimer::timeout, &loop, &QEventLoop::quit);
    bail.start(budgetMs);
    runner.start();
    if (runner.isRunning())
        loop.exec();
    return finished;
}

const PreflightReport *runUntilFinished(PreflightRunner &runner)
{
    CHECK(runToEnd(runner));
    return &runner.report();
}

} // namespace

TEST_CASE("preflight: порядок, отчёт и verdictOf")
{
    ImmediateCheck::order.clear();
    PreflightRunner runner;
    runner.setTimeoutMs(2000);
    runner.add(std::make_unique<ImmediateCheck>("git", PreflightVerdict::Ok));
    runner.add(std::make_unique<ImmediateCheck>("api", PreflightVerdict::Fatal));

    const PreflightReport *r = runUntilFinished(runner);

    CHECK(ImmediateCheck::order == QStringList({"git", "api"}));
    CHECK_FALSE(runner.isRunning());
    CHECK(r->findings().size() == 2);
    CHECK(r->verdictOf("git") == PreflightVerdict::Ok);
    CHECK(r->verdictOf("api") == PreflightVerdict::Fatal);
    // Проверки с таким именем не было — не надо врать, что она прошла.
    CHECK(r->verdictOf("нет-такой") == PreflightVerdict::Skipped);
}

TEST_CASE("preflight: зависимая проверка не стартует без зависимости")
{
    ImmediateCheck::order.clear();
    PreflightRunner runner;
    runner.setTimeoutMs(2000);
    runner.add(std::make_unique<ImmediateCheck>("git", PreflightVerdict::Fatal));
    runner.add(std::make_unique<ImmediateCheck>("repo", PreflightVerdict::Ok,
                                                QStringList{"git"}));
    runner.add(std::make_unique<ImmediateCheck>("после", PreflightVerdict::Ok,
                                                QStringList{"repo"}));

    const PreflightReport *r = runUntilFinished(runner);

    // Запустилась только первая: остальные блокированы, и цепочка блокируется
    // транзитивно — repo не Ok, значит и «после» не стартует.
    CHECK(ImmediateCheck::order == QStringList({"git"}));
    CHECK(r->verdictOf("repo") == PreflightVerdict::Skipped);
    CHECK(r->verdictOf("после") == PreflightVerdict::Skipped);
    // Skipped без текста пользователя не касается.
    CHECK(r->problemLines().size() == 1);
    CHECK(r->problemLines().first().contains("GIT"));
    CHECK(r->problemLines().first().contains("почини git"));
}

TEST_CASE("preflight: проверка отвечает после поворота цикла событий")
{
    ImmediateCheck::order.clear();
    PreflightRunner runner;
    runner.setTimeoutMs(2000);
    runner.add(std::make_unique<DeferredCheck>("медленно"));
    runner.add(std::make_unique<ImmediateCheck>("после-медленного", PreflightVerdict::Ok,
                                                QStringList{"медленно"}));

    const PreflightReport *r = runUntilFinished(runner);

    CHECK(ImmediateCheck::order == QStringList({"медленно", "после-медленного"}));
    CHECK(r->verdictOf("медленно") == PreflightVerdict::Ok);
    CHECK(r->verdictOf("после-медленного") == PreflightVerdict::Ok);
    CHECK(r->okLines().size() == 2);
}

TEST_CASE("preflight: молчавшую проверку догоняет тайм-аут")
{
    PreflightRunner runner;
    runner.setTimeoutMs(50);
    runner.setTimeoutText(QStringLiteral("молчит"));
    runner.add(std::make_unique<SilentCheck>("висит"));
    runner.add(std::make_unique<ImmediateCheck>("после", PreflightVerdict::Ok));

    // Прогон обязан закрыться сам, страховочным таймером регистра.
    CHECK(runToEnd(runner, 3000));
    CHECK_FALSE(runner.isRunning());
    // Молчит та проверка, чей слот уже был открыт, — закрывать надо и её,
    // а не только то, что за ней.
    CHECK(runner.report().verdictOf("висит") == PreflightVerdict::Skipped);
    CHECK_FALSE(runner.report().verdictOf("после") == PreflightVerdict::Ok);
    // Молчание объясняется текстом вызывающего — каркас своих строк не пишет.
    const QStringList lines = runner.report().problemLines();
    REQUIRE_FALSE(lines.isEmpty());
    CHECK(lines.first().contains(QStringLiteral("ВИСИТ")));
    CHECK(lines.first().contains(QStringLiteral("молчит")));
}

TEST_CASE("preflight: Ok молчит, неприятности — по строке на каждую")
{
    PreflightReport r;
    PreflightFinding ok;
    ok.name = "git";
    ok.label = "git";
    ok.verdict = PreflightVerdict::Ok;
    ok.technical = QStringLiteral("/run/current-system/sw/bin/git");
    r.add(ok);

    PreflightFinding bad;
    bad.name = "api";
    bad.label = QStringLiteral("Radio-Browser API");
    bad.verdict = PreflightVerdict::Fatal;
    bad.problem = QStringLiteral("сервер недоступен");
    bad.remedy = QStringLiteral("проверь сеть");
    r.add(bad);

    PreflightFinding half;
    half.name = "m3u";
    half.label = QStringLiteral("M3U");
    half.verdict = PreflightVerdict::Degraded;
    half.problem = QStringLiteral("репозиторий недоступен");
    r.add(half);

    CHECK(r.okLines() == QStringList({QStringLiteral("✓ git")}));
    const QStringList lines = r.problemLines();
    REQUIRE(lines.size() == 2);
    // Решение пользователю важнее самого факта — оно в той же строке.
    CHECK(lines[0] == QStringLiteral("• Radio-Browser API: сервер недоступен — проверь сеть"));
    CHECK(lines[1] == QStringLiteral("• M3U: репозиторий недоступен"));

    // Найденная деталь не должна уезжать в диалог: там место переводу.
    CHECK_FALSE(lines.join(QString()).contains("/run/current-system"));
}

TEST_CASE("preflight: повторный start во время прогона игнорируется")
{
    PreflightRunner runner;
    runner.setTimeoutMs(2000);
    runner.add(std::make_unique<DeferredCheck>("медленно"));
    int finishes = 0;
    QObject::connect(&runner, &PreflightRunner::finished,
                     [&finishes]() { ++finishes; });

    QEventLoop loop;
    QTimer bail;
    bail.setSingleShot(true);
    QObject::connect(&runner, &PreflightRunner::finished, &loop, &QEventLoop::quit);
    QObject::connect(&bail, &QTimer::timeout, &loop, &QEventLoop::quit);
    bail.start(3000);
    runner.start();
    runner.start();   // второй вызов не имеет права ни начать заново, ни повторить finished()
    loop.exec();

    CHECK(finishes == 1);
    CHECK_FALSE(runner.isRunning());
}

int main(int argc, char *argv[])
{
    doctest::Context ctx(argc, argv);
    QCoreApplication app(argc, argv);   // таймеры и очереди сигналов без него не ходут
    return ctx.run();
}
