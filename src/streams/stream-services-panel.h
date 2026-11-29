#pragma once

/**
 * @file stream-services-panel.h
 * @brief Вкладка «Services»: чем живёт обновление стримов и что с этим не так.
 *
 * Диалог предпроверки исчезает вместе с обновлением, а вопросы
 * «radio-browser вообще отвечает?» и «почему каталог не подтянулся?» остаются.
 * Панель — то же самое, что тот диалог видит один раз, только навсегда: строка
 * на каждый онлайн-каталог реестра, строка на каждый M3U-репозиторий, кнопка
 * «Test» на каждую строку и лог того, что натворил API-клиент.
 *
 * Каталоги берутся из OnlineCatalogList, а не из списка, заведённого здесь:
 * строка, проверка и вопрос поиску должны расходиться сами, иначе панель
 * переживёт реестр ровно на один каталог.  Выключенный источник на панели
 * остаётся — с пометкой: «выключен» и «исчез» пользователь должен различать,
 * и проверить, жив ли выключенный, можно.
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
class OnlineCatalogList;
struct PreflightFinding;

/// Одна строка списка: то, что панель знает про источник.
struct ServiceRow {
    QString checkName;      ///< имя проверки в реестре PreflightRunner
    QString service;        ///< имя онлайн-каталога; пусто у M3U и инструментов
    QLabel *status = nullptr;   ///< значок приговора (· ⟳ ✓ ! ✗)
    QLabel *name = nullptr;
    QLabel *detail = nullptr;   ///< адрес, и что последнее было известно
    QPushButton *test = nullptr;
    QString lastDetail;         ///< адрес/путь — переживает приговор
    bool off = false;           ///< каталог выключен в настройках
};

/// Вкладка с сетевыми источниками стримов и их состоянием.
class StreamServicesPanel : public BrowserWidget {
    Q_OBJECT
public:
    /** @param catalogs онлайн-каталоги этого запуска; nullptr — строк
     *                  онлайн-сервисов не будет.  Список не владеет клиентами,
     *                  панель не владеет списком.
     *  @param api  клиент radio-browser (для сигналов лога); nullptr — лог
     *              молчит, строки каталогов всё равно есть
     *  @param m3u  каталог M3U; по его клонам строятся строки репозиториев */
    explicit StreamServicesPanel(OnlineCatalogList *catalogs, RadioBrowserApi *api,
                                 LocalM3uCatalog *m3u, QWidget *parent = nullptr);

    QString title() const override { return tr("Services"); }
    QString iconName() const override { return QStringLiteral("network-server"); }

    /** @brief Доступна и без MPD: онлайн-источники живут независимо от сервера,
     *         и когда MPD лежит, спросить «сеть-то есть?» особенно полезно. */
    void onConnectionChanged(bool connected) override;

    /** @brief Находки прогона, который устроил браузер перед обновлением.
     *  Панель показывает тот же отчёт, что и диалог, и пишет его в лог. */
    void reportFindings(const QVector<PreflightFinding> &findings);

    /** @brief Какие каталоги теперь выключены.
     *  Настройки применяются сразу после закрытия окна, а панель жила с тех
     *  пор, как её построили: без этого она показывала бы «жив» про каталог,
     *  который только что выключили. */
    void setDisabledSources(const QStringList &off);

    // ── Наблюдаемое для тестов ────────────────────────────────────────
    /// Целый текст лога, как его видит пользователь.
    QString logText() const;
    int logLineCount() const;
    /// Значок строки источника («✓», «✗», …); пусто, если такой строки нет.
    QString statusOf(const QString &checkName) const;
    /// Подпись строки источника (label из реестра); пусто, если строки нет.
    QString nameOf(const QString &checkName) const;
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
    void addRow(const QString &checkName, const QString &name, const QString &detail,
                const QString &service = {});
    /// Что строка показывает про сам источник: адрес и, если каталог выключен,
    /// что он выключен.  Приговор к этой части не примешивается.
    QString detailText(const ServiceRow &row) const;
    ServiceRow *rowFor(const QString &checkName);
    void applyFinding(const PreflightFinding &finding);
    void setBusy(const QString &checkName, bool busy);
    /// Новый регистр на прогон: набор проверок у «Test» и «Check all» разный,
    /// а накопленные проверки PreflightRunner помнит между start().
    void startRun(const QStringList &onlyNames);

    OnlineCatalogList *catalogs_ = nullptr;
    RadioBrowserApi *api_ = nullptr;
    LocalM3uCatalog *m3u_ = nullptr;

    QVector<ServiceRow> rows_;
    QPlainTextEdit *log_ = nullptr;
    QPushButton *checkAllBtn_ = nullptr;
    bool running_ = false;   ///< прогон предпроверки уже идёт
};
