#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include <doctest/doctest.h>

/**
 * @file test-browser-stack.cpp
 * @brief Wiring tests for the browser lifecycle (enable on connect, activate
 *        on show).  These are behaviour tests: they count the callbacks every
 *        browser actually receives instead of checking that a widget exists.
 *
 *  Страница открыта ровно тогда, когда её видно: текущая вкладка скрытого окна —
 *  это не открытая страница. Иначе, вернув окно из трея, пользователь получил бы
 *  то, что страница нарисовала до скрытия: трэки менялись всё это время, но
 *  обновлялся лишь мини-плеер (кейс «окно убрали в трей» ниже).
 */

#include <QApplication>
#include <QStackedWidget>
#include <QString>
#include <QTemporaryDir>
#include <QWidget>

#include "gui/browser-stack.h"
#include "browsers/browser-widget.h"

namespace {

/// Стек читает `Config` (Low Memory Mode), а профиль тесту не нужен.
QTemporaryDir *g_configHome = new QTemporaryDir();

/// Окна здесь настоящие, но чужих глаз у теста нет.
struct PrivateConfigHome {
    PrivateConfigHome() {
        qputenv("XDG_CONFIG_HOME", g_configHome->path().toUtf8());
        qputenv("QT_QPA_PLATFORM", "offscreen");
    }
} privateConfigHome;

} // namespace

static int argc = 1;
static char arg0[] = "gmpc-qt-test";
static char *argv = arg0;
static QApplication app(argc, &argv);

/// Browser that records every lifecycle callback it is given.
class RecordingBrowser : public BrowserWidget {
public:
    explicit RecordingBrowser(const QString &name) : name_(name) {}

    void onActivate() override { ++activations; log += "a"; }
    void onDeactivate() override { ++deactivations; log += "d"; }
    void onConnectionChanged(bool connected) override {
        BrowserWidget::onConnectionChanged(connected);   // keeps enabled in sync
        ++connectionChanges;
        lastConnected = connected;
        log += connected ? "+" : "-";
    }

    QString title() const override { return name_; }

    int activations = 0;
    int deactivations = 0;
    int connectionChanges = 0;
    bool lastConnected = false;
    QString log;

private:
    QString name_;
};

namespace {

struct Fixture {
    QWidget window;
    QStackedWidget *stack = nullptr;
    BrowserStack browsers;
    RecordingBrowser *current = nullptr;
    RecordingBrowser *database = nullptr;
    RecordingBrowser *files = nullptr;

    explicit Fixture(bool connect = false)
        : stack(new QStackedWidget(&window))
        , browsers(stack)
        , current(new RecordingBrowser("Current"))
        , database(new RecordingBrowser("Database"))
        , files(new RecordingBrowser("Files"))
    {
        browsers.addBrowser(current);
        browsers.addBrowser(database);
        browsers.addBrowser(files);
        // Окно поднято до подключений и переключений — как это делает MainWindow:
        // страница грузится только тогда, когда её показывают.
        window.show();
        if (connect)
            browsers.setConnected(true);
    }
};

} // namespace

TEST_CASE("addBrowser appends pages in order and tracks them")
{
    Fixture f;
    CHECK_EQ(f.browsers.count(), 3);
    CHECK(f.browsers.browserAt(0) == f.current);
    CHECK(f.browsers.browserAt(1) == f.database);
    CHECK(f.browsers.browserAt(2) == f.files);
    CHECK_EQ(f.stack->count(), 3);
    CHECK_EQ(f.stack->currentIndex(), 0);
    CHECK(f.browsers.activeBrowser() == f.current);
}

TEST_CASE("browserAt is bounds-checked")
{
    Fixture f;
    CHECK(f.browsers.browserAt(-1) == nullptr);
    CHECK(f.browsers.browserAt(3) == nullptr);
}

TEST_CASE("addBrowser ignores duplicates and null")
{
    QStackedWidget stack;
    BrowserStack browsers(&stack);
    // addWidget takes ownership of the page, so it must be heap allocated.
    auto *one = new RecordingBrowser("one");

    browsers.addBrowser(one);
    browsers.addBrowser(one);
    browsers.addBrowser(nullptr);

    CHECK_EQ(browsers.count(), 1);
    CHECK_EQ(stack.count(), 1);
}

TEST_CASE("while disconnected nothing is activated and everything is disabled")
{
    Fixture f;
    f.browsers.setConnected(false);

    CHECK(f.browsers.isConnected() == false);
    CHECK_FALSE(f.current->isEnabled());
    CHECK_FALSE(f.database->isEnabled());
    CHECK_EQ(f.current->activations, 0);
    CHECK_EQ(f.database->activations, 0);

    // Switching pages must not start work in a browser that has no server.
    f.browsers.setActiveIndex(1);
    CHECK_EQ(f.database->activations, 0);
    CHECK_FALSE(f.database->isEnabled());
}

TEST_CASE("connecting enables every browser and activates only the visible one")
{
    Fixture f;
    f.browsers.setConnected(true);

    CHECK(f.browsers.isConnected());
    CHECK(f.current->isEnabled());
    CHECK(f.database->isEnabled());
    CHECK(f.files->isEnabled());

    // Every browser learns about the connection, but only the shown page loads.
    CHECK_EQ(f.current->connectionChanges, 1);
    CHECK_EQ(f.files->connectionChanges, 1);
    CHECK_EQ(f.current->activations, 1);
    CHECK_EQ(f.database->activations, 0);
    CHECK_EQ(f.files->deactivations, 0);
}

TEST_CASE("switching pages deactivates the old one and activates the new once")
{
    Fixture f(/*connect=*/true);
    REQUIRE_EQ(f.current->activations, 1);

    f.browsers.setActiveIndex(1);
    CHECK(f.browsers.activeBrowser() == f.database);
    CHECK_EQ(f.current->deactivations, 1);
    CHECK_EQ(f.database->activations, 1);
    // Callback order: connect notification, activation, then deactivation.
    CHECK(f.current->log.endsWith("ad"));
    CHECK(f.database->log == "+a");

    // Coming back re-activates: lazy browsers reload when shown again.
    f.browsers.setActiveIndex(0);
    CHECK_EQ(f.database->deactivations, 1);
    CHECK_EQ(f.current->activations, 2);
}

TEST_CASE("selecting the visible page again does not reactivate it")
{
    Fixture f(/*connect=*/true);
    f.browsers.setActiveIndex(0);   // already current
    CHECK_EQ(f.current->activations, 1);
    CHECK_EQ(f.current->deactivations, 0);
}

TEST_CASE("disconnecting deactivates the active browser and disables all")
{
    Fixture f(/*connect=*/true);
    f.browsers.setActiveIndex(2);
    REQUIRE_EQ(f.files->activations, 1);

    f.browsers.setConnected(false);

    CHECK_FALSE(f.current->isEnabled());
    CHECK_FALSE(f.files->isEnabled());
    CHECK_EQ(f.files->deactivations, 1);
    CHECK_EQ(f.current->connectionChanges, 2);   // initial false + this one
}

TEST_CASE("окно убрали в трей: страница сворачивается и на возврате открывается заново")
{
    // Пользовательский сценарий: Now Playing, close to tray, несколько трэков,
    // окно обратно. `currentChanged` за это время не сработал ни разу, и до того,
    // как стек следит за Show/Hide окна, страница считалась открытой всё время её
    // отсутствия — на экран возвращалась вчерашняя обложка с вчерашними тегами.
    Fixture f(/*connect=*/true);
    REQUIRE_EQ(f.current->activations, 1);

    f.window.hide();
    QCoreApplication::processEvents();
    CHECK_EQ(f.current->deactivations, 1);
    CHECK_EQ(f.current->activations, 1);   // скрытую страницу некому грузить

    f.window.show();
    QCoreApplication::processEvents();
    // Возврат окна = возвращение страницы: только в onActivate() она сверяет
    // нарисованное с тем, что играет сейчас.
    CHECK_EQ(f.current->activations, 2);
    CHECK_EQ(f.current->deactivations, 1);
}

TEST_CASE("свёрнутое окно — не спрятанное: страница остаётся открытой")
{
    // Qt снимает окно с экрана и на сворачивании (`Hide` приходит и туда, и туда;
    // различаются они только `isMinimized()`), но свёрнутое окно Qt считает
    // видимым — и правильно делает: страница в этот момент работает так, будто её
    // показывают, и устареть не успевает. Сворачивать её означало бы терять
    // выделение и прокрутку очереди на каждом минимизировании.
    Fixture f(/*connect=*/true);

    f.window.setWindowState(f.window.windowState() | Qt::WindowMinimized);
    QCoreApplication::processEvents();
    REQUIRE(f.window.isMinimized());
    CHECK_EQ(f.current->deactivations, 0);

    f.window.setWindowState(Qt::WindowNoState);
    QCoreApplication::processEvents();
    CHECK_EQ(f.current->activations, 1);   // и без второго onActivate
}

TEST_CASE("вкладку сменили, пока окно спрятано — открывается она уже на возврате")
{
    Fixture f(/*connect=*/true);
    f.window.hide();
    QCoreApplication::processEvents();
    REQUIRE_EQ(f.current->deactivations, 1);

    f.browsers.setActiveIndex(1);
    CHECK(f.browsers.activeBrowser() == f.database);
    CHECK_EQ(f.database->activations, 0);   // показывать некому

    f.window.show();
    QCoreApplication::processEvents();
    CHECK_EQ(f.database->activations, 1);
    CHECK_EQ(f.current->activations, 1);    // прежняя страница так и не открылась
}

TEST_CASE("подключение до первого показа окна не грузит страницу раньше времени")
{
    // `--hidden`: приложение играет из трея, окна ещё не видели вовсе. Страница
    // открылась бы «невидимой» и с тех пор показывала бы то, что успела прочитать.
    QWidget window;
    auto *stack = new QStackedWidget(&window);
    BrowserStack browsers(stack);
    auto *page = new RecordingBrowser("Current");
    browsers.addBrowser(page);

    browsers.setConnected(true);
    QCoreApplication::processEvents();
    CHECK(page->isEnabled());               // страницы всё равно подключены
    CHECK_EQ(page->activations, 0);

    window.show();
    QCoreApplication::processEvents();
    CHECK_EQ(page->activations, 1);
}

TEST_CASE("reconnecting activates the page that is still visible")
{
    Fixture f(/*connect=*/true);
    f.browsers.setActiveIndex(1);
    const int before = f.database->activations;

    f.browsers.setConnected(false);
    f.browsers.setConnected(true);

    CHECK(f.database->isEnabled());
    CHECK_EQ(f.database->activations, before + 1);
    CHECK_EQ(f.current->activations, 1);   // hidden page stays untouched
}
