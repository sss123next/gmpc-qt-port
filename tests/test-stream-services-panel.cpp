/**
 * @file test-stream-services-panel.cpp
 * @brief Вкладка источников: строки, приговоры и кольцо лога.
 *
 * Сетевых запросов тест не делает: «Check all» и «Test» трогать нечего — они
 * зовут git ls-remote и radio-browser.  Проверяется то, что панель делает сама:
 * какие строки она заводит, как приговор ложится на строку и сколько лога
 * переживает.
 */

#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

#include "core/preflight.h"
#include "streams/local-m3u-catalog.h"
#include "streams/radio-browser-api.h"
#include "streams/stream-constants.h"
#include "streams/stream-preflight.h"
#include "streams/stream-services-panel.h"

#include <QApplication>
#include <QTemporaryDir>

static PreflightFinding finding(const QString &name, const QString &label,
                                PreflightVerdict verdict,
                                const QString &problem = {},
                                const QString &technical = {})
{
    PreflightFinding f;
    f.name = name;
    f.label = label;
    f.verdict = verdict;
    f.problem = problem;
    f.technical = technical;
    return f;
}

TEST_CASE("Services panel: a row for every source refresh depends on") {
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    RadioBrowserApi api;
    LocalM3uCatalog m3u;
    m3u.setBaseDir(dir.path());
    StreamServicesPanel panel(&api, &m3u);

    CHECK(panel.statusOf(QStringLiteral("radio-browser-api")) == QStringLiteral("·"));
    CHECK(panel.detailOf(QStringLiteral("radio-browser-api")).contains(api.baseUrl()));

    for (const M3uSource &src : kM3uSources)
        CHECK_FALSE(panel.statusOf(m3uRepoCheckName(QString::fromLatin1(src.name))).isEmpty());

    // git — не источник, а орудие: его отказ вычёркивает все репозитории, и
    // показать это надо на той же строке, где их приговор.
    CHECK(panel.statusOf(QString::fromLatin1(kCheckGit)) == QStringLiteral("·"));
}

TEST_CASE("Services panel: a verdict lands on its row and in the log") {
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    RadioBrowserApi api;
    LocalM3uCatalog m3u;
    m3u.setBaseDir(dir.path());
    StreamServicesPanel panel(&api, &m3u);

    panel.reportFindings({
        finding(QStringLiteral("radio-browser-api"), QStringLiteral("Radio-Browser API"),
                PreflightVerdict::Ok, {}, QStringLiteral("https://de1 → 200")),
        finding(QString::fromLatin1(kCheckGit), QStringLiteral("git"),
                PreflightVerdict::Fatal, QStringLiteral("not found in PATH"),
                QStringLiteral("/usr/bin/git → missing")),
    });

    CHECK(panel.statusOf(QStringLiteral("radio-browser-api")) == QStringLiteral("✓"));
    CHECK(panel.statusOf(QString::fromLatin1(kCheckGit)) == QStringLiteral("✗"));
    CHECK(panel.detailOf(QString::fromLatin1(kCheckGit)).contains(QStringLiteral("not found")));

    // Ok коротко, отказ — с технической деталью: без кода/вывода по логу
    // невозможно понять, что чинить.
    CHECK(panel.logText().contains(QStringLiteral("Radio-Browser API: ok")));
    CHECK(panel.logText().contains(QStringLiteral("git: not found in PATH")));
    CHECK(panel.logText().contains(QStringLiteral("/usr/bin/git → missing")));
}

TEST_CASE("Services panel: a finding about another source is only news") {
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    StreamServicesPanel panel(nullptr, nullptr);
    panel.reportFindings({finding(QStringLiteral("m3u-repo-ghost"),
                                  QStringLiteral("M3U catalog (ghost)"),
                                  PreflightVerdict::Degraded,
                                  QStringLiteral("repository unreachable"))});

    CHECK(panel.statusOf(QStringLiteral("m3u-repo-ghost")).isEmpty());
    CHECK(panel.logText().contains(QStringLiteral("repository unreachable")));
}

TEST_CASE("Services panel: the log is a ring, and empty lines do not count") {
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    LocalM3uCatalog m3u;
    m3u.setBaseDir(dir.path());
    StreamServicesPanel panel(nullptr, &m3u);

    panel.appendLog(QString());
    CHECK(panel.logLineCount() == 0);

    // Границы выводятся из константы: проверка, записанная своим числом,
    // переживает её изменение только случайностью.
    const int appended = kStreamServicesLogLines + 50;
    for (int i = 1; i <= appended; ++i)
        panel.appendLog(QStringLiteral("line-%1").arg(i));

    CHECK(panel.logLineCount() == kStreamServicesLogLines);
    // Кольцо режет старое: выпровдились ровно 50 первых строк, последние на месте.
    CHECK_FALSE(panel.logText().contains(QStringLiteral("line-50\n")));
    CHECK(panel.logText().contains(QStringLiteral("line-51\n")));
    CHECK(panel.logText().contains(QStringLiteral("line-%1").arg(appended)));

    panel.clearLog();
    CHECK(panel.logLineCount() == 0);
}

int main(int argc, char *argv[])
{
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    int result = ctx.run();
    // QApplication destroyed on scope exit BEFORE global statics
    return result;
}
