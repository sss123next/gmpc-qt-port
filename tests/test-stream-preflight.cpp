#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-stream-preflight.cpp
 * @brief Предпроверка обновления стримов: кнопка → регистр → диалог → отказ по источнику.
 *
 * В отличие от test-preflight, где проверяются правила голого регистра, здесь
 * настоящий StreamBrowser: настоящая кнопка (она и нажимается по-настоящему),
 * настоящий PreflightRunner и настоящий QMessageBox — текст последнего и есть
 * то обещание, которое получает пользователь.
 *
 * Внешняя сеть не трогается вовсе:
 *   • живой radio-browser подменяется локальным TCP-ответом (200 и «[]»);
 *   • мёртвый — соединение, отклонённое на 127.0.0.1:1;
 *   • недоступность git-репозитория моделируется GIT_ALLOW_PROTOCOL=file:
 *     git отказывает сам, за 1 мс, не отправив ни одного пакета;
 *   • отсутствие git в PATH — PATH, указывающим в пустой каталог.
 *
 * Тексты проверяются по исходным (не переведённым) строкам: словарь .qm в
 * тестах не подключается, а источник строки — тот же самый tr().
 */

#include <QAbstractButton>
#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QMessageBox>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QStringList>
#include <string>

#include "core/connection.h"
#include "core/mpd-commands.h"
#include "core/preflight.h"
#include "streams/local-m3u-catalog.h"
#include "streams/radio-browser-api.h"
#include "streams/stream-browser.h"
#include "streams/stream-cache.h"

namespace {

/// Возвращает переменную окружения в прежнее состояние при выходе из области.
class ScopedEnv
{
public:
    ScopedEnv(const char *name, const QString &value)
        : name_(QString::fromLatin1(name)), old_(qEnvironmentVariable(name))
    {
        qputenv(name, value.toUtf8());
    }
    ~ScopedEnv() { qputenv(name_.toLatin1().constData(), old_.toUtf8()); }

private:
    QString name_, old_;
};

/// Локальный «radio-browser»: на любой запрос — 200 и пустой массив.
class FakeApi final : public QTcpServer
{
public:
    FakeApi() { listen(QHostAddress::LocalHost, 0); }

    QString baseUrl() const
    {
        return QStringLiteral("http://127.0.0.1:%1").arg(serverPort());
    }
    int requests() const { return requests_; }

protected:
    void incomingConnection(qintptr socketDescriptor) override
    {
        ++requests_;
        QTcpSocket sock;
        if (!sock.setSocketDescriptor(socketDescriptor))
            return;
        sock.write("HTTP/1.1 200 OK\r\n"
                   "Content-Type: application/json\r\n"
                   "Content-Length: 2\r\n"
                   "Connection: close\r\n"
                   "\r\n"
                   "[]");
        sock.flush();
        sock.waitForBytesWritten(1000);
    }

private:
    int requests_ = 0;
};

/// Каталог M3U в временном профиле; клон «на диске» — это README.md внутри
/// (именно на него смотрит LocalM3uCatalog::isCloned).
class FakeCatalog
{
public:
    explicit FakeCatalog(const QString &root, bool clone) : root_(root)
    {
        QDir().mkpath(root_);
        if (clone) {
            QFile note(root_ + QStringLiteral("/README.md"));
            Q_ASSERT_X(note.open(QIODevice::WriteOnly), "FakeCatalog",
                       "не записан README.md — признак «клона на диске»");
        }
    }
    const QString &root() const { return root_; }

private:
    QString root_;
};

/// Кнопка «↻ Refresh» — по подписи, objectName у кнопок стримов нет.
QPushButton *refreshButton(StreamBrowser &ui)
{
    const QList<QPushButton *> buttons = ui.findChildren<QPushButton *>();
    for (QPushButton *b : buttons)
        if (b->text() == QStringLiteral("\u21bb Refresh"))
            return b;
    REQUIRE_MESSAGE(false, "не найдена кнопка \u21bb Refresh");
    return nullptr;
}

/// Что показал модальный диалог и чем он закончился.
struct DialogAnswer
{
    bool seen = false;
    QString title, text;
    QMessageBox::StandardButton clicked = QMessageBox::NoButton;
};

/// Снимок состояния на момент провала: doctest печатает QString как список
/// байт, поэтому всё сворачивается в одну UTF-8 строку.
std::string stateDump(StreamBrowser &ui, QPushButton *btn)
{
    QString out = QStringLiteral("\n  кнопка=«%1» enabled=%2\n")
                      .arg(btn->text(), btn->isEnabled() ? QStringLiteral("да")
                                                         : QStringLiteral("нет"));
    const QList<PreflightRunner *> runners = ui.findChildren<PreflightRunner *>();
    out += QStringLiteral("  регистраторов: %1\n").arg(runners.size());
    for (const PreflightRunner *r : runners) {
        out += QStringLiteral("  running=%1, находок: %2\n")
                   .arg(r->isRunning() ? QStringLiteral("да") : QStringLiteral("нет"))
                   .arg(r->report().findings().size());
        for (const PreflightFinding &f : r->report().findings()) {
            out += QStringLiteral("    %1: %2 %3 %4\n")
                       .arg(f.name, QString::number(static_cast<int>(f.verdict)),
                            f.problem, f.technical);
        }
    }
    out += QStringLiteral("  верхние виджеты:\n");
    const QList<QWidget *> widgets = QApplication::topLevelWidgets();
    for (QWidget *w : widgets) {
        if (!w->isVisible())
            continue;
        out += QStringLiteral("    %1 «%2»\n")
                   .arg(QString::fromLatin1(w->metaObject()->className()), w->windowTitle());
    }
    return out.toUtf8().toStdString();
}

/**
 * Нажимает ↻ Refresh, ждёт модального диалога и нажимает в нём @p wanted.
 *
 * Таймер заводится ДО нажатия: QMessageBox::exec() крутит собственный вложенный
 * цикл событий, и таймер срабатывает внутри него — так тест не зависает, даже
 * если предпроверка закрылась синхронно и диалог открылся прямо в click().
 *
 * Запас заведомо больше страховочного таймера регистра (30 с): иначе провал
 * ловил бы гонку — диалог открывался ровно в ту секунду, когда цикл ожидания
 * уже вышел по своему пределу.
 */
DialogAnswer answerRefresh(StreamBrowser &ui, QMessageBox::StandardButton wanted,
                           int budgetMs = 35000)
{
    DialogAnswer answer;
    auto *btn = refreshButton(ui);
    REQUIRE(btn);
    // Вкладка стримов включается только когда MPD отвечает
    // (StreamBrowser::onConnectionChanged, конструктор держит её выключенной),
    // а выключенная кнопка click() не слушается: поднимаем ровно то состояние
    // живого сеанса, в котором пользователь и лезет в «↻ Refresh».
    ui.onConnectionChanged(true);

    QTimer poll;
    poll.setInterval(20);
    QObject::connect(&poll, &QTimer::timeout, [&]() {
        const QList<QWidget *> tops = QApplication::topLevelWidgets();
        for (QWidget *w : tops) {
            auto *box = qobject_cast<QMessageBox *>(w);
            if (!box || !box->isVisible())
                continue;
            answer.seen = true;
            answer.title = box->windowTitle();
            answer.text = box->text();
            const QList<QAbstractButton *> buttons = box->buttons();
            for (QAbstractButton *b : buttons) {
                const auto role = box->standardButton(b);
                if (role == wanted || (role == QMessageBox::Ok && answer.clicked == QMessageBox::NoButton)) {
                    answer.clicked = role;
                    poll.stop();
                    b->click();
                    return;
                }
            }
            answer.clicked = QMessageBox::NoButton;   // кнопки нет — закрываем как есть
            poll.stop();
            box->close();
            return;
        }
    });

    poll.start();
    bool clicked = false;
    QObject::connect(btn, &QPushButton::clicked, qApp,
                     [&clicked]() { clicked = true; }, Qt::DirectConnection);
    btn->click();
    QElapsedTimer clock;
    clock.start();
    while (poll.isActive() && clock.elapsed() < budgetMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    poll.stop();

    if (!answer.seen) {
        // Тернарник прямо в MESSAGE не разворачивается (::gotchas) — «да/нет»
        // считается заранее.
        const char *pressed = clicked ? "да" : "нет";
        MESSAGE("нажата=" << pressed << stateDump(ui, btn));
    }
    return answer;
}

/// Дожидается, пока предсказание не сбудется (или не кончится запас времени).
template <typename Predicate>
bool waitUntil(Predicate pred, int budgetMs)
{
    QElapsedTimer clock;
    clock.start();
    while (!pred() && clock.elapsed() < budgetMs)
        QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
    return pred();
}

bool anyContains(const QStringList &lines, const QString &needle)
{
    for (const QString &line : lines)
        if (line.contains(needle))
            return true;
    return false;
}

/// Сборщик того, что браузер докладывал в статус.
class StatusLog
{
public:
    explicit StatusLog(StreamBrowser &ui)
    {
        QObject::connect(&ui, &StreamBrowser::statusMessage,
                         [this](const QString &msg, int) { lines_ << msg; });
    }
    const QStringList &lines() const { return lines_; }
    bool contains(const QString &needle) const { return anyContains(lines_, needle); }

private:
    QStringList lines_;
};

} // namespace

TEST_CASE("стримы: все источники живы — диалог без жалоб на окружение")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    FakeApi server;
    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    RadioBrowserApi api;
    api.setBaseUrl(server.baseUrl());
    StreamBrowser ui(&conn, &cmds, &cache, &api, nullptr);
    StatusLog status(ui);

    const DialogAnswer answer = answerRefresh(ui, QMessageBox::No);

    REQUIRE(answer.seen);
    CHECK(answer.title == QStringLiteral("Refresh Stream Database"));
    // Обычное «ты уверен?» — без нищий на недоступность.
    CHECK_FALSE(answer.text.contains(QStringLiteral("unavailable")));
    CHECK(answer.text.contains(QStringLiteral("re-fetch all stations")));
    CHECK(answer.clicked == QMessageBox::No);
    CHECK(server.requests() >= 1);
    // Отказ от обновления — никакого доклада о начале работы.
    CHECK(status.lines().isEmpty());
    CHECK(refreshButton(ui)->text() == QStringLiteral("\u21bb Refresh"));
}

TEST_CASE("стримы: radio-browser недоступен — диалог говорит об этом и даёт выбор")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    RadioBrowserApi api;
    api.setBaseUrl(QStringLiteral("http://127.0.0.1:1"));   // порт, где никто не слушает
    StreamBrowser ui(&conn, &cmds, &cache, &api, nullptr);
    StatusLog status(ui);

    const DialogAnswer answer = answerRefresh(ui, QMessageBox::No);

    REQUIRE(answer.seen);
    CHECK(answer.text.contains(QStringLiteral("Some sources are unavailable")));
    CHECK(answer.text.contains(QStringLiteral("Radio-Browser API")));
    CHECK(answer.text.contains(QStringLiteral("server unreachable")));
    // Решение должно быть в том же окне, где вопрос.
    CHECK(answer.text.contains(QStringLiteral("radio-browser.info is down")));
    CHECK(answer.clicked == QMessageBox::No);
    CHECK(status.lines().isEmpty());
}

TEST_CASE("стримы: каталог на диске, репозиторий недоступен — скан без похода в сеть")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    FakeCatalog catalog(tmp.filePath(QStringLiteral("m3u")), /*clone=*/true);
    ScopedEnv noNet("GIT_ALLOW_PROTOCOL", QStringLiteral("file"));

    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    RadioBrowserApi api;
    api.setBaseUrl(QStringLiteral("http://127.0.0.1:1"));
    LocalM3uCatalog m3u;
    m3u.setRootDir(catalog.root());
    StreamBrowser ui(&conn, &cmds, &cache, &api, &m3u);
    StatusLog status(ui);

    // Согласие на обновление: источник M3U жив ровно настолько, чтобы
    // просканировать диск.
    const DialogAnswer answer = answerRefresh(ui, QMessageBox::Yes);

    REQUIRE(answer.seen);
    CHECK(answer.text.contains(QStringLiteral("Radio-Browser API")));
    CHECK(answer.text.contains(QStringLiteral("repository unreachable")));
    CHECK(answer.text.contains(QStringLiteral("scanned as it lies on disk")));
    CHECK(answer.text.contains(
        QStringLiteral("will re-scan the local M3U catalog only")));
    CHECK(answer.clicked == QMessageBox::Yes);

    // Обещание из диалога обязано совпасть с делом: radio-browser вычёркивается,
    // git в сеть не ходит, сканируется то, что лежит.
    REQUIRE(waitUntil([&]() { return status.contains(QStringLiteral("M3U catalog not updated")); },
                      30000));
    CHECK(status.contains(QStringLiteral("skipped: radio-browser")));
    CHECK(status.contains(QStringLiteral("scanning what is on disk")));
    CHECK_FALSE(status.contains(QStringLiteral("Cloning M3U catalog")));
    waitUntil([&]() { return false; }, 500);   // дать фоновому скану додышать
}

TEST_CASE("стримы: нечего обновлять — предложение не предлагается")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    FakeCatalog catalog(tmp.filePath(QStringLiteral("m3u")), /*clone=*/false);
    ScopedEnv noNet("GIT_ALLOW_PROTOCOL", QStringLiteral("file"));

    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    RadioBrowserApi api;
    api.setBaseUrl(QStringLiteral("http://127.0.0.1:1"));
    LocalM3uCatalog m3u;
    m3u.setRootDir(catalog.root());
    StreamBrowser ui(&conn, &cmds, &cache, &api, &m3u);
    StatusLog status(ui);

    const DialogAnswer answer = answerRefresh(ui, QMessageBox::Yes);

    REQUIRE(answer.seen);
    CHECK(answer.text.contains(QStringLiteral("Nothing can be refreshed")));
    CHECK(answer.text.contains(QStringLiteral("server unreachable")));
    CHECK(answer.text.contains(QStringLiteral("repository unreachable")));
    // «Продолжить» здесь нечего, так что остаётся только закрыть окно.
    CHECK(answer.clicked == QMessageBox::Ok);
    CHECK(status.lines().isEmpty());
}

TEST_CASE("стримы: нет git — функция честно называется неработающей")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    const QString emptyBin = tmp.filePath(QStringLiteral("nopath"));
    QDir().mkpath(emptyBin);
    FakeCatalog catalog(tmp.filePath(QStringLiteral("m3u")), /*clone=*/true);
    ScopedEnv noGit("PATH", emptyBin);

    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    RadioBrowserApi api;
    api.setBaseUrl(QStringLiteral("http://127.0.0.1:1"));
    LocalM3uCatalog m3u;
    m3u.setRootDir(catalog.root());
    StreamBrowser ui(&conn, &cmds, &cache, &api, &m3u);
    StatusLog status(ui);

    // Отказ, а не согласие: клон на диске — и «продолжить» завело бы фоновый
    // скан, а здесь важен только текст диалога.
    const DialogAnswer answer = answerRefresh(ui, QMessageBox::No);

    REQUIRE(answer.seen);
    // Название инструмента и что с ним делать — прямо в диалоге.
    CHECK(answer.text.contains(QStringLiteral("git")));
    CHECK(answer.text.contains(QStringLiteral("not found in PATH")));
    CHECK(answer.text.contains(QStringLiteral("Install git")));
    // Проверка репозитория даже не запускалась: без git она бессмысленна.
    CHECK_FALSE(answer.text.contains(QStringLiteral("repository unreachable")));
    CHECK(status.lines().isEmpty());
}

/**
 * Свой main — по research/doctest-qt: DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN плюс
 * статический QApplication даёт SIGSEGV уже после «Status: SUCCESS!» (код 139,
 * и ctest валит сьют, который на словах зелёный). Здесь и приложение, и
 * временный XDG_CONFIG_HOME живут на стеке main(), а doctest::Context объявлен
 * раньше QApplication — значит приложение умирает и до контекста, и до
 * глобальных статиков.
 */
int main(int argc, char **argv)
{
    doctest::Context ctx(argc, argv);

    // Уводим QSettings до первого Config::instance(): приём test-status,
    // чтобы сьют не трогал пользовательский INI.
    QTemporaryDir configHome;
    if (!configHome.isValid())
        return 2;
    qputenv("XDG_CONFIG_HOME", configHome.path().toUtf8());

    QApplication app(argc, argv);
    return ctx.run();
}
