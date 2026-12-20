#define DOCTEST_CONFIG_IMPLEMENT
#include <doctest/doctest.h>

/**
 * @file test-preferences-dialog.cpp
 * @brief Tests for PreferencesDialog.
 *
 * Uses DOCTEST_CONFIG_IMPLEMENT + explicit main() with QApplication on stack
 * to avoid segfault on static QApplication destruction (Qt6 requirement).
 */

#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTemporaryDir>
#include <QTimer>
#include <QWidget>

#include <unistd.h>

#include "gui/preferences-dialog.h"
#include "core/config.h"
#include "core/connection-target.h"
#include "core/connection.h"
#include "core/mpd-commands.h"

/** @brief Сбрасывает ключи к разумному состоянию, чтобы тесты не текли друг
 *  в друга.
 *
 *  Хост остаётся заполненным нарочно: окно, которому не на что жаловаться, —
 *  исходное состояние почти всех кейсов этого файла. С пустым адресом `accept()`
 *  показывал бы предупреждение, и четыре старых теста про запись настроек
 *  зависли бы на модальце.
 */
static void resetConfig()
{
    auto &cfg = Config::instance();
    cfg.setHost(QStringLiteral("127.0.0.1"));
    cfg.setPort(6600);
    cfg.setSocketPath(QString());
    cfg.setPassword(QString());
    cfg.setAutoConnect(true);
    cfg.setStopOnExit(false);
    cfg.setStartHidden(false);
    // Профили — часть адреса: без очистки кейсы ловили бы настоящие профили
    // машины, на которой крутится тест (список владельцев строится по ним).
    cfg.setProfiles({});
    cfg.setActiveProfile(QString());
    cfg.sync();
}

// ── Поля группы Connection ───────────────────────────────────────────────────
//
// Только по objectName. Искать «первый QComboBox/QLineEdit в окне» было можно,
// пока над полями адреса ничего не было; список владельцев сел выше и украл
// у таких поисков и режим, и хост.

static QComboBox *modeCombo(PreferencesDialog &dlg)
{
    return dlg.findChild<QComboBox *>(QStringLiteral("prefMode"));
}

static QComboBox *ownerCombo(PreferencesDialog &dlg)
{
    return dlg.findChild<QComboBox *>(QStringLiteral("prefOwner"));
}

static QLineEdit *hostField(PreferencesDialog &dlg)
{
    return dlg.findChild<QLineEdit *>(QStringLiteral("prefHost"));
}

static QSpinBox *portField(PreferencesDialog &dlg)
{
    return dlg.findChild<QSpinBox *>(QStringLiteral("prefPort"));
}

static QLineEdit *socketField(PreferencesDialog &dlg)
{
    return dlg.findChild<QLineEdit *>(QStringLiteral("prefSocket"));
}

static QLineEdit *passwordField(PreferencesDialog &dlg)
{
    return dlg.findChild<QLineEdit *>(QStringLiteral("prefPassword"));
}

static QCheckBox *autoConnectBox(PreferencesDialog &dlg)
{
    return dlg.findChild<QCheckBox *>(QStringLiteral("prefAutoConnect"));
}

static QLineEdit *profileNameField(PreferencesDialog &dlg)
{
    return dlg.findChild<QLineEdit *>(QStringLiteral("prefProfileName"));
}

static QPushButton *profileButton(PreferencesDialog &dlg, const char *name)
{
    return dlg.findChild<QPushButton *>(QString::fromLatin1(name));
}

TEST_CASE("PreferencesDialog is a QDialog")
{
    resetConfig();
    PreferencesDialog dlg;
    CHECK(dlg.isWindow());
}

TEST_CASE("PreferencesDialog has connection mode combo")
{
    resetConfig();
    PreferencesDialog dlg;
    auto *combo = modeCombo(dlg);
    REQUIRE(combo != nullptr);
    CHECK_EQ(combo->count(), 2);  // TCP, Unix socket
}

TEST_CASE("PreferencesDialog has host and port widgets")
{
    resetConfig();
    PreferencesDialog dlg;
    CHECK(hostField(dlg) != nullptr);
    CHECK(portField(dlg) != nullptr);
}

TEST_CASE("PreferencesDialog has Ok/Cancel buttons")
{
    resetConfig();
    PreferencesDialog dlg;
    auto *box = dlg.findChild<QDialogButtonBox *>();
    REQUIRE(box != nullptr);
    auto btns = box->standardButtons();
    CHECK((btns & QDialogButtonBox::Ok) != 0);
    CHECK((btns & QDialogButtonBox::Cancel) != 0);
}

TEST_CASE("PreferencesDialog has connection groups")
{
    resetConfig();
    PreferencesDialog dlg;
    auto groups = dlg.findChildren<QGroupBox *>();
    // Connection, Playback, Window
    CHECK_GE(groups.size(), 3);
}

TEST_CASE("PreferencesDialog loads config defaults")
{
    resetConfig();
    PreferencesDialog dlg;
    auto *combo = modeCombo(dlg);
    REQUIRE(combo != nullptr);
    // default config has no socketPath, so TCP mode (index 0)
    CHECK_EQ(combo->currentIndex(), 0);
}

TEST_CASE("PreferencesDialog reads socketPath from config")
{
    resetConfig();
    // Set socket path before creating dialog
    auto &cfg = Config::instance();
    cfg.setSocketPath("/tmp/test-mpd.sock");
    cfg.sync();

    PreferencesDialog dlg;
    auto *combo = modeCombo(dlg);
    REQUIRE(combo != nullptr);
    CHECK_EQ(combo->currentIndex(), 1);  // Unix socket mode
}

TEST_CASE("PreferencesDialog accept saves TCP settings")
{
    resetConfig();
    auto &cfg = Config::instance();

    PreferencesDialog dlg;

    // Modify TCP fields
    auto *host = hostField(dlg);
    auto *port = portField(dlg);
    REQUIRE(host != nullptr);
    REQUIRE(port != nullptr);
    host->setText("mpd.example.com");
    port->setValue(6601);

    QObject::connect(&dlg, &QDialog::accepted, [&]() {
        CHECK_EQ(cfg.host().toStdString(), "mpd.example.com");
        CHECK_EQ(cfg.port(), 6601);
        CHECK(cfg.socketPath().isEmpty());
    });

    dlg.accept();

    // Also verify directly
    CHECK_EQ(cfg.host().toStdString(), "mpd.example.com");
    CHECK_EQ(cfg.port(), 6601);
    CHECK(cfg.socketPath().isEmpty());
}

TEST_CASE("PreferencesDialog accept saves socket path")
{
    resetConfig();
    auto &cfg = Config::instance();

    PreferencesDialog dlg;

    // Switch to socket mode and set path
    auto *combo = modeCombo(dlg);
    REQUIRE(combo != nullptr);
    combo->setCurrentIndex(1);

    QLineEdit *sockLine = socketField(dlg);
    REQUIRE(sockLine != nullptr);
    sockLine->setText("/run/mpd/socket");

    dlg.accept();

    CHECK_EQ(cfg.socketPath().toStdString(), "/run/mpd/socket");
    CHECK(cfg.host().isEmpty());  // TCP cleared
    CHECK_EQ(cfg.port(), 0);       // TCP cleared
}

// ── Multimedia keys tests ───────────────────────────────────────────────────

TEST_CASE("PreferencesDialog has multimedia keys group")
{
    resetConfig();
    PreferencesDialog dlg;
    // Find "Multimedia Keys" group box
    auto groups = dlg.findChildren<QGroupBox *>();
    auto it = std::find_if(groups.begin(), groups.end(),
        [](QGroupBox *g) { return g->title() == "Multimedia Keys"; });
    CHECK(it != groups.end());
}

TEST_CASE("PreferencesDialog multimedia keys has 8 row combos")
{
    resetConfig();
    PreferencesDialog dlg;

    // Find all QComboBox inside the Multimedia Keys group
    auto groups = dlg.findChildren<QGroupBox *>();
    QGroupBox *mmGroup = nullptr;
    for (auto *g : groups) {
        if (g->title() == "Multimedia Keys") {
            mmGroup = g;
            break;
        }
    }
    REQUIRE(mmGroup != nullptr);

    auto combos = mmGroup->findChildren<QComboBox *>();
    CHECK_EQ(combos.size(), 8);

    // Each combo should have 9 items (None + 8 actions)
    for (auto *c : combos)
        CHECK_EQ(c->count(), 9);
}

TEST_CASE("PreferencesDialog multimedia keys accept saves bindings")
{
    resetConfig();
    auto &cfg = Config::instance();

    PreferencesDialog dlg;
    auto groups = dlg.findChildren<QGroupBox *>();
    QGroupBox *mmGroup = nullptr;
    for (auto *g : groups) {
        if (g->title() == "Multimedia Keys") {
            mmGroup = g;
            break;
        }
    }
    REQUIRE(mmGroup != nullptr);

    // Find the XF86AudioPlay row by its label
    auto labels = mmGroup->findChildren<QLabel *>();
    QComboBox *playCombo = nullptr;
    for (auto *l : labels) {
        if (l->text().contains("XF86AudioPlay")) {
            // The combo is the next widget in form layout — find by buddy widget
            // In QFormLayout the combo is the 2nd column; we can find via the label's buddy
            // but QFormLayout doesn't set buddy; simpler: iterate combos and match
            // position via QFormLayout index.
            // Simpler: just grab the combo that is the 1st one in the layout order
            // by using QFormLayout directly.
            auto *fl = qobject_cast<QFormLayout *>(mmGroup->layout());
            if (!fl) break;
            for (int i = 0; i < fl->rowCount(); ++i) {
                QLayoutItem *lblItem = fl->itemAt(i, QFormLayout::LabelRole);
                if (lblItem && lblItem->widget() == l) {
                    QLayoutItem *fieldItem = fl->itemAt(i, QFormLayout::FieldRole);
                    if (fieldItem)
                        playCombo = qobject_cast<QComboBox *>(fieldItem->widget());
                    break;
                }
            }
            break;
        }
    }
    REQUIRE(playCombo != nullptr);

    // Change XF86AudioPlay to "Stop"
    playCombo->setCurrentIndex(playCombo->findData(static_cast<int>(MediaKeyAction::Stop)));

    dlg.accept();

    // Verify saved: the binding with keysym 0x1008ff11 should have action Stop
    auto bindings = cfg.mediaKeyBindings();
    auto it = std::find_if(bindings.begin(), bindings.end(),
        [](const MediaKeyBinding &b) { return b.keysym == 0x1008ff11; });
    REQUIRE(it != bindings.end());
    CHECK_EQ(it->action, MediaKeyAction::Stop);
}

// ── Playlist group tests ────────────────────────────────────────────────────

TEST_CASE("PreferencesDialog has playlist group")
{
    resetConfig();
    PreferencesDialog dlg;
    auto groups = dlg.findChildren<QGroupBox *>();
    auto it = std::find_if(groups.begin(), groups.end(),
        [](QGroupBox *g) { return g->title() == "Playlist"; });
    CHECK(it != groups.end());
}

TEST_CASE("PreferencesDialog playlist header markup loads and saves")
{
    resetConfig();
    auto &cfg = Config::instance();
    cfg.setPlaylistHeaderMarkup("$artist — $album");
    cfg.sync();

    PreferencesDialog dlg;
    auto lines = dlg.findChildren<QLineEdit *>();
    QLineEdit *headerLine = nullptr;
    for (auto *l : lines) {
        if (l->placeholderText().contains("markup", Qt::CaseInsensitive) ||
            l->placeholderText().contains("artist", Qt::CaseInsensitive)) {
            headerLine = l;
            break;
        }
    }
    REQUIRE(headerLine != nullptr);
    CHECK_EQ(headerLine->text().toStdString(), "$artist — $album");

    // Modify and save
    headerLine->setText("$title");
    dlg.accept();
    CHECK_EQ(cfg.playlistHeaderMarkup().toStdString(), "$title");
}

TEST_CASE("PreferencesDialog playlist highlight colour button exists")
{
    resetConfig();
    PreferencesDialog dlg;
    auto buttons = dlg.findChildren<QPushButton *>();
    int colorBtnCount = 0;
    for (auto *b : buttons) {
        if (b->toolTip().contains("highlight", Qt::CaseInsensitive))
            ++colorBtnCount;
    }
    CHECK_GE(colorBtnCount, 1);
}

// ── Metadata group tests ────────────────────────────────────────────────────

TEST_CASE("PreferencesDialog has metadata group")
{
    resetConfig();
    PreferencesDialog dlg;
    auto groups = dlg.findChildren<QGroupBox *>();
    auto it = std::find_if(groups.begin(), groups.end(),
        [](QGroupBox *g) { return g->title() == "Metadata"; });
    CHECK(it != groups.end());
}

TEST_CASE("PreferencesDialog metadata font combo is populated")
{
    resetConfig();
    PreferencesDialog dlg;
    auto fontCombos = dlg.findChildren<QFontComboBox *>();
    REQUIRE_EQ(fontCombos.size(), 1);
    CHECK_GE(fontCombos[0]->count(), 1); // At least one font available
}

TEST_CASE("PreferencesDialog metadata colour button exists")
{
    resetConfig();
    PreferencesDialog dlg;
    auto buttons = dlg.findChildren<QPushButton *>();
    int colorBtnCount = 0;
    for (auto *b : buttons) {
        if (b->toolTip().contains("colour", Qt::CaseInsensitive) ||
            b->toolTip().contains("color", Qt::CaseInsensitive))
            ++colorBtnCount;
    }
    CHECK_GE(colorBtnCount, 1);
}

// ── Count migrated items ────────────────────────────────────────────────────

TEST_CASE("PreferencesDialog has at least 8 QGroupBox widgets")
{
    resetConfig();
    PreferencesDialog dlg;
    auto groups = dlg.findChildren<QGroupBox *>();
    // Connection, Playback, Window, Proxy, Server, Tray, Playlist, Metadata, Multimedia Keys, Profiles
    CHECK_GE(groups.size(), 8);
}

// ── Серверные настройки: fading, выходы и ReplayGain (живут у MPD) ───────────
// Транспорт подменён наследником MpdCommands — сеть участвует только в живом кейсе.

namespace {

/// «Сервер» с готовыми ответами; команды записываются для проверки.
class FakeServer : public MpdCommands {
public:
    FakeServer() : MpdCommands(&conn_) {}

    int crossfadeSeconds() override { return fade_; }
    void setCrossfade(int seconds) override
    {
        ++crossfadeCalls;
        lastFade = seconds;
        // Как настоящий сервер: выставленное значение видно следующему чтению,
        // ноль — это выключенный фейд.
        fade_ = qMax(0, seconds);
    }

    int replayGainMode() override { return gain_; }
    void setReplayGainMode(int mode) override
    {
        ++gainCalls;
        lastGain = mode;
        gain_ = mode;
    }

    /// Асинхронный запрос в тесте обязан быть синхронным: иначе сигнал не дойдёт
    /// до момента, когда тест проверяет состояние диалога.
    void requestReplayGainMode() override
    {
        emit replayGainModeReady(gain_);
    }

    void requestOutputs() override
    {
        cachedOutputs_ = devices;
        emit outputsReady();
    }

    QVector<MpdOutput> outputs() const override { return devices; }

    void setOutputEnabled(int id, bool on) override
    {
        outputCalls.append(qMakePair(id, on));
        for (MpdOutput &dev : devices)
            if (dev.id == id)
                dev.enabled = on;
    }

    Connection conn_;
    int fade_ = 0;      ///< crossfade сервера (-1 — «нет соединения»)
    int gain_ = 0;      ///< режим ReplayGain
    QVector<MpdOutput> devices;
    QList<QPair<int, bool>> outputCalls;   ///< (id, включить?) по порядку
    int crossfadeCalls = 0;
    int lastFade = -1;
    int gainCalls = 0;
    int lastGain = -1;
};

QGroupBox *liveGroup(PreferencesDialog &dlg)
{
    return dlg.findChild<QGroupBox *>(QStringLiteral("liveServerGroup"));
}

} // namespace

TEST_CASE("группа серверных настроек выключена, пока транспорт не привязан")
{
    resetConfig();
    PreferencesDialog dlg;

    QGroupBox *group = liveGroup(dlg);
    REQUIRE(group != nullptr);
    CHECK_FALSE(group->isEnabled());
    // Сервера нет — окно обязано сказать это словами, а не показать нули.
    auto *hint = dlg.findChild<QLabel *>(QStringLiteral("fadeHint"));
    REQUIRE(hint != nullptr);
    CHECK_EQ(hint->text(), QStringLiteral("Not connected"));
}

TEST_CASE("bindServer заполняет fading, ReplayGain и выходы значениями сервера")
{
    resetConfig();
    FakeServer server;
    server.fade_ = 5;
    server.gain_ = 2;
    server.devices = {{0, QStringLiteral("Speakers"), true},
                      {1, QStringLiteral("Headphones"), false}};

    PreferencesDialog dlg;
    dlg.bindServer(&server);

    CHECK(liveGroup(dlg)->isEnabled());
    auto *enable = dlg.findChild<QCheckBox *>(QStringLiteral("crossfadeEnable"));
    auto *secs   = dlg.findChild<QSpinBox *>(QStringLiteral("crossfadeSec"));
    REQUIRE(enable != nullptr);
    REQUIRE(secs != nullptr);
    CHECK(enable->isChecked());
    CHECK_EQ(secs->value(), 5);
    CHECK(secs->isEnabled());

    auto *gain = dlg.findChild<QComboBox *>(QStringLiteral("replayGainCombo"));
    REQUIRE(gain != nullptr);
    CHECK_EQ(gain->currentIndex(), 2);

    auto *list = dlg.findChild<QListWidget *>(QStringLiteral("outputList"));
    REQUIRE(list != nullptr);
    REQUIRE_EQ(list->count(), 2);
    CHECK_EQ(list->item(0)->text(), QStringLiteral("Speakers"));
    CHECK(list->item(0)->checkState() == Qt::Checked);
    CHECK(list->item(1)->checkState() == Qt::Unchecked);

    // Заливка не считается правкой: ни одной команды серверу.
    CHECK_EQ(server.crossfadeCalls, 0);
    CHECK_EQ(server.gainCalls, 0);
    CHECK(server.outputCalls.isEmpty());
}

TEST_CASE("тумблер выхода шлёт команду по идентификатору, а не по имени")
{
    resetConfig();
    FakeServer server;
    // Одинаковые имена — норма (два «null output» в конфигурации): различает только id.
    server.devices = {{3, QStringLiteral("null output"), false},
                      {7, QStringLiteral("null output"), false}};

    PreferencesDialog dlg;
    dlg.bindServer(&server);

    auto *list = dlg.findChild<QListWidget *>(QStringLiteral("outputList"));
    REQUIRE(list != nullptr);
    list->item(1)->setCheckState(Qt::Checked);

    REQUIRE_EQ(server.outputCalls.size(), 1);
    CHECK_EQ(server.outputCalls.first().first, 7);
    CHECK(server.outputCalls.first().second);
}

TEST_CASE("снятие галочки fading выключает crossfade нулём")
{
    resetConfig();
    FakeServer server;
    server.fade_ = 4;

    PreferencesDialog dlg;
    dlg.bindServer(&server);

    auto *enable = dlg.findChild<QCheckBox *>(QStringLiteral("crossfadeEnable"));
    REQUIRE(enable != nullptr);
    enable->setChecked(false);
    CHECK_EQ(server.lastFade, 0);   // выключение — именно `crossfade 0`
    CHECK_FALSE(dlg.findChild<QSpinBox *>(QStringLiteral("crossfadeSec"))->isEnabled());

    // Обратное включение шлёт сохранённую цифру спина.
    enable->setChecked(true);
    CHECK_EQ(server.lastFade, 4);
}

TEST_CASE("правка времени фейда уходит командой только при включённом тумблере")
{
    resetConfig();
    FakeServer server;

    PreferencesDialog dlg;
    dlg.bindServer(&server);

    auto *secs = dlg.findChild<QSpinBox *>(QStringLiteral("crossfadeSec"));
    REQUIRE(secs != nullptr);
    secs->setValue(9);                       // фейд выключен — команды нет
    CHECK_EQ(server.crossfadeCalls, 0);

    dlg.findChild<QCheckBox *>(QStringLiteral("crossfadeEnable"))->setChecked(true);
    CHECK_EQ(server.lastFade, 9);            // включение отправляет текущую цифру
}

TEST_CASE("смена ReplayGain шлёт режим по индексу списка")
{
    resetConfig();
    FakeServer server;

    PreferencesDialog dlg;
    dlg.bindServer(&server);

    auto *gain = dlg.findChild<QComboBox *>(QStringLiteral("replayGainCombo"));
    REQUIRE(gain != nullptr);
    gain->setCurrentIndex(1);   // Track
    CHECK_EQ(server.lastGain, 1);
}

TEST_CASE("без соединения группа снова гаснет и говорит Not connected")
{
    resetConfig();
    FakeServer server;
    server.fade_ = -1;   // транспорт есть, сервер молчит

    PreferencesDialog dlg;
    dlg.bindServer(&server);

    CHECK_FALSE(liveGroup(dlg)->isEnabled());
    auto *hint = dlg.findChild<QLabel *>(QStringLiteral("fadeHint"));
    REQUIRE(hint != nullptr);
    CHECK_EQ(hint->text(), QStringLiteral("Not connected"));

    // Соединение появилось — перечитывание возвращает группу к жизни.
    server.fade_ = 3;
    QMetaObject::invokeMethod(&dlg, "refreshServerSettings", Qt::DirectConnection);
    CHECK(liveGroup(dlg)->isEnabled());
}

// ── Живой кейс: выходы и crossfade настоящего сервера ───────────────────────

TEST_CASE("живой MPD: окно показывает выходы и меняет их состояние")
{
    const QString socket = qEnvironmentVariable("GMPC_QT_TEST_MPD");
    if (socket.isEmpty()) {
        MESSAGE("GMPC_QT_TEST_MPD не задан — интеграционная проверка пропущена");
        return;
    }

    Connection conn;
    REQUIRE(conn.connectToServer(socket, 0, QString(), 5000));
    MpdCommands cmds(&conn);

    PreferencesDialog dlg;
    dlg.bindServer(&cmds);
    CHECK(liveGroup(dlg)->isEnabled());

    auto *list = dlg.findChild<QListWidget *>(QStringLiteral("outputList"));
    REQUIRE(list != nullptr);
    // В служебной конфигурации объявлен «null output» — список не имеет права быть пустым.
    REQUIRE_GE(list->count(), 1);

    const int id = list->item(0)->data(Qt::UserRole).toInt();
    const bool wasEnabled = list->item(0)->checkState() == Qt::Checked;
    list->item(0)->setCheckState(wasEnabled ? Qt::Unchecked : Qt::Checked);

    // Состояние спрашиваем у сервера отдельным чтением: тумблер мог соврать.
    bool now = !wasEnabled;
    for (const MpdOutput &dev : cmds.outputs())
        if (dev.id == id)
            now = dev.enabled;
    CHECK_EQ(now, !wasEnabled);

    // Возвращаем сервер как был — он служебный и переживёт этот тест.
    list->item(0)->setCheckState(wasEnabled ? Qt::Checked : Qt::Unchecked);
    conn.disconnect();
}

// ── Валидация значений при нажатии Ok ───────────────────────────────────────

/// Поле-путь по тексту его подсказки — так поля ищут и выше по этому файлу.
static QLineEdit *pathField(PreferencesDialog &dlg, const QString &needle)
{
    const QList<QLineEdit *> lines = dlg.findChildren<QLineEdit *>();
    for (QLineEdit *line : lines)
        if (line->placeholderText().contains(needle, Qt::CaseInsensitive))
            return line;
    return nullptr;
}

static QCheckBox *checkBox(PreferencesDialog &dlg, const QString &needle)
{
    const QList<QCheckBox *> boxes = dlg.findChildren<QCheckBox *>();
    for (QCheckBox *box : boxes)
        if (box->text().contains(needle, Qt::CaseInsensitive))
            return box;
    return nullptr;
}

/** @brief Окно в состоянии, где жаловаться не на что.
 *
 *  `resetConfig()` приводит не все ключи — прокси, каталог M3U и трей он не
 *  касается, так что в окно они приехали бы из настоящего config машины, на
 *  которой крутится тест; «чистый» кейс ловил бы чужие настройки.
 */
static void makeSane(PreferencesDialog &dlg)
{
    QLineEdit *music = pathField(dlg, "path/to/music");
    REQUIRE(music != nullptr);
    music->clear();
    if (QLineEdit *m3u = pathField(dlg, "streams/m3u"))
        m3u->clear();
    if (QCheckBox *proxy = checkBox(dlg, "HTTP proxy"))
        proxy->setChecked(false);
    if (QCheckBox *hidden = checkBox(dlg, "Start hidden"))
        hidden->setChecked(false);
    QCheckBox *tray = checkBox(dlg, "system tray");
    REQUIRE(tray != nullptr);
    tray->setChecked(true);
}

/** @brief Время от времени тесту нужно владеет MPD_* — и отдать их обратно.
 *
 *  Тот же приём, что в test-mpd-env.cpp: переменные гасятся и до, и после,
 *  чтобы собственный MPD_HOST разработчика не протёк в результат и не остался
 *  висеть для следующих кейсов.
 */
struct OwnMpdEnv
{
    OwnMpdEnv() { clear(); }
    ~OwnMpdEnv() { clear(); }

    static void clear()
    {
        qputenv("MPD_HOST", "");
        qputenv("MPD_PORT", "");
        qputenv("MPD_PASSWORD", "");
        qputenv("MPD_TIMEOUT", "");
    }
    static void host(const char *v) { qputenv("MPD_HOST", v); }
    static void port(const char *v) { qputenv("MPD_PORT", v); }
};

/// Что показал модальный диалог, пока тест в него кликал.
struct BoxAnswer
{
    bool shown = false;
    QString info;
    QMessageBox::StandardButton clicked = QMessageBox::NoButton;
};

/** @brief Выполняет @p action, отвечая @p wanted в первом же модальном QMessageBox.
 *
 *  Таймер заводится до действия: `QMessageBox::exec()` крутит собственный
 *  вложенный цикл событий, и тик попадает именно в него — заведённый после
 *  `accept()` он не сработал бы никогда и тест повис на предупреждении (тот же
 *  приём, что в test-stream-preflight.cpp).
 */
template <typename Action>
static BoxAnswer clickThrough(Action action, QMessageBox::StandardButton wanted)
{
    BoxAnswer answer;
    QTimer poll;
    poll.setInterval(20);
    QObject::connect(&poll, &QTimer::timeout, [&poll, &answer, wanted]() {
        const QList<QWidget *> tops = QApplication::topLevelWidgets();
        for (QWidget *w : tops)
        {
            auto *box = qobject_cast<QMessageBox *>(w);
            if (!box || !box->isVisible())
                continue;
            answer.shown = true;
            answer.info = box->informativeText();
            const QList<QAbstractButton *> buttons = box->buttons();
            for (QAbstractButton *b : buttons)
                if (box->standardButton(b) == wanted)
                {
                    answer.clicked = wanted;
                    poll.stop();
                    b->click();
                    return;
                }
            // Кнопки нет: закрываем как есть, чтобы провалившийся тест выдал
            // отчёт, а не висел до конца сборочного задания.
            poll.stop();
            box->close();
            return;
        }
    });
    poll.start();
    action();
    poll.stop();
    return answer;
}

TEST_CASE("пустой адрес при пустом окружении — единственная претензия")
{
    resetConfig();
    auto &cfg = Config::instance();
    cfg.setHost(QString());
    cfg.setPort(0);
    cfg.sync();

    OwnMpdEnv env;      // и окружение молчит: адрес брать неоткуда
    PreferencesDialog dlg;
    makeSane(dlg);

    const QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    // Не «подключаться некуда»: при пустом адресе libmpdclient сама берёт
    // localhost:6600 — честно сказать именно то, что сохранено ничего.
    CHECK(why.first().contains(QStringLiteral("localhost:6600")));
}

TEST_CASE("MPD_HOST и MPD_PORT гасят предупреждение о пустом адресе")
{
    resetConfig();
    auto &cfg = Config::instance();
    cfg.setHost(QString());
    cfg.setPort(0);
    cfg.sync();

    OwnMpdEnv env;
    PreferencesDialog dlg;
    makeSane(dlg);
    QLineEdit *host = dlg.findChild<QLineEdit *>(QStringLiteral("prefHost"));
    REQUIRE(host != nullptr);

    env.host("mpd.internal");
    CHECK(dlg.problems().isEmpty());

    env.clear();
    env.port("10088");
    CHECK(dlg.problems().isEmpty());

    // Явное значение важнее окружения (mpd-env.h, приоритет 1): раз поле
    // заполнено, спрос с него — даже когда MPD_HOST прикрывает адрес.
    host->setText(QStringLiteral("http://mpd.internal"));
    const QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("looks like a URL")));
}

TEST_CASE("режим сокета без пути ругается, только если окружение молчит")
{
    resetConfig();
    OwnMpdEnv env;
    PreferencesDialog dlg;
    makeSane(dlg);
    modeCombo(dlg)->setCurrentIndex(1);

    QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("promises a Unix socket")));

    env.host("/run/mpd/socket");
    CHECK(dlg.problems().isEmpty());
}

TEST_CASE("директории нет — и о том же сказано в предупреждении")
{
    resetConfig();
    PreferencesDialog dlg;
    makeSane(dlg);
    pathField(dlg, "path/to/music")->setText(QStringLiteral("/no/such/music/here"));

    const QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("does not exist")));
}

TEST_CASE("пустая директория названа пустой, а не отсутствующей")
{
    resetConfig();
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    PreferencesDialog dlg;
    makeSane(dlg);
    pathField(dlg, "path/to/music")->setText(dir.path());

    const QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("is empty")));
    // Ложный диагноз стоил бы пользователю похода в файловый менеджер за
    // директорией, которая на месте.
    CHECK_FALSE(why.first().contains(QStringLiteral("does not exist")));
}

TEST_CASE("не директория и директория без прав названы своими словами")
{
    resetConfig();
    QTemporaryDir dir;
    REQUIRE(dir.isValid());

    PreferencesDialog dlg;
    makeSane(dlg);
    QLineEdit *music = pathField(dlg, "path/to/music");

    QFile track(dir.filePath("one.mp3"));
    REQUIRE(track.open(QIODevice::WriteOnly));
    track.close();
    music->setText(track.fileName());
    QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("is a file, not a directory")));

    if (geteuid() == 0)
    {
        MESSAGE("под root любой каталог читаем — проверка прав пропущена");
        return;
    }
    const QString locked = dir.path() + QStringLiteral("/locked");
    REQUIRE(QDir(dir.path()).mkpath(QStringLiteral("locked")));
    REQUIRE(QFile::setPermissions(locked, QFileDevice::Permissions(0)));
    music->setText(locked);
    why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("cannot be read")));
    // Без прав QTemporaryDir не сможет удалить за собой дерево.
    QFile::setPermissions(locked, QFileDevice::ReadOwner | QFileDevice::WriteOwner
                                      | QFileDevice::ExeOwner);
}

TEST_CASE("путь с пробелом, тильдой или без начала — диагноз про форму пути")
{
    resetConfig();
    PreferencesDialog dlg;
    makeSane(dlg);
    QLineEdit *music = pathField(dlg, "path/to/music");

    auto complainAbout = [&](const QString &value, const QString &phrase) {
        music->setText(value);
        const QStringList why = dlg.problems();
        INFO(value);
        REQUIRE_EQ(why.size(), 1);
        CHECK(why.first().contains(phrase));
        // «Директории нет» — ложь для пути, у которого висячий пробел или
        // нераскрытая тильда: на диске он ищет «~/music», а не домашний каталог.
        CHECK_FALSE(why.first().contains(QStringLiteral("does not exist")));
    };

    complainAbout(QStringLiteral(" /tmp "), QStringLiteral("spaces"));
    complainAbout(QStringLiteral("~/music"), QStringLiteral("does not expand"));
    complainAbout(QStringLiteral("music"), QStringLiteral("not an absolute path"));
}

TEST_CASE("адрес: порт и URL в поле хоста, IPv6 и чужой режим в покое")
{
    resetConfig();
    PreferencesDialog dlg;
    makeSane(dlg);
    QLineEdit *host = dlg.findChild<QLineEdit *>(QStringLiteral("prefHost"));
    REQUIRE(host != nullptr);

    auto complainAbout = [&](const QString &value, const QString &phrase) {
        host->setText(value);
        const QStringList why = dlg.problems();
        INFO(value);
        REQUIRE_EQ(why.size(), 1);
        CHECK(why.first().contains(phrase));
    };

    complainAbout(QStringLiteral("mpd.example.com:6600"), QStringLiteral("carries the port"));
    complainAbout(QStringLiteral("http://mpd.example.com"), QStringLiteral("looks like a URL"));
    complainAbout(QStringLiteral(" mpd "), QStringLiteral("spaces"));

    // Двойное двоеточие и квадратные скобки — IPv6; трогать их нельзя: проверка
    // срабатывает ровно на один разделитель без скобок.
    host->setText(QStringLiteral("fe80::1"));
    CHECK(dlg.problems().isEmpty());
    host->setText(QStringLiteral("[::1]:6600"));
    CHECK(dlg.problems().isEmpty());

    // В режиме сокета поле хоста не участвует: ругаться на него — выдумывать
    // проблему в настройке, которая сейчас закрыта.
    QLineEdit *sock = pathField(dlg, "mpd.sock");
    REQUIRE(sock != nullptr);
    modeCombo(dlg)->setCurrentIndex(1);
    sock->setText(QStringLiteral("/run/mpd/socket"));
    host->setText(QStringLiteral("http://mpd.example.com"));
    CHECK(dlg.problems().isEmpty());

    sock->setText(QStringLiteral("~/mpd.sock"));
    QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("does not expand")));
    sock->setText(QStringLiteral("/run/mpd/socket"));
    CHECK(dlg.problems().isEmpty());
}

TEST_CASE("противоречия: прокси без хоста и скрытый старт без трея")
{
    resetConfig();
    PreferencesDialog dlg;
    makeSane(dlg);

    checkBox(dlg, "HTTP proxy")->setChecked(true);
    QStringList why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("proxy is switched on")));
    QLineEdit *proxyHost = pathField(dlg, "proxy.example.com");
    REQUIRE(proxyHost != nullptr);
    proxyHost->setText(QStringLiteral("proxy.internal"));
    CHECK(dlg.problems().isEmpty());

    // Скрытое окно поднимает только иконка в трее — без неё приложение
    // недоступно до убийства процесса. С треем же всё в порядке: ровно так
    // окно и живёт, когда его убирают в лоток при закрытии.
    checkBox(dlg, "HTTP proxy")->setChecked(false);
    checkBox(dlg, "Start hidden")->setChecked(true);
    CHECK(dlg.problems().isEmpty());

    checkBox(dlg, "system tray")->setChecked(false);
    why = dlg.problems();
    REQUIRE_EQ(why.size(), 1);
    CHECK(why.first().contains(QStringLiteral("nothing can bring it back")));

    checkBox(dlg, "Start hidden")->setChecked(false);
    CHECK(dlg.problems().isEmpty());
}

TEST_CASE("Ok записывает вопреки предупреждению, Отмена — нет")
{
    resetConfig();
    auto &cfg = Config::instance();
    PreferencesDialog dlg;
    makeSane(dlg);
    QLineEdit *host = dlg.findChild<QLineEdit *>(QStringLiteral("prefHost"));
    REQUIRE(host != nullptr);
    host->setText(QStringLiteral("http://mpd.example.com"));

    const BoxAnswer cancelled =
        clickThrough([&dlg] { dlg.accept(); }, QMessageBox::Cancel);
    CHECK(cancelled.shown);
    CHECK(cancelled.info.contains(QStringLiteral("looks like a URL")));
    CHECK_EQ(cfg.host().toStdString(), "127.0.0.1");   // из resetConfig — не тронут
    CHECK_EQ(dlg.result(), 0);   // окно осталось, есть что исправить

    const BoxAnswer ok =
        clickThrough([&dlg] { dlg.accept(); }, QMessageBox::Ok);
    CHECK(ok.shown);
    CHECK_EQ(cfg.host().toStdString(), "http://mpd.example.com");
    CHECK_EQ(dlg.result(), QDialog::Accepted);

    resetConfig();   // не оставляем в config адрес-URL
}

TEST_CASE("Галка меню «Server» в трее читает настройку и возвращает её")
{
    resetConfig();
    auto &cfg = Config::instance();
    cfg.setTrayServerMenu(true);
    cfg.sync();

    {
        PreferencesDialog dlg;
        makeSane(dlg);
        QCheckBox *box = checkBox(dlg, "Server menu");
        REQUIRE(box != nullptr);
        CHECK(box->isChecked());   // включено — галка стоит, а не снята по умолчанию

        box->setChecked(false);
        dlg.accept();
    }

    // Слово пользователя дошло до настройки, а не осталось галкой в закрытом окне:
    // иначе «отключил» пережило бы только этот запуск.
    CHECK_FALSE(cfg.trayServerMenu());

    {
        PreferencesDialog again;
        QCheckBox *box = checkBox(again, "Server menu");
        REQUIRE(box != nullptr);
        CHECK_FALSE(box->isChecked());   // следующее окно показывает сохранённое
    }

    cfg.setTrayServerMenu(true);
    cfg.sync();   // чужую машину с выключенным меню не оставляем
}

// ── Владелец адреса: профили ────────────────────────────────────────────────
//
// Раньше профили были отдельным списком, чьи поля не читал никто: «Add» плодил
// запись, «Delete» её убирала, а подключение жило ручными настройками. Кейсы
// ниже держат ровно то, что делало профили бесполезными: адрес поля берут у
// выбранного владельца, Ok пишет выбранный профиль в profiles/active, а удаление
// не оставляет ссылку на несуществующий профиль.

TEST_CASE("Владелец адреса по умолчанию — ручные настройки")
{
    resetConfig();
    Config::instance().setHost("manual.example");
    PreferencesDialog dlg;

    CHECK_EQ(ownerCombo(dlg)->currentIndex(), 0);
    CHECK_EQ(ownerCombo(dlg)->itemText(0), "Manual settings");
    CHECK_FALSE(profileNameField(dlg)->isEnabled());
    CHECK_FALSE(profileButton(dlg, "prefProfileDelete")->isEnabled());
    CHECK_EQ(hostField(dlg)->text(), "manual.example");
}

TEST_CASE("Save as profile забирает поля и становится владельцем")
{
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().setPort(6600);
    PreferencesDialog dlg;

    hostField(dlg)->setText("10.0.0.7");
    portField(dlg)->setValue(6611);
    passwordField(dlg)->setText("sesame");
    profileNameField(dlg)->setText("Work");
    profileButton(dlg, "prefProfileSave")->click();
    // Владелец переключился на нового, поля и имя переехали вместе с ним:
    // иначе свежий профиль нельзя было ни переименовать, ни удалить.
    CHECK_EQ(ownerCombo(dlg)->currentText(), "Work");
    CHECK_EQ(profileNameField(dlg)->text(), "Work");
    CHECK(profileNameField(dlg)->isEnabled());
    CHECK(profileButton(dlg, "prefProfileDelete")->isEnabled());

    dlg.accept();
    const QList<ConnectionProfile> saved = Config::instance().profiles();
    REQUIRE(saved.size() == 1);
    CHECK_EQ(saved[0].name, "Work");
    CHECK_EQ(saved[0].host, "10.0.0.7");
    CHECK_EQ(saved[0].port, 6611);
    CHECK_EQ(saved[0].password, "sesame");
    CHECK_EQ(Config::instance().activeProfile(), "Work");
    // Адрес, введённый до «Save as», остаётся и в ручных настройках: на момент
    // правки поля принадлежали им, а «Save as» копирует адрес в профиль, но не
    // отменяет уже сделанную правку. То, что правка при профиле-владельце ручные
    // настройки не трогает, — у следующего кейса.
    CHECK_EQ(Config::instance().host(), "10.0.0.7");
}

TEST_CASE("правка при активном профиле не трогает ручные настройки")
{
    resetConfig();
    Config::instance().setHost("manual.example");
    ConnectionProfile work;
    work.name = "Work";
    work.host = "10.0.0.7";
    work.port = 6611;
    Config::instance().setProfiles({work});
    Config::instance().setActiveProfile("Work");

    {
        PreferencesDialog dlg;
        CHECK_EQ(ownerCombo(dlg)->currentText(), "Work");
        CHECK_EQ(hostField(dlg)->text(), "10.0.0.7");
        CHECK_EQ(portField(dlg)->value(), 6611);
        CHECK(profileNameField(dlg)->isEnabled());

        hostField(dlg)->setText("192.168.0.9");
        dlg.accept();
    }
    {
        PreferencesDialog dlg;
        REQUIRE(Config::instance().profiles().size() == 1);
        CHECK_EQ(Config::instance().profiles()[0].host, "192.168.0.9");
        CHECK_EQ(Config::instance().activeProfile(), "Work");
        CHECK_EQ(Config::instance().host(), "manual.example");
        // Переключение на ручной режим показывает ручной адрес, а не профиль.
        ownerCombo(dlg)->setCurrentIndex(0);
        CHECK_EQ(hostField(dlg)->text(), "manual.example");
    }
}

TEST_CASE("переключение владельца сохраняет оба адреса")
{
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().setPort(6600);
    ConnectionProfile home;
    home.name = "Home";
    home.host = "192.168.0.5";
    home.port = 6680;
    Config::instance().setProfiles({home});

    PreferencesDialog dlg;
    // Профиль ищется по имени, а не по индексу: ниже списка служебных владельцев
    // стал больше, и цифры поехали бы по всем кейсам разом.
    QComboBox *owners = ownerCombo(dlg);
    owners->setCurrentIndex(0);
    CHECK_EQ(hostField(dlg)->text(), "manual.example");
    owners->setCurrentIndex(owners->findText(QStringLiteral("Home")));
    CHECK_EQ(hostField(dlg)->text(), "192.168.0.5");
    owners->setCurrentIndex(0);
    CHECK_EQ(hostField(dlg)->text(), "manual.example");
    dlg.accept();
    CHECK_EQ(Config::instance().profiles()[0].host, "192.168.0.5");
    CHECK_EQ(Config::instance().host(), "manual.example");
}

TEST_CASE("переименование активного профиля сохраняет ссылку")
{
    resetConfig();
    ConnectionProfile work;
    work.name = "Work";
    work.host = "10.0.0.7";
    Config::instance().setProfiles({work});
    Config::instance().setActiveProfile("Work");

    PreferencesDialog dlg;
    profileNameField(dlg)->setText("Studio");
    dlg.accept();
    CHECK_EQ(Config::instance().profiles()[0].name, "Studio");
    CHECK_EQ(Config::instance().activeProfile(), "Studio");
}

TEST_CASE("удаление активного профиля возвращает к ручным настройкам")
{
    resetConfig();
    Config::instance().setHost("manual.example");
    ConnectionProfile work;
    work.name = "Work";
    work.host = "10.0.0.7";
    Config::instance().setProfiles({work});
    Config::instance().setActiveProfile("Work");

    PreferencesDialog dlg;
    CHECK_EQ(ownerCombo(dlg)->currentText(), "Work");
    profileButton(dlg, "prefProfileDelete")->click();
    CHECK_EQ(ownerCombo(dlg)->currentIndex(), 0);
    CHECK_EQ(hostField(dlg)->text(), "manual.example");
    dlg.accept();

    CHECK(Config::instance().profiles().isEmpty());
    // Осиротевшая ссылка — та болезнь, из-за которой профиль «не выбирался»:
    // active обязан стать пустым, а не указывать на удалённое имя.
    CHECK(Config::instance().activeProfile().isEmpty());
    CHECK_EQ(Config::instance().host(), "manual.example");
}

TEST_CASE("активный профиль при открывании перетягивает поля на себя")
{
    resetConfig();
    Config::instance().setHost("manual.example");
    ConnectionProfile work;
    work.name = "Work";
    work.host = "10.0.0.7";
    work.port = 6611;
    work.socketPath = "/tmp/work.mpd";
    work.autoConnect = true;
    Config::instance().setProfiles({work});
    Config::instance().setActiveProfile("Work");

    PreferencesDialog dlg;
    CHECK_EQ(ownerCombo(dlg)->currentText(), "Work");
    // Сокет профиля важнее его же host:port — как при подключении.
    CHECK_EQ(modeCombo(dlg)->currentIndex(), 1);
    CHECK_EQ(socketField(dlg)->text(), "/tmp/work.mpd");
    CHECK(autoConnectBox(dlg)->isChecked());
    // Профиль перетянул и адрес, и ручной буфер: ручной режим остался прежним.
    ownerCombo(dlg)->setCurrentIndex(0);
    CHECK_EQ(modeCombo(dlg)->currentIndex(), 0);
    CHECK_EQ(hostField(dlg)->text(), "manual.example");
}

// ── Владелец «окружение» ────────────────────────────────────────────────────
//
// Адрес из MPD_HOST/MPD_PORT/MPD_PASSWORD и раньше работал, но только как
// доводка: непустые ручные настройки его перекрывали, а в окне о его
// существовании не было сказано ни слова — нельзя было ни включить его, ни
// понять, почему введённый адрес игнорируется. Кейсы ниже держат три вещи:
// пункт есть всегда, поля под ним неактивны, и Ok не пишет то, чем окно не
// владеет.

TEST_CASE("пункт «Environment» есть всегда, даже когда MPD_* молчат")
{
    OwnMpdEnv env;
    resetConfig();
    PreferencesDialog dlg;

    QComboBox *owners = ownerCombo(dlg);
    REQUIRE(owners != nullptr);
    CHECK_EQ(owners->itemText(1), "Environment");
    CHECK_EQ(owners->count(), 2);        // профилей нет — остались два служебных пункта
    CHECK_EQ(owners->currentIndex(), 0); // resetConfig выбрал ручные настройки

    // Пока владелец не «окружение», поля живые: пункт сам собой не выбирается.
    CHECK(modeCombo(dlg)->isEnabled());
    CHECK(hostField(dlg)->isEnabled());
    CHECK(portField(dlg)->isEnabled());
    CHECK(passwordField(dlg)->isEnabled());
}

TEST_CASE("MPD_* владеют адресом, только если владельца не выбирали")
{
    OwnMpdEnv env;
    env.host("mpd.internal");
    env.port("10088");
    resetConfig();
    Config::instance().setHost("manual.example");

    {
        // resetConfig записал `profiles/active` пустой строкой — это выбор,
        // а не молчание (Ok в окне пишет ручные настройки именно так). Ручная
        // правка адреса не должна вдруг возвращать власть MPD_HOST.
        PreferencesDialog dlg;
        CHECK_EQ(ownerCombo(dlg)->currentIndex(), 0);
        CHECK_EQ(hostField(dlg)->text(), "manual.example");
    }

    Config::instance().clearActiveProfile();
    CHECK_FALSE(Config::instance().hasActiveProfile());
    {
        PreferencesDialog dlg;
        CHECK_EQ(ownerCombo(dlg)->currentText(), "Environment");
        // Окно показывает того же хозяина, чей адрес подключён, — иначе первый
        // же Ok переписал бы настройки на адрес, которого пользователь не выбирал.
        CHECK_EQ(hostField(dlg)->text(), "mpd.internal");
        CHECK_EQ(portField(dlg)->value(), 10088);
    }
}

TEST_CASE("под «окружением» поля адреса неактивны, галка автоподключения живая")
{
    OwnMpdEnv env;
    env.host("mpd.internal");
    env.port("10088");
    qputenv("MPD_PASSWORD", "sesame");
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().clearActiveProfile();

    PreferencesDialog dlg;
    ownerCombo(dlg)->setCurrentIndex(1);      // «Environment»

    CHECK_FALSE(modeCombo(dlg)->isEnabled());
    CHECK_FALSE(hostField(dlg)->isEnabled());
    CHECK_FALSE(portField(dlg)->isEnabled());
    CHECK_FALSE(socketField(dlg)->isEnabled());
    CHECK_FALSE(passwordField(dlg)->isEnabled());
    // Имя и «Удалить» касаются профилей; при окружении их нет ни для чего.
    CHECK_FALSE(profileNameField(dlg)->isEnabled());
    CHECK_FALSE(profileButton(dlg, "prefProfileDelete")->isEnabled());
    // Автоподключение — не адрес: MPD_* про запуск приложения молчат.
    CHECK(autoConnectBox(dlg)->isEnabled());

    // Поля показывают то, что обещают переменные, — показывают, не присваивая.
    CHECK_EQ(hostField(dlg)->text(), "mpd.internal");
    CHECK_EQ(portField(dlg)->value(), 10088);
    CHECK_EQ(passwordField(dlg)->text(), "sesame");

    // И обратно: ручные настройки снова редактируемы, со своим адресом.
    ownerCombo(dlg)->setCurrentIndex(0);
    CHECK(hostField(dlg)->isEnabled());
    CHECK(modeCombo(dlg)->isEnabled());
    CHECK_EQ(hostField(dlg)->text(), "manual.example");
}

TEST_CASE("Ok под «окружением» пишет владельца, а не поля адреса")
{
    OwnMpdEnv env;
    env.host("mpd.internal");
    resetConfig();
    Config::instance().setHost("manual.example");
    Config::instance().setPort(6611);
    Config::instance().setPassword("manual-pass");
    Config::instance().sync();

    PreferencesDialog dlg;
    makeSane(dlg);
    ownerCombo(dlg)->setCurrentIndex(1);

    // Запись в неактивное поле — то, что сделала бы программа (Qt пользователю
    // его не даст): в ручные настройки значение уйти не должно, адрес не наш.
    hostField(dlg)->setText("typed.example");
    autoConnectBox(dlg)->setChecked(false);
    dlg.accept();

    CHECK_EQ(Config::instance().activeProfile(),
             ConnectionTarget::environmentOwnerName());
    CHECK_EQ(Config::instance().host(), "manual.example");
    CHECK_EQ(Config::instance().port(), 6611);
    CHECK_EQ(Config::instance().password(), "manual-pass");
    CHECK(Config::instance().profiles().isEmpty());
    CHECK_FALSE(Config::instance().autoConnect());   // галка была наша — её и записали

    Config::instance().setActiveProfile(QString());
    Config::instance().setAutoConnect(true);
    Config::instance().sync();   // чужую машину с «окружением» вместо адреса не оставляем
}

TEST_CASE("под «окружением» пустые поля адреса — не претензия")
{
    OwnMpdEnv env;      // переменные молчат: поля под этим владельцем пустые
    resetConfig();
    PreferencesDialog dlg;
    makeSane(dlg);
    ownerCombo(dlg)->setCurrentIndex(1);

    // Пустое поле — не безумное значение: окно его не сохраняло бы, и роптать на
    // значения, которые здесь не правятся, — шум вместо диагноза.
    CHECK(dlg.problems().isEmpty());
}

TEST_CASE("зарезервированное имя владельца профилем не станет")
{
    OwnMpdEnv env;
    resetConfig();
    PreferencesDialog dlg;
    hostField(dlg)->setText("10.0.0.7");
    profileNameField(dlg)->setText(ConnectionTarget::environmentOwnerName());
    profileButton(dlg, "prefProfileSave")->click();
    dlg.accept();

    const QList<ConnectionProfile> saved = Config::instance().profiles();
    REQUIRE(saved.size() == 1);
    // Имя заменено: `profiles/active` с таким значением значит «адрес из MPD_*»,
    // и профиль-тёзка дал бы одной записи INI два разных смысла.
    CHECK(saved[0].name != ConnectionTarget::environmentOwnerName());
    CHECK_FALSE(saved[0].name.isEmpty());
    CHECK_EQ(Config::instance().activeProfile(), saved[0].name);
}

int main(int argc, char *argv[])
{
    doctest::Context ctx(argc, argv);
    QApplication app(argc, argv);
    int result = ctx.run();
    // QApplication destroyed on scope exit BEFORE global statics
    return result;
}
