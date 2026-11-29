#pragma once

/**
 * @file stream-services-panel.h
 * @brief Вкладка «Services»: чем живёт обновление стримов и что с этим не так.
 *
 * Диалог предпроверки исчезает вместе с обновлением, а вопросы
 * «radio-browser вообще отвечает?» и «почему каталог не подтянулся?» остаются.
 * Панель — то же самое, что тот диалог видит один раз, только навсегда: строка
 * на каждый сетевой источник, кнопка «Test» на каждую строку и лог того, что
 * натворил API-клиент.
 *
 * Второй канал ошибок панель не заводит: находки ей отдаёт StreamBrowser
 * сигналом после предпроверки, а задержки и отказ API она слушает из самого
 * RadioBrowserApi — те же сигналы, что слушает браузер.
 */

#include "browsers/browser-widget.h"

#include <QVector>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class RadioBrowserApi;
class LocalM3uCatalog;
struct PreflightFinding;

/// Одна строка списка: то, что панель знает про источник.
struct ServiceRow {
    QString checkName;      ///< имя проверки в реестре PreflightRunner
    QLabel *status = nullptr;   ///< значок приговора (· ⟳ ✓ ! ✗)
    QLabel *name = nullptr;
    QLabel *detail = nullptr;   ///< адрес, и что последнее было известно
    QPushButton *test = nullptr;
    QString lastDetail;         ///< адрес/путь — переживает приговор
};

/// Вкладка с сетевыми источниками стримов и их состоянием.
class StreamServicesPanel : public BrowserWidget {
    Q_OBJECT
public:
    /** @param api  клиент radio-browser (для адреса и сигналов); nullptr — строк
     *              онлайн-сервисов не будет
     *  @param m3u  каталог M3U; по его клонам строятся строки репозиториев */
    explicit StreamServicesPanel(RadioBrowserApi *api, LocalM3uCatalog *m3u,
                                 QWidget *parent = nullptr);

    QString title() const override { return tr("Services"); }
    QString iconName() const override { return QStringLiteral("network-server"); }

    /** @brief Доступна и без MPD: онлайн-источники живут независимо от сервера,
     *         и когда MPD лежит, спросить «сеть-то есть?» особенно полезно. */
    void onConnectionChanged(bool connected) override;

    /** @brief Находки прогона, который устроил браузер перед обновлением.
     *  Панель показывает тот же отчёт, что и диалог, и пишет его в лог. */
    void reportFindings(const QVector<PreflightFinding> &findings);

    // ── Наблюдаемое для тестов ────────────────────────────────────────
    /// Целый текст лога, как его видит пользователь.
    QString logText() const;
    int logLineCount() const;
    /// Значок строки источника («✓», «✗», …); пусто, если такой строки нет.
    QString statusOf(const QString &checkName) const;
    /// Текст строки состояния источника (адрес + последнее, что известно).
    QString detailOf(const QString &checkName) const;

public slots:
    /// Проверить всё, что панель умеет проверять.
    void checkAll();
    /// Строка с штампом времени; старше @c kStreamServicesLogLines строк — долой.
    void appendLog(const QString &line);
    /// Кнопка «Clear log»; пусто в логе — значит «ничего не известно», не «всё в порядке».
    void clearLog();

private slots:
    void checkOne(const QString &checkName);

private:
    void addSection(const QString &text);
    void addRow(const QString &checkName, const QString &name, const QString &detail);
    ServiceRow *rowFor(const QString &checkName);
    void applyFinding(const PreflightFinding &finding);
    void setBusy(const QString &checkName, bool busy);
    /// Новый регистр на прогон: набор проверок у «Test» и «Check all» разный,
    /// а накопленные проверки PreflightRunner помнит между start().
    void startRun(const QStringList &onlyNames);

    RadioBrowserApi *api_ = nullptr;
    LocalM3uCatalog *m3u_ = nullptr;

    QVector<ServiceRow> rows_;
    QPlainTextEdit *log_ = nullptr;
    QPushButton *checkAllBtn_ = nullptr;
    bool running_ = false;   ///< прогон предпроверки уже идёт
};
