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
#include <QFileInfo>
#include <QHostAddress>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QStringList>
#include <string>

#include "core/connection.h"
#include "core/mpd-commands.h"
#include "core/preflight.h"
#include "git-seed.h"
#include "streams/local-m3u-catalog.h"
#include "streams/radio-browser-api.h"
#include "streams/radio-browser-source.h"
#include "streams/stream-browser.h"
#include "streams/stream-cache.h"
#include "streams/stream-constants.h"
#include "streams/stream-preflight.h"

namespace {

/// Возвращает переменную окружения в прежнее состояние при выходе из области.
class ScopedEnv
{
public:
    ScopedEnv(const char *name, const QString &value)
        : name_(QString::fromLatin1(name))
        , old_(qEnvironmentVariable(name))
        , wasSet_(qEnvironmentVariableIsSet(name))
    {
        qputenv(name, value.toUtf8());
    }
    // Пустое значение и снятая переменная — не одно и то же: PATH="" ломает
    // git так же, как каталог без git, и следующий тест в этом же процессе
    // такого не простит.
    ~ScopedEnv()
    {
        const QByteArray name = name_.toLatin1();
        if (wasSet_)
            qputenv(name.constData(), old_.toUtf8());
        else
            qunsetenv(name.constData());
    }

private:
    QString name_, old_;
    bool wasSet_;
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

/// Каталог M3U в временном профиле: это база, в которой каждый реестровый
/// источник живёт своим каталогом.  «Клон на диске» — README.md внутри
/// каталога источника (именно на него смотрит LocalM3uCatalog::isCloned), и
/// заводится только junguler: остальные два источника в тестах отсутствуют.
class FakeCatalog
{
public:
    explicit FakeCatalog(const QString &root, bool clone) : root_(root)
    {
        QDir().mkpath(root_);
        if (clone) {
            const QString junguler = root_ + QStringLiteral("/junguler");
            QDir().mkpath(junguler);
            QFile note(junguler + QStringLiteral("/README.md"));
            // Q_ASSERT_X не работает в сборке без отладочных символов (Qt
            // nix собран в release — QT_NO_DEBUG определён).  REQUIRE жив
            // в любом тесте, а без README.md isCloned() отвечает false —
            // сценарий «клон на диске» не наступает, и тест валится.
            REQUIRE(note.open(QIODevice::WriteOnly));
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
    /// Все показанные диалоги по порядку: обновление спрашивает дважды, когда
    /// каталогов нет на диске («продолжить?» и «качать 2.4 ГБ?») — один
    /// текст на всех эти вопросы не опишет.
    QStringList titles, texts;
    QList<QMessageBox::StandardButton> clickedAll;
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
                           QMessageBox::StandardButton later = QMessageBox::NoButton,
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

    // Ответов может быть больше одного: когда каталогов нет на диске, первым
    // идёт «продолжить?», а следом — «качать?».  Молчание в @p later значит
    // «дальше не идём»: диалог закрыться не должен, он и так последний.
    int asked = 0;

    QTimer poll;
    poll.setInterval(20);
    QObject::connect(&poll, &QTimer::timeout, [&]() {
        const QList<QWidget *> tops = QApplication::topLevelWidgets();
        for (QWidget *w : tops) {
            auto *box = qobject_cast<QMessageBox *>(w);
            if (!box || !box->isVisible())
                continue;
            const QMessageBox::StandardButton want =
                asked == 0 ? wanted : later;
            answer.seen = true;
            answer.title = box->windowTitle();
            answer.text = box->text();
            answer.titles << answer.title;
            answer.texts << answer.text;
            QAbstractButton *hit = nullptr;
            const QList<QAbstractButton *> buttons = box->buttons();
            for (QAbstractButton *b : buttons)
                if (box->standardButton(b) == want) { hit = b; break; }
            if (!hit)  // вопроса с такой кнопки нет — закрываем как есть
                for (QAbstractButton *b : buttons)
                    if (box->standardButton(b) == QMessageBox::Ok) { hit = b; break; }
            answer.clicked = hit ? box->standardButton(hit) : QMessageBox::NoButton;
            answer.clickedAll << answer.clicked;
            ++asked;
            // Второй вопрос живёт во вложенном exec() первого: click() ниже не
            // возвращает управление, пока confirmRefresh не дойдёт до конца, —
            // поэтому следующий тик таймера крутится внутри этого же вызова и
            // обязан ответить, иначе тест виснет на модальце.
            if (asked >= (later == QMessageBox::NoButton ? 1 : 2))
                poll.stop();
            if (hit)
                hit->click();
            else
                box->close();
            return;   // один диалог за проход: второй появится следующим тиком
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

/** @brief Онлайн-каталоги в том составе, что у приложения: пока один.
 *
 *  Предпроверка спрашивает список, а не «API по имени»: не поставь сюда
 *  источник — и строчки «Radio-Browser API» в докладе не было бы вовсе, что
 *  тесты и проверяют.  Списку источник и принадлежит — как в MainWindow. */
struct StreamSources
{
    explicit StreamSources(RadioBrowserApi *api)
    {
        list.add(new RadioBrowserSource(api));
    }

    OnlineCatalogList list;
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
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, nullptr);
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

TEST_CASE("стримы: radio-browser недоступен и каталога нет — обновлять нечем")
/**
 * Ни API, ни локального каталога: единственное честное сообщение — «обновлять
 * нечего», а не вопрос с «да», после которого не происходит ровно ничего.
 * Проверок репозиториев в докладе при этом тоже нет: без каталога нечего и
 * проверять, и выдумывать три мнимых источника в текст нельзя.
 */
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    RadioBrowserApi api;
    api.setBaseUrl(QStringLiteral("http://127.0.0.1:1"));   // порт, где никто не слушает
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, nullptr);
    StatusLog status(ui);

    const DialogAnswer answer = answerRefresh(ui, QMessageBox::No);

    REQUIRE(answer.seen);
    CHECK(answer.text.contains(QStringLiteral("Nothing can be refreshed")));
    CHECK(answer.text.contains(QStringLiteral("Radio-Browser API")));
    CHECK(answer.text.contains(QStringLiteral("server unreachable")));
    CHECK_FALSE(answer.text.contains(QStringLiteral("repository unreachable")));
    // «Продолжить» не предлагается: продолжать нечем.
    CHECK(answer.clicked == QMessageBox::Ok);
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
    m3u.setBaseDir(catalog.root());
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, &m3u);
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
    REQUIRE(waitUntil([&]() { return status.contains(QStringLiteral("scanning what is on disk")); },
                      30000));
    CHECK(status.contains(QStringLiteral("skipped: radio-browser")));
    // Неведомый репозиторий вычёркивается по имени, а не весь источник M3U:
    // тот, что лежит на диске, всё равно сканируется.
    CHECK(status.contains(QStringLiteral("M3U catalog (pulham, deroverda)")));
    CHECK(status.contains(QStringLiteral("M3U catalog (junguler) not updated")));
    CHECK_FALSE(status.contains(QStringLiteral("Cloning the junguler")));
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
    m3u.setBaseDir(catalog.root());
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, &m3u);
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
    m3u.setBaseDir(catalog.root());
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, &m3u);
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

namespace {

/// Куда кладётся зеркало одного реестрового источника: тот же путь относительно
/// github.com, только под локальным каталогом.
QString mirrorPath(const QString &mirror, int source)
{
    const QString url = QString::fromLatin1(kM3uSources[source].gitUrl);
    return mirror + QLatin1Char('/') + QString::fromLatin1(kM3uSources[source].name)
        + QLatin1Char('/') + url.section(QLatin1Char('/'), -1);
}

/**
 * Закрывает git от сети и переписывает адреса реестра на локальное зеркало:
 * url.file://<mirror>/.insteadOf = https://github.com/, плюс
 * GIT_ALLOW_PROTOCOL=file отрезает прочее.  git работает по-настоящему
 * (ls-remote, clone --depth=1) и не отправляет наружу ни пакета; источники,
 * для которых зеркала нет, отвечают отказом сами — ровно как мёртвый адрес.
 *
 * Ставится ПОСЛЕ посева: посев работает обычными локальными путями и под
 * GIT_ALLOW_PROTOCOL=file работать бы не стал.
 */
class MirrorRewrite
{
public:
    explicit MirrorRewrite(const QString &mirror)
        : allow_("GIT_ALLOW_PROTOCOL", QStringLiteral("file"))
        , count_("GIT_CONFIG_COUNT", QStringLiteral("1"))
        , key_("GIT_CONFIG_KEY_0",
               QStringLiteral("url.file://%1/.insteadOf").arg(mirror + QLatin1Char('/')))
        , value_("GIT_CONFIG_VALUE_0", QStringLiteral("https://github.com/"))
    {
    }

private:
    ScopedEnv allow_, count_, key_, value_;
};

} // namespace

TEST_CASE("стримы: каталога нет — 2.4 ГБ качаются только по отдельному «да»")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    REQUIRE(GitSeed::available());

    const QString mirror = tmp.filePath(QStringLiteral("mirror"));
    // Зеркалим ровно один источник: два других остаются недоступны, и спрашивать
    // надо про тот единственный.
    REQUIRE(GitSeed::repo(mirrorPath(mirror, 0)));

    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    FakeApi server;
    RadioBrowserApi api;
    api.setBaseUrl(server.baseUrl());
    LocalM3uCatalog m3u;
    const QString base = tmp.filePath(QStringLiteral("m3u"));
    m3u.setBaseDir(base);
    MirrorRewrite rewrite(mirror);
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, &m3u);
    StatusLog status(ui);

    // Первое «да» — на обновление, второе «нет» — на скачивание.
    const DialogAnswer answer = answerRefresh(ui, QMessageBox::Yes, QMessageBox::No);

    REQUIRE(answer.seen);
    REQUIRE(answer.texts.size() == 2);
    CHECK(answer.clickedAll.at(0) == QMessageBox::Yes);
    CHECK(answer.clickedAll.at(1) == QMessageBox::No);
    // Объём называется ДО согласия, а не в отдельном окне постфактум.
    CHECK(answer.texts.at(0).contains(QStringLiteral("2.4 GB")));
    CHECK(answer.texts.at(1).contains(QStringLiteral("Download the M3U catalog for junguler")));

    // Отказ — не отмена обновления: диск сканируется, гигабайты не качаются.
    CHECK(waitUntil([&]() { return status.contains(QStringLiteral("cloning was declined")); },
                    30000));
    CHECK(status.contains(QStringLiteral("M3U catalog (pulham, deroverda)")));
    CHECK_FALSE(QFileInfo::exists(base + QStringLiteral("/junguler/README.md")));
    waitUntil([&]() { return false; }, 500);
}

TEST_CASE("стримы: каталог разрешено качать — он клонируется и сканируется")
{
    QTemporaryDir tmp;
    REQUIRE(tmp.isValid());
    REQUIRE(GitSeed::available());

    const QString mirror = tmp.filePath(QStringLiteral("mirror"));
    REQUIRE(GitSeed::repo(mirrorPath(mirror, 0)));

    Connection conn;
    MpdCommands cmds(&conn);
    StreamCache cache;
    REQUIRE(cache.open(tmp.filePath(QStringLiteral("streams.db"))));
    FakeApi server;
    RadioBrowserApi api;
    api.setBaseUrl(server.baseUrl());
    LocalM3uCatalog m3u;
    const QString base = tmp.filePath(QStringLiteral("m3u"));
    m3u.setBaseDir(base);
    MirrorRewrite rewrite(mirror);
    StreamSources sources(&api);
    StreamBrowser ui(&conn, &cmds, &cache, &api, &sources.list, &m3u);
    StatusLog status(ui);

    const DialogAnswer answer = answerRefresh(ui, QMessageBox::Yes, QMessageBox::Yes);
    REQUIRE(answer.seen);
    REQUIRE(answer.texts.size() == 2);
    CHECK(answer.clickedAll.at(1) == QMessageBox::Yes);

    // Единственный раз, когда настоящий cloneAsync доходит до дела.
    CHECK(waitUntil([&]() { return status.contains(QStringLiteral("Cloning the junguler")); },
                    30000));
    CHECK(waitUntil([&]() { return QFileInfo::exists(base + QStringLiteral("/junguler/README.md")); },
                    60000));
    // Клонировали — значит и читают его: станция из seed должна дойти до базы.
    CHECK(waitUntil([&]() { return cache.stats().totalStations >= 1; }, 60000));
    waitUntil([&]() { return false; }, 500);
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
