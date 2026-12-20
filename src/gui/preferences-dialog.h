#pragma once

/**
 * @file preferences-dialog.h
 * @brief Application preferences dialog.
 *
 * Provides a QDialog with settings groups for Connection (host, port,
 * socket, password, auto-connect), Playback (stop-on-exit), and
 * Window (start-hidden).  Reads/writes via Config singleton.
 */

#include <QDialog>
#include <QLineEdit>
#include <QSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QListWidget>
#include <QPushButton>
#include <QDialogButtonBox>
#include <QGroupBox>
#include <QListView>
#include <QLabel>
#include <QFontComboBox>
#include <QStringList>
#include "core/config.h"

class MpdCommands;

/// Modal settings dialog bound to Config.
class PreferencesDialog : public QDialog {
    Q_OBJECT
public:
    explicit PreferencesDialog(QWidget *parent = nullptr);

    /// Apply current UI values to Config and sync to disk — unless `problems()`
    /// has something to say, in which case Ok/Cancel is asked first.
    void accept() override;
    /// Save geometry even on cancel.
    void reject() override;

    /** @brief Что в выставленных значениях выглядит безумным; пусто — сохраняем молча.
     *
     *  Только читает: ни диалогов, ни записи. Предупреждение показывает `accept()`,
     *  иначе список нельзя было бы проверить, не кликая по модальному окну.
     *  Строки — законченные предложения, готовые в `<informativeText>`: каждая
     *  называет поле и суть (нет директории, пустая, нет прав, порт в хосте...),
     *  потому что «значение неверно» пользователю не о чем говорит.
     *
     *  Пустое поле-путь — ненастроенная опция, а не безумное значение: ропщем
     *  на то, что пользователь выставил, и на противоречия между галочками.
     *  С адресом строже: `MPD_HOST`/`MPD_PORT`/`MPD_PASSWORD` соединяют и без
     *  настроек (mpd-env.h), поэтому пустой адрес — претензия только когда
     *  окружение тоже молчит.
     */
    QStringList problems() const;

    /** @brief Привязать транспорт сервера: fading, выходы и ReplayGain живут на нём,
     *  а не в Config — их значение читается у MPD при открытии окна.
     *
     *  Без транспорта группа остаётся выключенной с надписью «Not connected»:
     *  показывать нули сервера, о котором ничего не известно, значило бы врать.
     */
    void bindServer(MpdCommands *cmds);

public slots:
    /// Перечитать crossfade/выходы у сервера (при открытии и по idle OUTPUT).
    void refreshServerSettings();

private slots:
    /// Async result handler for replayGainMode request.
    void onReplayGainReady(int gain);
    /// Async result handler for outputs request.
    void onOutputsReady();

private:
    void setupUi();
    void loadFromConfig();

    // ── Владелец редактируемого адреса ────────────────────────────────────
    //
    // Поля адреса (mode/host/port/socket/password/auto-connect) в этом окне
    // одни, а владельцев у адреса два: ручные настройки и выбранный профиль.
    // Раньше профили были списком без полей — «Add» создавал запись с пустым
    // именем и localhost:6600, а поля группы Connection всегда принадлежали
    // ручным настройкам, поэтому профиль нельзя было ни создать, ни починить.
    /** @brief Перекладывает значения полей в текущего владельца (`profiles_`
     *         либо ручную копию ниже) — вызов перед сменой владельца. */
    void commitOwnerFields();
    /// Обратное: значения текущего владельца в поля.
    void loadOwnerFields();
    /** @brief Пересобирает список владельцев, сохранив выбор.
     *  @param select  индекс комбо, который надо выставить (-1 — текущий). */
    void rebuildOwnerCombo(int select = -1);
    /// Индекс профиля в `profiles_` для текущего выбора комбо; -1 — не профиль.
    int ownerProfileIndex() const;
    /// Выбран ли владелец «окружение»: адрес ему не принадлежит, поля гасятся.
    bool environmentOwnerSelected() const;
    /// Гасит имя и «Удалить» вне профиля, а поля адреса — под владельцем «окружение».
    void updateOwnerControls();
    /** @brief Профиль с таким именем уже есть (без учёта самого себя при
     *         переименовании); зарезервированное имя владельца занято всегда. */
    bool profileNameTaken(const QString &name, int exceptIndex) const;

    /** @brief Претензия к директории музыки; пусто — не указана или в порядке.
     *
     *  Поле факультативное (оно служит для локального поиска обложек и тегов),
     *  поэтому пустое значение — не проблема, а ненастроенная опция.
     */
    QString musicDirProblem() const;
    /** @brief Претензия к полю-пути: пробелы по краям, `~`, относительный путь.
     *
     *  Ни Qt, ни MPD `~` не раскрывают, а путь с висячим пробелом существует
     *  только в глазах того, кто его набирал.
     */
    static QString pathFormatProblem(const QString &label, const QString &value);

    // Connection group
    QComboBox    *connectionMode_ = nullptr;   ///< "TCP" or "Unix socket"
    QWidget      *tcpGroup_ = nullptr;         ///< holds host_ + port_ widgets
    QLineEdit    *host_ = nullptr;
    QSpinBox     *port_ = nullptr;
    QLineEdit    *socketPath_ = nullptr;
    QLineEdit    *password_ = nullptr;
    QCheckBox    *autoConnect_ = nullptr;

    // Playback group
    QCheckBox    *stopOnExit_ = nullptr;

    // Window group
    QCheckBox    *startHidden_ = nullptr;
    QCheckBox    *startMinimized_ = nullptr;
    QComboBox    *languageCombo_ = nullptr;

    // Proxy group
    QCheckBox    *proxyEnabled_ = nullptr;
    QWidget      *proxyGroup_ = nullptr;   ///< holds host_ + port_ widgets
    QLineEdit    *proxyHost_ = nullptr;
    QSpinBox     *proxyPort_ = nullptr;

    // Server group
    QLineEdit    *musicDirectory_ = nullptr;
    QSpinBox     *reconnectDelay_ = nullptr;
    QSpinBox     *connectionTimeout_ = nullptr;

    // Серверные настройки (живут у MPD, не в Config)
    MpdCommands  *cmds_ = nullptr;   ///< транспорт; без него группа выключена
    QGroupBox    *liveServerGroup_ = nullptr;  ///< «Fading & Outputs» — целиком гасится вне соединения
    QLabel       *fadeHint_ = nullptr;         ///< «Not connected», когда сервер молчит
    QCheckBox    *crossfadeEnable_ = nullptr;
    QSpinBox     *crossfadeSec_ = nullptr;
    QComboBox    *replayGainCombo_ = nullptr;
    QListWidget  *outputList_ = nullptr;

    // Tray group
    QCheckBox    *trayEnabled_ = nullptr;
    QCheckBox    *closeToTray_ = nullptr;
    QCheckBox    *trayNotify_ = nullptr;
    QCheckBox    *trayServerMenu_ = nullptr;   ///< "Server" submenu in the tray menu.

    // Mini Player group
    QCheckBox    *miniPlayerEnabled_ = nullptr;  ///< Master enable/disable.
    QComboBox    *miniPlayerPos_ = nullptr;      ///< Position mode (Center, corners, Custom).
    QComboBox    *miniPlayerScreen_ = nullptr;   ///< Target screen index.
    QSpinBox     *miniPlayerMarginX_ = nullptr;  ///< Corner margin X.
    QSpinBox     *miniPlayerMarginY_ = nullptr;  ///< Corner margin Y.
    QSpinBox     *trayPopupTimeout_ = nullptr;   ///< Auto-hide timeout.
    QComboBox    *trayPopupStyle_ = nullptr;     ///< Dark / Light.
    QCheckBox    *trayPopupShowCover_ = nullptr;
    QCheckBox    *trayPopupShowButtons_ = nullptr;
    QCheckBox    *miniPlayerDraggable_ = nullptr;
    QCheckBox    *miniPlayerHideOnClick_ = nullptr;
    QSpinBox     *miniPlayerOpacity_ = nullptr;

    // ── Профили: выбор владельца + служебные кнопки ──────────────────────
    //
    // Отдельной группы с полями профиля нет намеренно: вторая копия host/port
    // в том же окне разошлась бы с первой ровно так же, как расходилась с
    // ручными настройками. Владелец выбирается списком ниже, а поля адреса
    // остаются одними.
    QComboBox    *ownerCombo_ = nullptr;    ///< ручные настройки, «окружение», далее профили
    QLineEdit    *profileName_ = nullptr;   ///< имя выбранного профиля (пусто в ручном режиме)
    QPushButton  *saveProfileBtn_ = nullptr;///< «сохранить текущие поля как профиль»
    QPushButton  *removeProfileBtn_ = nullptr;
    QList<ConnectionProfile> profiles_;    ///< working copy until accept()

    /// Ручные настройки в той же рабочей копии: пока редактируется профиль,
    /// поля показывают его, и безcopies ручные значения были бы потеряны при
    /// первой же смене владельца (и при отмене окна).
    QString      manualHost_;
    int          manualPort_ = 6600;
    QString      manualSocketPath_;
    QString      manualPassword_;
    bool         manualAutoConnect_ = true;
    /// Поля заполняет сам диалог: встречный сигнал не должен писать эти же
    /// значения обратно (и в чужой профиль при смене владельца).
    bool         loadingOwner_ = false;

    // Playlist group
    QLineEdit    *headerMarkup_ = nullptr;
    QPushButton  *highlightColorBtn_ = nullptr;   ///< opens QColorDialog; shows chosen colour
    QCheckBox    *searchAsType_ = nullptr;

    // Metadata group
    QFontComboBox *metadataFontCombo_ = nullptr;
    QPushButton   *metadataColorBtn_ = nullptr;
    QLineEdit     *discogsTokenEdit_ = nullptr;
    QCheckBox     *metadataEnabled_ = nullptr;
    QCheckBox     *metadataLocal_ = nullptr;
    QCheckBox     *metadataOnline_ = nullptr;

    // Multimedia-keys group
    QCheckBox   *globalHotkeysEnabled_ = nullptr;
    struct KeyBindingRow {
        QLabel     *keysymLabel;   ///< Human-readable keysym name
        QComboBox  *actionCombo;   ///< Action selector
        MediaKeyBinding binding;   ///< Original keysym+action
    };
    QList<KeyBindingRow> keyBindingsRows_;
    QList<MediaKeyBinding> keyBindings_;   ///< working copy until accept()

    // Performance
    QCheckBox *lowMemoryMode_ = nullptr;

    // Debug
    QCheckBox *logToTerminal_ = nullptr;
    QCheckBox *logToFile_ = nullptr;
    QLineEdit *logFilePath_ = nullptr;
    QPushButton *logFileBrowse_ = nullptr;

    // Streams
    QSpinBox  *streamValidateInterval_ = nullptr;
    QSpinBox  *streamCachePurgeDays_ = nullptr;
    QLineEdit *streamM3uPath_ = nullptr;
    QPushButton *streamM3uBrowse_ = nullptr;
    /// Один чекбокс на источник реестра, в порядке реестра.
    QList<QCheckBox*> streamM3uSources_;
    /// Один чекбокс на онлайн-каталог, в порядке реестра.
    QList<QCheckBox*> streamOnlineSources_;

    QDialogButtonBox *buttons_ = nullptr;
};
