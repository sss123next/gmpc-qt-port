#include "preferences-dialog.h"
#include "core/config.h"
#include "core/connection-target.h"
#include "core/mpd-commands.h"
#include "core/mpd-env.h"
#include "streams/stream-constants.h"
#include "tools/log.h"

#include <QSignalBlocker>
#include <QVBoxLayout>
#include <QScrollArea>
#include <QFormLayout>
#include <QLabel>
#include <QMessageBox>
#include <QFileInfo>
#include <QDirIterator>
#include <QStackedWidget>
#include <QFontComboBox>
#include <QColorDialog>
#include <QFileDialog>
#include <QDir>
#include <QApplication>
#include <QScreen>
#include <QToolButton>
#include <algorithm>

namespace {

/// Пункты списка владельцев адреса, идущие перед профилями.
enum OwnerRow {
    kManualOwnerRow = 0,      ///< адрес из ручных настроек
    kEnvironmentOwnerRow = 1, ///< адрес из `MPD_*`, поля только читаются
};

/// Строка комбо для профиля с индексом `i` — сдвиг один на весь файл: ручные
/// настройки и «окружение» занимают два первых пункта, и вписывать единичку в
/// каждое место было бы тем самым «адрес в четырёх местах».
int ownerComboRowFor(int profileIndex)
{
    return profileIndex + kEnvironmentOwnerRow + 1;
}

} // namespace

PreferencesDialog::PreferencesDialog(QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Preferences"));
    setupUi();
    loadFromConfig();

    // Restore saved geometry, or choose a reasonable default.
    auto &cfg = Config::instance();
    int w = cfg.preferencesWidth();
    int h = cfg.preferencesHeight();
    if (w > 0 && h > 0) {
        resize(w, h);
    } else {
        // Default: ~60 % of the primary screen, capped reasonably.
        QScreen *screen = QApplication::primaryScreen();
        if (screen) {
            QSize avail = screen->availableSize();
            w = qBound(640, avail.width() * 3 / 5, 1200);
            h = qBound(480, avail.height() * 3 / 5, 900);
        } else {
            w = 800;
            h = 600;
        }
        resize(w, h);
    }

    int x = cfg.preferencesX();
    int y = cfg.preferencesY();
    if (x >= 0 && y >= 0) {
        move(x, y);
    } else if (parent) {
        // Centre on parent window when no saved position.
        QRect parentGeo = parent->geometry();
        move(parentGeo.center() - QRect(0, 0, w, h).center());
    }
}

void PreferencesDialog::setupUi()
{
    auto *root = new QVBoxLayout(this);

    // Scroll area: все группы настроек в ней, чтобы окно не уходило за экран.
    auto *scrollArea = new QScrollArea(this);
    scrollArea->setWidgetResizable(true);
    auto *scrollContent = new QWidget;
    auto *innerLay = new QVBoxLayout(scrollContent);
    innerLay->setContentsMargins(0, 0, 0, 0);

    // ── Connection group ─────────────────────────────────────────────
    auto *connGroup = new QGroupBox(tr("Connection"), this);
    auto *connForm = new QFormLayout(connGroup);

    // ── Чей адрес правят поля ниже ───────────────────────────────────
    //
    // Один список владельцев и один набор полей. Прежняя группа «Connection
    // Profiles» была списком без полей: «Add» заводил запись с пустым именем и
    // localhost:6600, а поля адреса всегда принадлежали ручным настройкам — то
    // есть профиль нельзя было ни создать, ни починить, а пункт меню «сменить
    // профиль» менял только надпись.
    ownerCombo_ = new QComboBox(this);
    ownerCombo_->setObjectName(QStringLiteral("prefOwner"));
    connForm->addRow(tr("Address from:"), ownerCombo_);

    auto *ownerBtnRow = new QHBoxLayout();
    profileName_ = new QLineEdit(this);
    profileName_->setObjectName(QStringLiteral("prefProfileName"));
    profileName_->setPlaceholderText(tr("Profile name"));
    saveProfileBtn_ = new QPushButton(tr("Save as new profile"), this);
    saveProfileBtn_->setObjectName(QStringLiteral("prefProfileSave"));
    saveProfileBtn_->setToolTip(tr("Copies the address below into a new profile "
                                   "named as above and switches to it"));
    removeProfileBtn_ = new QPushButton(tr("Delete"), this);
    removeProfileBtn_->setObjectName(QStringLiteral("prefProfileDelete"));
    ownerBtnRow->addWidget(profileName_, 1);
    ownerBtnRow->addWidget(saveProfileBtn_);
    ownerBtnRow->addWidget(removeProfileBtn_);
    connForm->addRow(tr("Profile:"), ownerBtnRow);

    connectionMode_ = new QComboBox(this);
    // Имена — не для стиля, а для тестов: «первый QComboBox в окне» перестал
    // быть переключателем режима, как только выше появился список владельцев.
    connectionMode_->setObjectName(QStringLiteral("prefMode"));
    connectionMode_->addItem(tr("TCP (host:port)"));
    connectionMode_->addItem(tr("Unix socket"));
    connForm->addRow(tr("Mode:"), connectionMode_);

    // TCP sub-group (shown/hidden)
    tcpGroup_ = new QWidget(this);
    auto *tcpForm = new QFormLayout(tcpGroup_);
    tcpForm->setContentsMargins(0, 0, 0, 0);
    host_ = new QLineEdit(this);
    host_->setObjectName(QStringLiteral("prefHost"));
    port_ = new QSpinBox(this);
    port_->setObjectName(QStringLiteral("prefPort"));
    port_->setRange(1, 65535);
    port_->setValue(6600);
    tcpForm->addRow(tr("Host:"), host_);
    tcpForm->addRow(tr("Port:"), port_);

    // Socket path
    socketPath_ = new QLineEdit(this);
    socketPath_->setObjectName(QStringLiteral("prefSocket"));
    socketPath_->setPlaceholderText(tr("/path/to/mpd.sock"));

    password_ = new QLineEdit(this);
    password_->setObjectName(QStringLiteral("prefPassword"));
    password_->setEchoMode(QLineEdit::Password);

    autoConnect_ = new QCheckBox(tr("Connect automatically at startup"), this);
    autoConnect_->setObjectName(QStringLiteral("prefAutoConnect"));
    autoConnect_->setChecked(true);

    // Stack mode switcher: index 0 = TCP widget, index 1 = socket line
    auto *connStack = new QStackedWidget(this);
    connStack->addWidget(tcpGroup_);
    connStack->addWidget(socketPath_);
    connForm->addRow(tr("Address:"), connStack);

    connForm->addRow(tr("Password:"), password_);
    connForm->addRow(autoConnect_);

    connect(connectionMode_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            connStack, &QStackedWidget::setCurrentIndex);

    // Каждое поле адреса синхронизируется с текущим владельцем сразу, а не в
    // момент смены списка: Qt сообщает только новый индекс комбо, и прежнее
    // значение при переключении пришлось бы писать в чужой профиль. Синхронизация
    // на лету заодно переживает отмену окна — рабочая копия и есть правда окна.
    connect(host_, &QLineEdit::textChanged, this, [this] { commitOwnerFields(); });
    connect(port_, qOverload<int>(&QSpinBox::valueChanged), this,
            [this] { commitOwnerFields(); });
    connect(socketPath_, &QLineEdit::textChanged, this, [this] { commitOwnerFields(); });
    connect(password_, &QLineEdit::textChanged, this, [this] { commitOwnerFields(); });
    connect(autoConnect_, &QCheckBox::toggled, this, [this] { commitOwnerFields(); });
    connect(connectionMode_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this] { commitOwnerFields(); });

    // Смена владельца: поля переезжают на его значения. Предыдущий уже синхронен
    // каждым из сигналов выше, поэтому терять при переключении нечего.
    connect(ownerCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int) {
        loadOwnerFields();
        updateOwnerControls();
    });

    connect(profileName_, &QLineEdit::textEdited, this, [this] { commitOwnerFields(); });

    // Копия текущих полей в новый профиль — способ завести его, не выдумывая
    // адрес вручную и не теряя тот, что уже работает.
    connect(saveProfileBtn_, &QPushButton::clicked, this, [this] {
        commitOwnerFields();

        QString name = profileName_->text().trimmed();
        // Профили ключуются именем (`profiles/N/*`, активный — по имени), так что
        // оно обязано быть и не повторяться; иначе выбор профиля снова стал бы
        // лотереей «какой из двух localhost подключился».
        if (name.isEmpty() || profileNameTaken(name, -1)) {
            int n = profiles_.size() + 1;
            name = tr("Profile %1").arg(n);
            while (profileNameTaken(name, -1))
                name = tr("Profile %1").arg(++n);
        }

        ConnectionProfile p;
        p.name = name;
        const QString sock = socketPath_->text().trimmed();
        const bool socketMode = connectionMode_->currentIndex() == 1
                                || !sock.isEmpty();
        p.socketPath = socketMode ? sock : QString();
        p.host = socketMode ? QString() : host_->text().trimmed();
        p.port = port_->value();
        p.password = password_->text();
        p.autoConnect = autoConnect_->isChecked();
        profiles_.append(p);

        rebuildOwnerCombo(ownerComboRowFor(profiles_.size() - 1));
        // Сигнал комбо при пересборке заглушён, поэтому переезд на нового
        // владельца — руками: без него имя и «Delete» остались бы выключены
        // (они включены только для профиля), и свежий профиль нельзя было ни
        // переименовать, ни удалить, не перезаоткрыв окно.
        loadOwnerFields();
        updateOwnerControls();
    });

    connect(removeProfileBtn_, &QPushButton::clicked, this, [this] {
        const int row = ownerProfileIndex();
        if (row < 0)
            return;

        profiles_.removeAt(row);
        // Выбор уезжает на ручные настройки: `profiles/active` на Ok пишется по
        // этому выбору, поэтому удалённый профиль не оставит осиротевшей ссылки.
        rebuildOwnerCombo(kManualOwnerRow);
        // Иначе поля показали бы адрес удалённого профиля, пока владелец —
        // «Manual settings»: Ok переписал бы настройки тем, что на глазах.
        loadOwnerFields();
        updateOwnerControls();
    });

    updateOwnerControls();
    innerLay->addWidget(connGroup);

    // ── Playback group ───────────────────────────────────────────────
    auto *playGroup = new QGroupBox(tr("Playback"), this);
    auto *playForm = new QFormLayout(playGroup);
    stopOnExit_ = new QCheckBox(tr("Stop playback on exit"), this);
    playForm->addRow(stopOnExit_);
    innerLay->addWidget(playGroup);

    // ── Window group ─────────────────────────────────────────────────
    auto *winGroup = new QGroupBox(tr("Window"), this);
    auto *winForm = new QFormLayout(winGroup);
    startHidden_ = new QCheckBox(tr("Start hidden (to tray if enabled)"), this);
    winForm->addRow(startHidden_);
    startMinimized_ = new QCheckBox(tr("Start minimized to taskbar"), this);
    winForm->addRow(startMinimized_);

    languageCombo_ = new QComboBox(this);
    languageCombo_->addItem(tr("System default (auto)"), QString());
    languageCombo_->addItem(QStringLiteral("English"),       QStringLiteral("en"));
    languageCombo_->addItem(QStringLiteral("Русский"),        QStringLiteral("ru"));
    languageCombo_->addItem(QStringLiteral("中文 (简体)"),    QStringLiteral("zh_CN"));
    winForm->addRow(tr("Language:"), languageCombo_);

    innerLay->addWidget(winGroup);

    // ── Proxy group ─────────────────────────────────────────────────
    auto *proxyGroup = new QGroupBox(tr("Proxy"), this);
    auto *proxyForm = new QFormLayout(proxyGroup);

    proxyEnabled_ = new QCheckBox(tr("Enable HTTP proxy"), this);
    proxyForm->addRow(proxyEnabled_);

    proxyGroup_ = new QWidget(this);
    auto *proxySubForm = new QFormLayout(proxyGroup_);
    proxySubForm->setContentsMargins(0, 0, 0, 0);
    proxyHost_ = new QLineEdit(this);
    proxyHost_->setPlaceholderText(tr("proxy.example.com"));
    proxyPort_ = new QSpinBox(this);
    proxyPort_->setRange(1, 65535);
    proxyPort_->setValue(8080);
    proxySubForm->addRow(tr("Host:"), proxyHost_);
    proxySubForm->addRow(tr("Port:"), proxyPort_);
    proxyForm->addRow(proxyGroup_);

    // Toggle proxy detail visibility
    connect(proxyEnabled_, &QCheckBox::toggled, proxyGroup_, &QWidget::setVisible);
    proxyGroup_->setVisible(false);  // hidden until enabled

    innerLay->addWidget(proxyGroup);

    // ── Server group ────────────────────────────────────────────────
    auto *serverGroup = new QGroupBox(tr("Server"), this);
    auto *serverForm = new QFormLayout(serverGroup);

    musicDirectory_ = new QLineEdit(this);
    musicDirectory_->setPlaceholderText(tr("/path/to/music (optional)"));
    serverForm->addRow(tr("Music directory:"), musicDirectory_);

    reconnectDelay_ = new QSpinBox(this);
    reconnectDelay_->setRange(500, 30000);
    reconnectDelay_->setSuffix(tr(" ms"));
    reconnectDelay_->setSingleStep(500);
    serverForm->addRow(tr("Reconnect delay:"), reconnectDelay_);

    connectionTimeout_ = new QSpinBox(this);
    connectionTimeout_->setRange(1000, 60000);
    connectionTimeout_->setSuffix(tr(" ms"));
    connectionTimeout_->setSingleStep(1000);
    serverForm->addRow(tr("Connection timeout:"), connectionTimeout_);

    innerLay->addWidget(serverGroup);

    // ── Fading & Outputs (серверные настройки) ───────────────────────
    // Оригинал держал это страницей серверных настроек (`glade/preferences-server.ui`:
    // cb_fading + sb_fade_time, replay_gain_combo и дерево выходов с тумблерами).
    // Значения живут на MPD: правка уходит командой сразу, а не копится до «Ok».
    liveServerGroup_ = new QGroupBox(tr("Fading & Outputs (server)"), this);
    liveServerGroup_->setObjectName(QStringLiteral("liveServerGroup"));
    auto *liveForm = new QFormLayout(liveServerGroup_);

    fadeHint_ = new QLabel(this);
    fadeHint_->setObjectName(QStringLiteral("fadeHint"));
    liveForm->addRow(fadeHint_);

    crossfadeEnable_ = new QCheckBox(tr("Cross-fading"), this);
    crossfadeEnable_->setObjectName(QStringLiteral("crossfadeEnable"));
    liveForm->addRow(crossfadeEnable_);

    crossfadeSec_ = new QSpinBox(this);
    crossfadeEnable_->setToolTip(tr("Fade between tracks (server-side)"));
    crossfadeSec_->setObjectName(QStringLiteral("crossfadeSec"));
    crossfadeSec_->setRange(1, 60);
    crossfadeSec_->setSuffix(tr(" s"));
    liveForm->addRow(tr("Fade time:"), crossfadeSec_);

    replayGainCombo_ = new QComboBox(this);
    replayGainCombo_->setObjectName(QStringLiteral("replayGainCombo"));
    // Порядок обязан совпадать с enum mpd_replay_gain_mode: индекс — значение.
    replayGainCombo_->addItems({tr("Off"), tr("Track"), tr("Album"), tr("Auto")});
    liveForm->addRow(tr("Replay Gain:"), replayGainCombo_);

    outputList_ = new QListWidget(this);
    outputList_->setObjectName(QStringLiteral("outputList"));
    // Флажок строки — состояние выхода; правка уходит на сервер сразу.
    connect(outputList_, &QListWidget::itemChanged, this, [this](QListWidgetItem *item) {
        if (cmds_ == nullptr || item == nullptr)
            return;
        cmds_->setOutputEnabled(item->data(Qt::UserRole).toInt(),
                                item->checkState() == Qt::Checked);
    });
    liveForm->addRow(tr("Outputs:"), outputList_);

    connect(crossfadeEnable_, &QCheckBox::toggled, this, [this](bool on) {
        crossfadeSec_->setEnabled(on && cmds_ != nullptr);
        if (cmds_ == nullptr || !liveServerGroup_->isEnabled())
            return;
        // Выключение — это `crossfade 0`, а не «забыть про значение»: спин сохраняет
        // последнюю цифру, чтобы включить фейд обратно было чем.
        cmds_->setCrossfade(on ? crossfadeSec_->value() : 0);
    });
    connect(crossfadeSec_, qOverload<int>(&QSpinBox::valueChanged), this, [this](int seconds) {
        if (cmds_ == nullptr || !crossfadeEnable_->isChecked())
            return;   // правка выключенного спина фейд не включает
        cmds_->setCrossfade(seconds);
    });
    connect(replayGainCombo_, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (cmds_ == nullptr || !liveServerGroup_->isEnabled())
            return;
        cmds_->setReplayGainMode(index);
    });

    innerLay->addWidget(liveServerGroup_);
    // До bindServer() о сервере ничего не известно: группа выключена и говорит об этом.
    refreshServerSettings();

    // ── Tray group ───────────────────────────────────────────────────
    auto *trayGroup = new QGroupBox(tr("Tray Icon"), this);
    auto *trayForm = new QFormLayout(trayGroup);
    trayEnabled_ = new QCheckBox(tr("Enable system tray icon"), this);
    trayForm->addRow(trayEnabled_);
    closeToTray_ = new QCheckBox(tr("Close to tray instead of quitting"), this);
    trayForm->addRow(closeToTray_);
    trayNotify_ = new QCheckBox(tr("Notify on track change (system balloon)"), this);
    trayForm->addRow(trayNotify_);
    trayServerMenu_ = new QCheckBox(tr("Show the Server menu in the tray"), this);
    trayForm->addRow(trayServerMenu_);
    innerLay->addWidget(trayGroup);

    // ── Mini Player group ──────────────────────────────────────────
    auto *popupGroup = new QGroupBox(tr("Mini Player"), this);
    auto *popupForm = new QFormLayout(popupGroup);

    // Master enable/disable
    miniPlayerEnabled_ = new QCheckBox(tr("Enable Mini Player"), this);
    miniPlayerEnabled_->setChecked(true);
    popupForm->addRow(miniPlayerEnabled_);

    // Position mode
    miniPlayerPos_ = new QComboBox(this);
    miniPlayerPos_->addItem(tr("Center"),         0);
    miniPlayerPos_->addItem(tr("Top‑left"),       1);
    miniPlayerPos_->addItem(tr("Top‑right"),      2);
    miniPlayerPos_->addItem(tr("Bottom‑left"),    3);
    miniPlayerPos_->addItem(tr("Bottom‑right"),   4);
    miniPlayerPos_->addItem(tr("Custom (drag)"),  5);
    popupForm->addRow(tr("Position:"), miniPlayerPos_);

    // Screen
    miniPlayerScreen_ = new QComboBox(this);
    miniPlayerScreen_->addItem(tr("Primary"), -1);
    const auto screens = QApplication::screens();
    for (int i = 0; i < screens.size(); ++i)
        miniPlayerScreen_->addItem(
            tr("Screen %1").arg(i + 1), i);
    popupForm->addRow(tr("Screen:"), miniPlayerScreen_);

    // Margins
    auto *marginRow = new QHBoxLayout();
    miniPlayerMarginX_ = new QSpinBox(this);
    miniPlayerMarginX_->setRange(0, 400);
    miniPlayerMarginX_->setPrefix(tr("X: "));
    miniPlayerMarginX_->setSuffix(tr(" px"));
    marginRow->addWidget(miniPlayerMarginX_);
    miniPlayerMarginY_ = new QSpinBox(this);
    miniPlayerMarginY_->setRange(0, 400);
    miniPlayerMarginY_->setPrefix(tr("Y: "));
    miniPlayerMarginY_->setSuffix(tr(" px"));
    marginRow->addWidget(miniPlayerMarginY_);
    marginRow->addStretch();
    popupForm->addRow(tr("Margin:"), marginRow);

    // Timeout
    trayPopupTimeout_ = new QSpinBox(this);
    trayPopupTimeout_->setRange(2, 120);
    trayPopupTimeout_->setSuffix(tr(" sec"));
    trayPopupTimeout_->setValue(10);
    popupForm->addRow(tr("Timeout:"), trayPopupTimeout_);

    // Style preset
    trayPopupStyle_ = new QComboBox(this);
    trayPopupStyle_->addItem(tr("Dark"),  0);
    trayPopupStyle_->addItem(tr("Light"), 1);
    popupForm->addRow(tr("Style:"), trayPopupStyle_);

    // Content: cover + buttons
    trayPopupShowCover_ = new QCheckBox(tr("Show album cover"), this);
    popupForm->addRow(trayPopupShowCover_);
    trayPopupShowButtons_ = new QCheckBox(tr("Show transport buttons"), this);
    popupForm->addRow(trayPopupShowButtons_);

    miniPlayerDraggable_ = new QCheckBox(tr("Draggable (reposition with mouse)"), this);
    popupForm->addRow(QString(), miniPlayerDraggable_);

    miniPlayerHideOnClick_ = new QCheckBox(tr("Hide on click"), this);
    miniPlayerHideOnClick_->setChecked(true);
    popupForm->addRow(QString(), miniPlayerHideOnClick_);

    miniPlayerOpacity_ = new QSpinBox(this);
    miniPlayerOpacity_->setRange(10, 100);
    miniPlayerOpacity_->setSuffix(tr("%"));
    miniPlayerOpacity_->setValue(100);
    popupForm->addRow(tr("Opacity:"), miniPlayerOpacity_);

    innerLay->addWidget(popupGroup);

    // ── Playlist group ──────────────────────────────────────────────
    auto *playlistGroup = new QGroupBox(tr("Playlist"), this);
    auto *playlistForm = new QFormLayout(playlistGroup);

    headerMarkup_ = new QLineEdit(this);
    headerMarkup_->setPlaceholderText(tr("e.g. $artist — $album ($year)"));
    playlistForm->addRow(tr("Header markup:"), headerMarkup_);

    auto *hlRow = new QHBoxLayout();
    highlightColorBtn_ = new QPushButton(this);
    highlightColorBtn_->setFixedSize(32, 24);
    highlightColorBtn_->setToolTip(tr("Click to choose highlight colour"));
    connect(highlightColorBtn_, &QPushButton::clicked, this, [this] {
        QColor c = QColorDialog::getColor(
            QColor(highlightColorBtn_->property("color").toString()), this);
        if (c.isValid()) {
            highlightColorBtn_->setStyleSheet(
                QStringLiteral("background: %1").arg(c.name()));
            highlightColorBtn_->setProperty("color", c.name());
        }
    });
    auto *hlReset = new QToolButton(this);
    hlReset->setText(tr("×"));
    hlReset->setToolTip(tr("Reset to default"));
    connect(hlReset, &QToolButton::clicked, this, [this] {
        highlightColorBtn_->setStyleSheet(QString());
        highlightColorBtn_->setProperty("color", QVariant());
    });
    hlRow->addWidget(highlightColorBtn_);
    hlRow->addWidget(hlReset);
    hlRow->addStretch();
    playlistForm->addRow(tr("Highlight colour:"), hlRow);

    innerLay->addWidget(playlistGroup);

    // ── Performance group ──────────────────────────────────────────
    auto *perfGroup = new QGroupBox(tr("Performance"), this);
    auto *perfForm = new QFormLayout(perfGroup);
    lowMemoryMode_ = new QCheckBox(
        tr("Low Memory Mode: unload hidden tabs, defer queue/database loading"), this);
    perfForm->addRow(lowMemoryMode_);
    searchAsType_ = new QCheckBox(
        tr("Search as you type (live filter)"), this);
    perfForm->addRow(QString(), searchAsType_);
    innerLay->addWidget(perfGroup);

    // ── Debug group ──────────────────────────────────────────────────
    auto *debugGroup = new QGroupBox(tr("Debug"), this);
    auto *debugForm = new QFormLayout(debugGroup);
    logToTerminal_ = new QCheckBox(
        tr("Log network requests and database operations to terminal"), this);
    logToTerminal_->setToolTip(
        tr("When enabled, all HTTP requests, SQLite ops, and stream validation "
           "are printed to stderr/console. Useful for troubleshooting on Windows."));
    debugForm->addRow(logToTerminal_);

    logToFile_ = new QCheckBox(
        tr("Log to file instead of terminal"), this);
    logToFile_->setToolTip(
        tr("When enabled, all diagnostic output goes to the specified file "
           "rather than stderr. The file is opened in append mode."));
    debugForm->addRow(logToFile_);

    auto *logFileRow = new QHBoxLayout();
    logFilePath_ = new QLineEdit(this);
    logFilePath_->setPlaceholderText(tr("/path/to/debug.log"));
    logFileBrowse_ = new QPushButton(tr("Browse…"), this);
    logFileRow->addWidget(logFilePath_, 1);
    logFileRow->addWidget(logFileBrowse_);
    debugForm->addRow(tr("Log file path:"), logFileRow);

    connect(logFileBrowse_, &QPushButton::clicked, this, [this]() {
        QString path = QFileDialog::getSaveFileName(this,
            tr("Choose debug log file"),
            logFilePath_->text().isEmpty() ? QDir::homePath() : logFilePath_->text(),
            tr("Log files (*.log);;All files (*)"));
        if (!path.isEmpty())
            logFilePath_->setText(path);
    });

    connect(logToFile_, &QCheckBox::toggled, this, [this](bool on) {
        logFilePath_->setEnabled(on);
        logFileBrowse_->setEnabled(on);
    });
    logFilePath_->setEnabled(false);
    logFileBrowse_->setEnabled(false);

    innerLay->addWidget(debugGroup);

    // ── Streams group ──────────────────────────────────────────────────
    auto *streamGroup = new QGroupBox(tr("Streams"), this);
    auto *streamForm = new QFormLayout(streamGroup);

    streamValidateInterval_ = new QSpinBox(this);
    streamValidateInterval_->setRange(1, 720);
    streamValidateInterval_->setSuffix(tr(" hours"));
    streamValidateInterval_->setToolTip(tr("How old a cached station must be before the validator re-checks it"));
    streamForm->addRow(tr("Validate interval:"), streamValidateInterval_);

    streamCachePurgeDays_ = new QSpinBox(this);
    streamCachePurgeDays_->setRange(7, 365);
    streamCachePurgeDays_->setSuffix(tr(" days"));
    streamCachePurgeDays_->setToolTip(tr("Remove dead stations after this many days"));
    streamForm->addRow(tr("Purge dead after:"), streamCachePurgeDays_);

    auto *m3uRow = new QHBoxLayout();
    streamM3uPath_ = new QLineEdit(this);
    streamM3uPath_->setPlaceholderText(tr("Default: ~/.cache/gmpc-qt/streams/m3u"));
    streamM3uBrowse_ = new QPushButton(tr("Browse…"), this);
    m3uRow->addWidget(streamM3uPath_, 1);
    m3uRow->addWidget(streamM3uBrowse_);
    streamForm->addRow(tr("M3U path:"), m3uRow);

    connect(streamM3uBrowse_, &QPushButton::clicked, this, [this]() {
        QString dir = QFileDialog::getExistingDirectory(this,
            tr("Choose M3U clone directory"),
            streamM3uPath_->text().isEmpty()
                ? QDir::homePath()
                : streamM3uPath_->text());
        if (!dir.isEmpty())
            streamM3uPath_->setText(dir);
    });

    // ── M3U repositories ──────────────────────────────────────────────
    // Строки берутся из реестра, а не из текста этого окна: источник,
    // приписанный в kM3uSources, появится здесь сам и будет включён, пока
    // пользователь не скажет обратного. Выключить — не удалить: файлы остаются
    // на диске, перестают только клонироваться, сканироваться и проверяться.
    auto *sourcesBox = new QWidget(this);
    auto *sourcesLay = new QVBoxLayout(sourcesBox);
    sourcesLay->setContentsMargins(0, 0, 0, 0);
    sourcesLay->setSpacing(2);
    for (const M3uSource &src : kM3uSources) {
        auto *box = new QCheckBox(QString::fromLatin1(src.name), this);
        // В реестре у источника есть только имя и удалённый репозиторий — его и
        // показываем: «откуда это клонируется» полезнее выдуманного описания.
        box->setToolTip(QString::fromLatin1(src.gitUrl));
        sourcesLay->addWidget(box);
        streamM3uSources_.append(box);
    }
    streamForm->addRow(tr("M3U sources:"), sourcesBox);

    // ── Online catalogs ───────────────────────────────────────────────
    // Тот же порядок и та же политика, что у M3U-источников: строки диктует
    // реестр, а хранится множество выключенных — поэтому каталог, заведённый
    // в реестр позже, участвует сам, пока его не тронули.  Выключенный каталог
    // из поиска пропадает: ни запроса, ни предпроверки, ни строки на вкладке
    // Services он не стоит.
    auto *onlineBox = new QWidget(this);
    auto *onlineLay = new QVBoxLayout(onlineBox);
    onlineLay->setContentsMargins(0, 0, 0, 0);
    onlineLay->setSpacing(2);
    for (const OnlineService &svc : kOnlineServices) {
        auto *box = new QCheckBox(QString::fromUtf8(svc.label), this);
        // Имя подписи — для человека, а настройку ключует svc.name: он же
        // пишется в базу.  Описание — данные реестра, не строка интерфейса:
        // переводить его здесь некому, и lupdate его всё равно не увидит.
        // Декодируется UTF-8: в описаниях есть em dash, и fromLatin1 показал
        // бы в подсказке его байты тремя отдельными символами.
        box->setToolTip(QString::fromUtf8(svc.description));
        onlineLay->addWidget(box);
        streamOnlineSources_.append(box);
    }
    streamForm->addRow(tr("Online sources:"), onlineBox);

    innerLay->addWidget(streamGroup);

    // ── Metadata group ──────────────────────────────────────────────
    auto *metaGroup = new QGroupBox(tr("Metadata"), this);
    auto *metaForm = new QFormLayout(metaGroup);

    metadataFontCombo_ = new QFontComboBox(this);
    metaForm->addRow(tr("Font:"), metadataFontCombo_);

    auto *metaColorRow = new QHBoxLayout();
    metadataColorBtn_ = new QPushButton(this);
    metadataColorBtn_->setFixedSize(32, 24);
    metadataColorBtn_->setToolTip(tr("Click to choose colour"));
    connect(metadataColorBtn_, &QPushButton::clicked, this, [this] {
        QColor c = QColorDialog::getColor(
            QColor(metadataColorBtn_->property("color").toString()), this);
        if (c.isValid()) {
            metadataColorBtn_->setStyleSheet(
                QStringLiteral("background: %1").arg(c.name()));
            metadataColorBtn_->setProperty("color", c.name());
        }
    });
    auto *metaColorReset = new QToolButton(this);
    metaColorReset->setText(tr("×"));
    metaColorReset->setToolTip(tr("Reset to default"));
    connect(metaColorReset, &QToolButton::clicked, this, [this] {
        metadataColorBtn_->setStyleSheet(QString());
        metadataColorBtn_->setProperty("color", QVariant());
    });
    metaColorRow->addWidget(metadataColorBtn_);
    metaColorRow->addWidget(metaColorReset);
    metaColorRow->addStretch();
    metaForm->addRow(tr("Colour:"), metaColorRow);

    discogsTokenEdit_ = new QLineEdit(this);
    discogsTokenEdit_->setPlaceholderText(tr("Discogs Personal Access Token"));
    metaForm->addRow(tr("Discogs token:"), discogsTokenEdit_);

    // ── Metadata provider toggles ───────────────────────────────────
    metadataEnabled_ = new QCheckBox(tr("Enable metadata loading"));
    metadataEnabled_->setChecked(true);
    metaForm->addRow(metadataEnabled_);

    metadataLocal_ = new QCheckBox(tr("Local metadata (embedded tags, local cover files)"));
    metadataLocal_->setChecked(true);
    metaForm->addRow(QString(), metadataLocal_);

    metadataOnline_ = new QCheckBox(tr("Online metadata services (MusicBrainz, Last.FM, Deezer, lyrics)"));
    metadataOnline_->setChecked(true);
    metaForm->addRow(QString(), metadataOnline_);

    innerLay->addWidget(metaGroup);

    // ── Multimedia keys group ───────────────────────────────────────
    auto *mmGroup = new QGroupBox(tr("Multimedia Keys"), this);
    auto *mmForm = new QFormLayout(mmGroup);

    // Master switch for global hotkeys
    globalHotkeysEnabled_ = new QCheckBox(
        tr("Enable global media-key hotkeys"), this);
    globalHotkeysEnabled_->setChecked(true);
    mmForm->addRow(globalHotkeysEnabled_);

    // Build a static table of known XF86Audio keysyms
    static const struct { quint32 ks; const char *name; } knownKeys[] = {
        { 0x1008ff11, "XF86AudioPlay"       },
        { 0x1008ff12, "XF86AudioPlayPause"  },
        { 0x1008ff13, "XF86AudioStop"       },
        { 0x1008ff14, "XF86AudioPrev"       },
        { 0x1008ff15, "XF86AudioPause"      },
        { 0x1008ff16, "XF86AudioRewind"     },
        { 0x1008ff17, "XF86AudioNext"       },
        { 0x1008ff19, "XF86AudioForward"    },
    };

    for (const auto &k : knownKeys) {
        auto *lbl = new QLabel(QLatin1StringView(k.name), this);
        auto *combo = new QComboBox(this);
        // Populate actions
        using MKA = MediaKeyAction;
        combo->addItem(tr("None"),          static_cast<int>(MKA::None));
        combo->addItem(tr("Play"),          static_cast<int>(MKA::Play));
        combo->addItem(tr("Pause"),         static_cast<int>(MKA::Pause));
        combo->addItem(tr("Play/Pause"),    static_cast<int>(MKA::PlayPause));
        combo->addItem(tr("Stop"),          static_cast<int>(MKA::Stop));
        combo->addItem(tr("Next"),          static_cast<int>(MKA::Next));
        combo->addItem(tr("Previous"),      static_cast<int>(MKA::Previous));
        combo->addItem(tr("Rewind"),        static_cast<int>(MKA::Rewind));
        combo->addItem(tr("Forward"),       static_cast<int>(MKA::Forward));

        mmForm->addRow(lbl, combo);

        KeyBindingRow r;
        r.keysymLabel = lbl;
        r.actionCombo = combo;
        r.binding.keysym = k.ks;
        r.binding.action = MKA::None;
        keyBindingsRows_.append(r);
    }

    innerLay->addWidget(mmGroup);

    // ── Scroll content done — attach to scroll area ─────────────────
    scrollContent->setLayout(innerLay);
    scrollArea->setWidget(scrollContent);
    root->addWidget(scrollArea);

    // ── Buttons ──────────────────────────────────────────────────────
    buttons_ = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
    connect(buttons_, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons_, &QDialogButtonBox::rejected, this, &QDialog::reject);
    root->addWidget(buttons_);
}

void PreferencesDialog::bindServer(MpdCommands *cmds)
{
    // Disconnect previous signal connections
    if (cmds_) {
        disconnect(cmds_, nullptr, this, nullptr);
    }
    cmds_ = cmds;

    if (cmds_) {
        connect(cmds_, &MpdCommands::outputsReady,
                this, &PreferencesDialog::onOutputsReady);
        connect(cmds_, &MpdCommands::replayGainModeReady,
                this, &PreferencesDialog::onReplayGainReady);
    }
    refreshServerSettings();
}

void PreferencesDialog::refreshServerSettings()
{
    // Один запрос вместо двух: crossfade < 0 означает «сервер молчит» (нет соединения
    // или отказ статуса), и тогда остальные поля тоже читать не у кого.
    const int fade = cmds_ == nullptr ? -1 : cmds_->crossfadeSeconds();

    if (fade < 0) {
        liveServerGroup_->setEnabled(false);
        crossfadeSec_->setEnabled(false);
        outputList_->clear();
        replayGainCombo_->setCurrentIndex(0);
        fadeHint_->setText(tr("Not connected"));
        return;
    }

    liveServerGroup_->setEnabled(true);
    fadeHint_->clear();

    {
        // Заливка — не правка пользователя: без блокировки каждое перечитывание
        // слало бы серверу ту же самую команду.
        const QSignalBlocker blockEnable(crossfadeEnable_);
        const QSignalBlocker blockSec(crossfadeSec_);
        crossfadeEnable_->setChecked(fade > 0);
        if (fade > 0)
            crossfadeSec_->setValue(qBound(1, fade, 60));
    }
    // Спин активен только при включённом фейде: правка выключенного спина ничего не шлёт.
    crossfadeSec_->setEnabled(fade > 0);

    // Запрашиваем replay gain mode и outputs асинхронно.
    cmds_->requestReplayGainMode();
    cmds_->requestOutputs();
}

void PreferencesDialog::onReplayGainReady(int gain)
{
    const QSignalBlocker block(replayGainCombo_);
    replayGainCombo_->setCurrentIndex(gain < 0 ? 0 : qBound(0, gain, 3));
}

void PreferencesDialog::onOutputsReady()
{
    const QVector<MpdOutput> outputs = cmds_ ? cmds_->cachedOutputs() : QVector<MpdOutput>();
    const QSignalBlocker blockList(outputList_);
    outputList_->clear();
    for (const MpdOutput &o : outputs) {
        auto *item = new QListWidgetItem(o.displayName(), outputList_);
        item->setData(Qt::UserRole, o.id);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(o.enabled ? Qt::Checked : Qt::Unchecked);
    }
}

int PreferencesDialog::ownerProfileIndex() const
{
    // Профили идут после двух служебных пунктов, поэтому их список начинается
    // с `kEnvironmentOwnerRow + 1`; всё, что левее, профилю не принадлежит.
    const int row = ownerCombo_->currentIndex() - (kEnvironmentOwnerRow + 1);
    return (row >= 0 && row < profiles_.size()) ? row : -1;
}

bool PreferencesDialog::environmentOwnerSelected() const
{
    return ownerCombo_->currentIndex() == kEnvironmentOwnerRow;
}

bool PreferencesDialog::profileNameTaken(const QString &name, int exceptIndex) const
{
    // Имя владельца зарезервировано: в `profiles/active` такое значение значит
    // «адрес из MPD_*», и профиль с тем же именем дал бы одной записи INI два
    // разных правила. Случайное совпадение исключает `$` в начале.
    if (name == ConnectionTarget::environmentOwnerName())
        return true;

    for (int i = 0; i < profiles_.size(); ++i)
        if (i != exceptIndex && profiles_[i].name == name)
            return true;

    return false;
}

void PreferencesDialog::rebuildOwnerCombo(int select)
{
    const int keep = select >= 0 ? select : ownerCombo_->currentIndex();

    const QSignalBlocker blocker(ownerCombo_);
    ownerCombo_->clear();
    ownerCombo_->addItem(tr("Manual settings"));
    // «Окружение» в списке всегда, даже когда MPD_* молчат: выбор обязан
    // переживать перезапуск. Пропади пункт вместе с переменными — комбо уехало
    // бы на ручные настройки, и ближайший Ok записал бы другой адрес.
    ownerCombo_->addItem(tr("Environment"));
    for (const auto &p : profiles_)
        ownerCombo_->addItem(p.name.isEmpty() ? tr("(unnamed)") : p.name);

    ownerCombo_->setCurrentIndex(qBound(0, keep, ownerCombo_->count() - 1));
}

void PreferencesDialog::commitOwnerFields()
{
    if (loadingOwner_)
        return;   // значения в поля кладём мы сами — обратный ход не нужен

    if (environmentOwnerSelected()) {
        // Адрес принадлежит `MPD_*`, поля для него не редактируемы — но галочка
        // «Connect automatically» наша: переменные окружения про запуск приложения
        // ничего не говорят, и её сброс вместе с неактивными полями был бы порчей
        // настройки, которую никто не трогал.
        manualAutoConnect_ = autoConnect_->isChecked();
        return;
    }

    const bool socketMode = connectionMode_->currentIndex() == 1;
    // То же правило, что при сохранении: непустой путь сокета перекрывает
    // host:port, поэтому в режиме TCP он пишется пустым — иначе профиль,
    // записанный в tcp-режиме, подключался бы к сокету из скрытого поля.
    const QString host = socketMode ? QString() : host_->text();
    const int port = socketMode ? 0 : port_->value();
    const QString sock = socketMode ? socketPath_->text() : QString();

    const int row = ownerProfileIndex();
    if (row < 0) {
        manualHost_ = host;
        manualPort_ = port;
        manualSocketPath_ = sock;
        manualPassword_ = password_->text();
        manualAutoConnect_ = autoConnect_->isChecked();
        return;
    }

    ConnectionProfile &p = profiles_[row];
    p.host = host;
    p.port = port;
    p.socketPath = sock;
    p.password = password_->text();
    p.autoConnect = autoConnect_->isChecked();

    const QString name = profileName_->text().trimmed();
    // Пустое поле — ещё не новое имя: безымянный профиль нельзя выбрать ни
    // здесь, ни в меню, а молча лишить его имени значило бы отключить его.
    if (!name.isEmpty() && !profileNameTaken(name, row))
        p.name = name;
}

void PreferencesDialog::loadOwnerFields()
{
    loadingOwner_ = true;

    const int row = ownerProfileIndex();
    QString host, sock, pass;
    int port = 6600;
    bool autoOn = true;

    if (environmentOwnerSelected()) {
        // Поля показывают то, что обещают `MPD_*` — показывают, не присваивая:
        // значение остаётся в окружении, а право его менять у этого окна его нет.
        const MpdEnvSettings env = mpdEnvFromEnvironment();
        sock = env.hostFromSocket ? env.host : QString();
        host = env.hostFromSocket ? QString() : env.host;
        port = env.port;
        pass = env.password;
        // Флаг автоподключения не окружения: он общий, и показывать надо то,
        // что стоит в настройках, а не то, что пользователь мог здесь же и снять.
        autoOn = manualAutoConnect_;
    } else if (row >= 0) {
        const ConnectionProfile &p = profiles_[row];
        host = p.host;
        port = p.port;
        sock = p.socketPath;
        pass = p.password;
        autoOn = p.autoConnect;
    } else {
        host = manualHost_;
        port = manualPort_;
        sock = manualSocketPath_;
        pass = manualPassword_;
        autoOn = manualAutoConnect_;
    }

    const bool socketMode = !sock.isEmpty();
    connectionMode_->setCurrentIndex(socketMode ? 1 : 0);
    host_->setText(host);
    port_->setValue(port > 0 ? port : 6600);
    socketPath_->setText(sock);
    password_->setText(pass);
    autoConnect_->setChecked(autoOn);

    profileName_->setText(row >= 0 ? profiles_[row].name : QString());

    loadingOwner_ = false;
}

void PreferencesDialog::updateOwnerControls()
{
    const bool profile = ownerProfileIndex() >= 0;
    profileName_->setEnabled(profile);
    removeProfileBtn_->setEnabled(profile);
    profileName_->setToolTip(profile
        ? tr("Renaming keeps this profile selected — the active link follows the name")
        : tr("Type a name, then “Save as new profile” to keep the address above as a profile"));

    // Хозяин адреса — окружение: поля адреса не редактируемы. Правка, которую Ok
    // всё равно выбросит, была бы обещанием, а галочка автоподключения остаётся
    // живой — она не про адрес.
    const bool env = environmentOwnerSelected();
    connectionMode_->setEnabled(!env);
    host_->setEnabled(!env);
    port_->setEnabled(!env);
    socketPath_->setEnabled(!env);
    password_->setEnabled(!env);
    // Подсказка — на включённом виджете: Qt не показывает всплывающие подсказки
    // у выключенных, поэтому вешать её на само поле бессмысленно.
    ownerCombo_->setToolTip(env
        ? tr("MPD_HOST / MPD_PORT / MPD_PASSWORD own this address — right now %1. "
             "Pick “Manual settings” or a profile above to edit the fields.")
               .arg(ConnectionTarget::describeEnvironment())
        : QString());
}

void PreferencesDialog::loadFromConfig()
{
    auto &cfg = Config::instance();

    // Ручные настройки — в рабочую копию, а не прямо в поля: поля покажут того
    // владельца, который выбран, и без копии правка профиля съела бы их.
    manualHost_ = cfg.host();
    manualPort_ = cfg.port();
    manualSocketPath_ = cfg.socketPath();
    manualPassword_ = cfg.password();
    manualAutoConnect_ = cfg.autoConnect();

    profiles_ = cfg.profiles();
    // Хозяин адреса читается через ConnectionTarget: там живёт и осиротевшая
    // ссылка (профиль удалили или переименовали в INI руками — не выбор), и
    // владелец «окружение» по умолчанию. Окно обязано показать того же хозяина,
    // чей адрес подключён сейчас, иначе первый же Ok переписал бы настройки на
    // другой адрес.
    const QString active = ConnectionTarget().activeProfile();
    int select = kManualOwnerRow;
    if (active == ConnectionTarget::environmentOwnerName()) {
        select = kEnvironmentOwnerRow;
    } else {
        for (int i = 0; i < profiles_.size(); ++i) {
            if (profiles_[i].name == active && !active.isEmpty()) {
                select = ownerComboRowFor(i);
                break;
            }
        }
    }
    rebuildOwnerCombo(select);
    loadOwnerFields();
    updateOwnerControls();
    stopOnExit_->setChecked(cfg.stopOnExit());
    startHidden_->setChecked(cfg.startHidden());
    startMinimized_->setChecked(cfg.startMinimized());
    {
        const QString lang = cfg.language();
        int idx = languageCombo_->findData(lang);
        if (idx >= 0)
            languageCombo_->setCurrentIndex(idx);
    }

    // Proxy
    proxyEnabled_->setChecked(cfg.proxyEnabled());
    proxyHost_->setText(cfg.proxyHost());
    proxyPort_->setValue(cfg.proxyPort());
    proxyGroup_->setVisible(cfg.proxyEnabled());

    // Server
    musicDirectory_->setText(cfg.musicDirectory());
    reconnectDelay_->setValue(cfg.reconnectDelay());
    connectionTimeout_->setValue(cfg.connectionTimeout() > 0
                                 ? cfg.connectionTimeout() : 5000);

    trayEnabled_->setChecked(cfg.trayEnabled());
    closeToTray_->setChecked(cfg.closeToTray());
    trayNotify_->setChecked(cfg.trayNotify());
    trayServerMenu_->setChecked(cfg.trayServerMenu());

    // Mini Player
    miniPlayerEnabled_->setChecked(cfg.miniPlayerEnabled());
    {
        const QSignalBlocker blockPos(miniPlayerPos_);
        miniPlayerPos_->setCurrentIndex(
            miniPlayerPos_->findData(cfg.miniPlayerPositionMode()));
    }
    {
        const QSignalBlocker blockScr(miniPlayerScreen_);
        miniPlayerScreen_->setCurrentIndex(
            miniPlayerScreen_->findData(cfg.miniPlayerScreen()));
    }
    miniPlayerMarginX_->setValue(cfg.miniPlayerMarginX());
    miniPlayerMarginY_->setValue(cfg.miniPlayerMarginY());
    trayPopupTimeout_->setValue(cfg.trayPopupTimeout());
    {
        const QSignalBlocker blockStyle(trayPopupStyle_);
        trayPopupStyle_->setCurrentIndex(
            trayPopupStyle_->findData(cfg.trayPopupStyle()));
    }
    trayPopupShowCover_->setChecked(cfg.trayPopupShowCover());
    trayPopupShowButtons_->setChecked(cfg.trayPopupShowButtons());
    miniPlayerDraggable_->setChecked(cfg.miniPlayerDraggable());
    miniPlayerHideOnClick_->setChecked(cfg.miniPlayerHideOnClick());
    miniPlayerOpacity_->setValue(cfg.miniPlayerOpacity());

    // Playlist
    headerMarkup_->setText(cfg.playlistHeaderMarkup());
    const QString hlColor = cfg.playlistHighlightColor();
    if (!hlColor.isEmpty()) {
        highlightColorBtn_->setStyleSheet(
            QStringLiteral("background: %1").arg(hlColor));
        highlightColorBtn_->setProperty("color", QColor(hlColor));
    }
    searchAsType_->setChecked(cfg.searchAsType());

    // Performance
    lowMemoryMode_->setChecked(cfg.lowMemoryMode());

    // Debug
    logToTerminal_->setChecked(cfg.logToTerminal());
    logToFile_->setChecked(cfg.logToFile());
    logFilePath_->setText(cfg.logFilePath());
    logFilePath_->setEnabled(cfg.logToFile());
    logFileBrowse_->setEnabled(cfg.logToFile());

    // Streams
    streamValidateInterval_->setValue(cfg.streamValidateIntervalHours());
    streamCachePurgeDays_->setValue(cfg.streamCachePurgeDays());
    streamM3uPath_->setText(cfg.streamM3uPath());
    // Чекбоксы источников заведены в порядке реестра, индексы общие.
    {
        const QStringList m3uOff = cfg.streamM3uDisabledSources();
        for (int i = 0; i < static_cast<int>(kM3uSources.size())
                          && i < streamM3uSources_.size(); ++i)
            if (auto *box = streamM3uSources_[i])
                box->setChecked(!m3uOff.contains(QLatin1String(kM3uSources[i].name)));
    }
    // Фолбэк — выключенные по умолчанию — знает реестр; Config отличает
    // «ключ не записан» от «записано пустое множество».
    {
        const QStringList off = cfg.streamServicesDisabled(kOnlineServicesOffByDefault());
        for (int i = 0; i < static_cast<int>(kOnlineServices.size())
                          && i < streamOnlineSources_.size(); ++i)
            if (auto *box = streamOnlineSources_[i])
                box->setChecked(!off.contains(QLatin1String(kOnlineServices[i].name)));
    }

    // Metadata
    const QString mFont = cfg.metadataFont();
    if (!mFont.isEmpty())
        metadataFontCombo_->setCurrentFont(QFont(mFont));
    const QString mColor = cfg.metadataColor();
    if (!mColor.isEmpty()) {
        metadataColorBtn_->setStyleSheet(
            QStringLiteral("background: %1").arg(mColor));
        metadataColorBtn_->setProperty("color", QColor(mColor));
    }

    // Metadata — additional
    discogsTokenEdit_->setText(cfg.discogsToken());
    metadataEnabled_->setChecked(cfg.metadataEnabled());
    metadataLocal_->setChecked(cfg.metadataLocal());
    metadataOnline_->setChecked(cfg.metadataOnline());

    // Профили загружены выше, вместе с выбором владельца адреса.

    // Multimedia keys — global hotkeys toggle
    globalHotkeysEnabled_->setChecked(cfg.globalHotkeysEnabled());

    // Multimedia keys — load saved bindings
    keyBindings_ = cfg.mediaKeyBindings();
    for (auto &row : keyBindingsRows_) {
        // Find saved binding for this keysym
        auto it = std::find_if(keyBindings_.begin(), keyBindings_.end(),
            [ks = row.binding.keysym](const MediaKeyBinding &b) {
                return b.keysym == ks;
            });
        int actionVal = 0; // None
        if (it != keyBindings_.end())
            actionVal = static_cast<int>(it->action);
        int idx = row.actionCombo->findData(actionVal);
        if (idx >= 0)
            row.actionCombo->setCurrentIndex(idx);
        else
            row.actionCombo->setCurrentIndex(0);  // fallback to None
    }
}

QString PreferencesDialog::pathFormatProblem(const QString &label,
                                             const QString &value)
{
    if (value.trimmed().isEmpty())
        return QString();                       // поле просто не заполнено
    if (value != value.trimmed())
        return tr("%1 “%2” has leading or trailing spaces — that is not the path.")
            .arg(label, value);
    if (value.startsWith(QLatin1Char('~')))
        return tr("%1 does not expand “~”; “%2” has to be written out in full.")
            .arg(label, value);
    if (!QDir::isAbsolutePath(value))
        return tr("%1 “%2” is not an absolute path.").arg(label, value);
    return QString();
}

QString PreferencesDialog::musicDirProblem() const
{
    const QString raw = musicDirectory_->text();
    const QString path = raw.trimmed();
    if (path.isEmpty())
        return QString();       // опция не включена — это не ошибка

    // Сначала форма: «директории нет» — ложный диагноз для пути, у которого
    // висячий пробел или нераскрытая тильда.
    if (const QString format = pathFormatProblem(tr("Music directory"), raw);
        !format.isEmpty())
        return format;

    const QFileInfo info(path);
    if (!info.exists())
        return tr("Music directory “%1” does not exist.").arg(path);
    if (!info.isDir())
        return tr("Music directory “%1” is a file, not a directory.").arg(path);
    if (!info.isReadable())
        return tr("Music directory “%1” cannot be read — check its permissions.")
                   .arg(path);

    // Хватит и первого ребёнка: перечислять полмиллиона записей ради вопроса
    // «пусто ли» — расточительство.
    QDirIterator entries(path, QDir::AllEntries | QDir::Hidden | QDir::System
                              | QDir::NoDotAndDotDot);
    if (!entries.hasNext())
        return tr("Music directory “%1” is empty.").arg(path);
    return QString();
}

QStringList PreferencesDialog::problems() const
{
    QStringList why;

    if (const QString dir = musicDirProblem(); !dir.isEmpty())
        why << dir;

    // Адрес.  Пустое поле — ещё не пустота: mpd-env.h берёт сохранённое
    // значение, затем MPD_HOST/MPD_PORT/MPD_PASSWORD и лишь потом localhost:6600,
    // так что окружение соединяет и без всяких настроек. Претензия тогда одна:
    // ни в окне, ни в окружении ничего нет — мы сохраняем адрес, которого нет.
    const MpdEnvSettings env = mpdEnvFromEnvironment();
    const bool fromEnv = !env.host.isEmpty() || env.port > 0
                      || !env.password.isEmpty();

    // Под владельцем «окружение» адресные поля не редактируемы и на Ok не
    // сохраняются вовсе: придираться к значениям, которые это окно ни во что не
    // пишет, — шум, а не претензия.
    const bool addressIsOurs = !environmentOwnerSelected();

    if (addressIsOurs && connectionMode_->currentIndex() == 1)
    {
        const QString path = socketPath_->text();
        if (path.trimmed().isEmpty())
        {
            // Режим обещает сокет, а открывать нечего: connect() уйдёт на
            // TCP-дефолт, то есть сделает ровно наоборот тому, что выбрано.
            if (!fromEnv)
                why << tr("No socket path given — the mode promises a Unix socket, "
                          "but the connection would go to TCP localhost instead.");
        }
        else if (const QString bad = pathFormatProblem(tr("Socket path"), path);
                 !bad.isEmpty())
            why << bad;
    }
    else if (addressIsOurs)
    {
        const QString h = host_->text();
        const int colon = h.indexOf(QLatin1Char(':'));
        // Хост с портом вместо адреса — классика вставки из браузера. Квадратные
        // скобки и вторая двоеточная пара оставляют в покое IPv6.
        const bool portInHost = colon > 0
            && colon == h.lastIndexOf(QLatin1Char(':'))
            && !h.startsWith(QLatin1Char('['))
            && !h.mid(colon + 1).isEmpty()
            && std::all_of(h.cbegin() + colon + 1, h.cend(),
                           [](QChar c) { return c.isDigit(); });

        if (h.trimmed().isEmpty())
        {
            if (!fromEnv)
                why << tr("No host given — neither the settings nor MPD_HOST name "
                          "a server, so MPD would be looked for at localhost:6600.");
        }
        else if (h != h.trimmed())
            why << tr("Host “%1” has leading or trailing spaces.").arg(h);
        else if (h.contains(QLatin1String("://")))
            why << tr("Host “%1” looks like a URL; MPD wants a bare host name.")
                       .arg(h);
        else if (portInHost)
            why << tr("Host “%1” carries the port — %2 belongs in the Port field.")
                       .arg(h, h.mid(colon + 1));
    }

    if (proxyEnabled_->isChecked() && proxyHost_->text().trimmed().isEmpty())
        why << tr("The proxy is switched on but has no host.");

    if (const QString m3u = streamM3uPath_->text(); !m3u.trimmed().isEmpty())
    {
        // Каталога пока может не быть — он создаётся на первой выгрузке, так что
        // проверяется только форма пути.
        if (const QString bad = pathFormatProblem(tr("M3U directory"), m3u);
            !bad.isEmpty())
            why << bad;
    }

    // Скрытое окно поднимает только иконка в трее; без неё приложение остаётся
    // невидимым, и достать его можно разве что убив процесс.
    if (startHidden_->isChecked() && !trayEnabled_->isChecked())
        why << tr("The window starts hidden and the tray is off — nothing can bring it back.");

    return why;
}

void PreferencesDialog::accept()
{
    // Ok сохраняет и безумные значения — пользователь мог знать лучше проверки;
    // Cancel оставляет в окне, чтобы исправить.  По умолчанию выбран Cancel:
    // Enter не должен записывать то, о чём только что предупредили.
    if (const QStringList why = problems(); !why.isEmpty())
    {
        QStringList lines;
        for (const QString &problem : why)
            lines << QStringLiteral("• ") + problem;

        QMessageBox box(QMessageBox::Warning, tr("Check the settings"),
                        tr("These settings look wrong:"),
                        QMessageBox::Ok | QMessageBox::Cancel, this);
        box.setInformativeText(lines.join(QLatin1Char('\n')));
        box.setDefaultButton(QMessageBox::Cancel);
        if (box.exec() != QMessageBox::Ok)
            return;
    }

    auto &cfg = Config::instance();

    // Профили — до адреса: `profiles/active` пишется по выбранному владельцу, а
    // имя к тому моменту уже должно быть настояшим (пустое поле — не имя).
    commitOwnerFields();
    for (auto &p : profiles_) {
        if (!p.name.isEmpty())
            continue;

        int n = profiles_.size() + 1;
        p.name = tr("Profile %1").arg(n);
        while (profileNameTaken(p.name, -1))
            p.name = tr("Profile %1").arg(++n);
    }
    cfg.setProfiles(profiles_);
    // Ссылка на профиль всегда берётся из реального списка, а не сохраняется
    // прежней строкой: раньше удаление или переименование оставляли
    // `profiles/active` указывающим в никуда, и автоподключение молчало.
    const int owner = ownerProfileIndex();
    QString chosen;
    if (environmentOwnerSelected())
        chosen = ConnectionTarget::environmentOwnerName();
    else if (owner >= 0)
        chosen = profiles_[owner].name;
    cfg.setActiveProfile(chosen);

    // Ручные настройки — из рабочей копии, а не из полей: поля сейчас могут
    // показывать адрес выбранного профиля, и сохранить его ещё раз в host/port
    // значило бы испортить то, что пользователь не трогал.
    cfg.setSocketPath(manualSocketPath_);
    cfg.setHost(manualHost_);
    cfg.setPort(manualPort_);
    cfg.setPassword(manualPassword_);
    cfg.setAutoConnect(manualAutoConnect_);
    cfg.setStopOnExit(stopOnExit_->isChecked());
    cfg.setStartHidden(startHidden_->isChecked());
    cfg.setStartMinimized(startMinimized_->isChecked());
    cfg.setLanguage(languageCombo_->currentData().toString());

    // Proxy
    cfg.setProxyEnabled(proxyEnabled_->isChecked());
    cfg.setProxyHost(proxyHost_->text());
    cfg.setProxyPort(proxyPort_->value());

    // Server
    cfg.setMusicDirectory(musicDirectory_->text());
    cfg.setReconnectDelay(reconnectDelay_->value());
    cfg.setConnectionTimeout(connectionTimeout_->value());

    cfg.setTrayEnabled(trayEnabled_->isChecked());
    cfg.setCloseToTray(closeToTray_->isChecked());
    cfg.setTrayNotify(trayNotify_->isChecked());
    cfg.setTrayServerMenu(trayServerMenu_->isChecked());

    // Mini Player
    cfg.setMiniPlayerEnabled(miniPlayerEnabled_->isChecked());
    cfg.setMiniPlayerPositionMode(miniPlayerPos_->currentData().toInt());
    cfg.setMiniPlayerScreen(miniPlayerScreen_->currentData().toInt());
    cfg.setMiniPlayerMarginX(miniPlayerMarginX_->value());
    cfg.setMiniPlayerMarginY(miniPlayerMarginY_->value());
    cfg.setTrayPopupTimeout(trayPopupTimeout_->value());
    cfg.setTrayPopupStyle(trayPopupStyle_->currentData().toInt());
    cfg.setTrayPopupShowCover(trayPopupShowCover_->isChecked());
    cfg.setTrayPopupShowButtons(trayPopupShowButtons_->isChecked());
    cfg.setMiniPlayerDraggable(miniPlayerDraggable_->isChecked());
    cfg.setMiniPlayerHideOnClick(miniPlayerHideOnClick_->isChecked());
    cfg.setMiniPlayerOpacity(miniPlayerOpacity_->value());

    // Playlist
    cfg.setPlaylistHeaderMarkup(headerMarkup_->text());
    {
        QVariant v = highlightColorBtn_->property("color");
        cfg.setPlaylistHighlightColor(v.isValid() ? v.toString() : QString());
    }
    cfg.setSearchAsType(searchAsType_->isChecked());

    // Performance
    cfg.setLowMemoryMode(lowMemoryMode_->isChecked());

    // Debug — also apply immediately
    cfg.setLogToTerminal(logToTerminal_->isChecked());
    setLogToStderr(logToTerminal_->isChecked());
    cfg.setLogToFile(logToFile_->isChecked());
    cfg.setLogFilePath(logFilePath_->text());
    if (logToFile_->isChecked() && !logFilePath_->text().isEmpty())
        setLogFile(logFilePath_->text());
    else
        setLogFile(QString());

    // Streams
    cfg.setStreamValidateIntervalHours(streamValidateInterval_->value());
    cfg.setStreamCachePurgeDays(streamCachePurgeDays_->value());
    cfg.setStreamM3uPath(streamM3uPath_->text());
    {
        // Пишется множество выключенных: новый источник реестра по умолчанию
        // участвует, и старый файл настроек не может его выключить молчанием.
        QStringList m3uOff;
        for (int i = 0; i < static_cast<int>(kM3uSources.size())
                          && i < streamM3uSources_.size(); ++i)
            if (auto *box = streamM3uSources_[i]; box && !box->isChecked())
                m3uOff << QString::fromLatin1(kM3uSources[i].name);
        cfg.setStreamM3uDisabledSources(m3uOff);
    }
    {
        QStringList off;
        for (int i = 0; i < static_cast<int>(kOnlineServices.size())
                          && i < streamOnlineSources_.size(); ++i)
            if (auto *box = streamOnlineSources_[i]; box && !box->isChecked())
                off << QString::fromLatin1(kOnlineServices[i].name);
        cfg.setStreamServicesDisabled(off);
    }

    // Metadata
    {
        QVariant v = metadataColorBtn_->property("color");
        cfg.setMetadataColor(v.isValid() ? v.toString() : QString());
        cfg.setMetadataFont(metadataFontCombo_->currentFont().family());
        cfg.setDiscogsToken(discogsTokenEdit_->text());
        cfg.setMetadataEnabled(metadataEnabled_->isChecked());
        cfg.setMetadataLocal(metadataLocal_->isChecked());
        cfg.setMetadataOnline(metadataOnline_->isChecked());
    }

    // Multimedia keys — collect from combo boxes.
    // Save bindings FIRST, then the master toggle — setMediaKeyBindings used to
    // nuke the whole mediakeys/ group (fixed), but the order is now defensive.
    {
        QList<MediaKeyBinding> bindings;
        for (const auto &row : keyBindingsRows_) {
            MediaKeyBinding b;
            b.keysym = row.binding.keysym;
            b.action = static_cast<MediaKeyAction>(
                row.actionCombo->currentData().toInt());
            bindings.append(b);
        }
        cfg.setMediaKeyBindings(bindings);
    }
    cfg.setGlobalHotkeysEnabled(globalHotkeysEnabled_->isChecked());

    // Save dialog geometry
    cfg.setPreferencesSize(width(), height());
    cfg.setPreferencesPos(x(), y());

    cfg.sync();

    QDialog::accept();
}

void PreferencesDialog::reject()
{
    // Save geometry even on cancel — user may have resized/moved the window.
    auto &cfg = Config::instance();
    cfg.setPreferencesSize(width(), height());
    cfg.setPreferencesPos(x(), y());
    cfg.sync();

    QDialog::reject();
}
