#pragma once

/**
 * @file server-info-dialog.h
 * @brief Окно «Server Information»: снимок `stats`, возможности соединения и время по тегам.
 *
 * Отклонение от оригинала (там окно модальное): наше немодальное, иначе под ним не
 * пожить деревьям. Обновляется по запросу — при открытии и кнопкой «Refresh»: аптайм
 * и время игры растут сами по себе, но держать ради них таймер в окне незачем, когда
 * те же секунды уже тикают в статус-баре.
 *
 * Окно ничего не читает само — оно только принимает ответы от ServerInfoLoader: тот
 * живёт в своём потоке, и `count group` по большой базе стоит секунд. Собственно
 * диалог потому и умеет достраивать таблицу порциями: строки приходят частями, и все
 * до единой. Прежний потолок в 500 строк был костылём над «прочитать всё одним
 * вызовом»: `count` не умеет ни `window`, ни `sort`, зато его ответ приходит потоком.
 *
 * Таблица «Tag statistics» — один ответ `count group <тег>`: сервер сам разкладывает
 * базу по значениям тега и отдаёт время с числом песен на каждое. Прежний обход
 * («один `count` на значение») строился на ложной предпосылке, будто агрегата у MPD
 * нет: он есть с 0.23, и на базе в 1200 трэков стоил 1200 round-trip вместо одного.
 */

#include <QComboBox>
#include <QDialog>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>

#include "core/server-info-loader.h"

/// Немодальное окно статистики сервера; закрывается само (WA_DeleteOnClose).
class ServerInfoDialog : public QDialog {
    Q_OBJECT
public:
    /** @param loader источник данных; окно его не владеет. nullptr — значения подаются
     *               снаружи (тесты), и ни одного запроса не идёт. */
    explicit ServerInfoDialog(ServerInfoLoader *loader, QWidget *parent = nullptr);
    /// Отменяет недопрочитанный ответ: нечего worker'у читать базу для закрытого окна.
    ~ServerInfoDialog() override;

    /// Заполнить все поля готовым снимком (публично — им же пользуются ответы loader'а).
    void applySnapshot(quint64 requestId, const ServerInfoSnapshot &snapshot,
                       const QString &error);

    /// Live-фильтр таблицы тегов: true — textChanged с дебаунсом, false — returnPressed.
    void setSearchAsType(bool on);
    /// Применить текущий фильтр таблицы тегов (скрыть/показать строки). Публичен для тестов.
    void applyTagFilter();

protected:
    bool eventFilter(QObject *obj, QEvent *event) override;

public slots:
    /** @brief Перечитать всё: `stats`, возможности соединения и таблицу по тегам.
     *  Вне соединения — показать заглушку и очистить поля.
     */
    void refresh();
    /** @brief Перечитать таблицу под выбранный тег: снимок сервера от смены тега не
     *  устаревает. */
    void reloadTagStats();
    /// Показать состояние «нет соединения» вместо значений (публичен — зовут извне).
    void showDisconnected();
    /** @brief Пометить данные устаревшими, ничего не перечитывая.
     *
     *  Зовётся по `idle database|update`: значения теперь перечитываются только по
     *  воле пользователя, и молча врать про размеры перестроенной базы окно не должно.
     */
    void markStale();

    /// Прогресс чтения: сколько значений тега уже прошло через worker.
    void showTagProgress(quint64 requestId, int valuesRead);

    /** @brief Дописывать в таблицу порции строк; @p lastBatch завершает загрузку.
     *  Ответы устаревшего запроса (пользователь сменил тег или нажал Refresh посреди
     *  чтения) выбрасываются целиком — поверх свежего содержимого они легли бы вперемешку.
     */
    void appendTagRows(quint64 requestId, const QVector<TagGroupStat> &rows,
                       bool lastBatch, const QString &error);

private:
    /// Собрать раскладку окна (секции Server / Database / Connection / Tag statistics).
    void setupUi();
    /// Декодеры, форматы, команды, партиции: меняются редко, но ровно так же по кнопке.
    void fillConnectionInfo(const ServerInfoSnapshot &snapshot);

    /// Тег, выбранный сейчас в списке (а не тот, что помнит окно).
    [[nodiscard]] enum mpd_tag_type selectedTag() const;
    /// Список тегов по снимку, сохранив выбор: сервер мог перестать поддерживать прежний.
    void rebuildTagCombo(const ServerInfoSnapshot &snapshot);

    /// Начать загрузку: таблица очищается, кнопка «Refresh» засыпает до конца ответа.
    void beginLoad();
    /// Строки поверх уже прочитанных — таблица растёт, а не перестраивается.
    void insertTagRows(const QVector<TagGroupStat> &rows);
    /// Снять состояние загрузки и подписать итог.
    void endLoad(const QString &error);
    /// Все поля в «—» / пусто, кроме подписи состояния.
    void clearFields();
    /// Показать диалог с markdown-текстом @p markdown и заголовком @p title.
    void showTextPreview(const QString &title, const QString &markdown);

    ServerInfoLoader *loader_ = nullptr;

    // Секции Server / Database
    QGroupBox *serverBox_ = nullptr;         ///< группа «Server» (для event filter)
    QLabel *version_ = nullptr;
    QLabel *uptime_ = nullptr;
    QLabel *playtime_ = nullptr;
    QLabel *lastScan_ = nullptr;
    QLabel *dbPlaytime_ = nullptr;
    QLabel *artists_ = nullptr;
    QLabel *albums_ = nullptr;
    QLabel *songs_ = nullptr;

    // Секция Connection: то, что сервер сообщает о себе, а не о базе
    QLabel *urlHandlers_ = nullptr;
    QLabel *tagTypes_ = nullptr;
    QLabel *decoders_ = nullptr;
    QLabel *formats_ = nullptr;             ///< объединение `suffix` всех декодеров
    QLabel *commands_ = nullptr;
    QLabel *partition_ = nullptr;

    // Секция Tag statistics
    QComboBox *tagCombo_ = nullptr;
    QTableWidget *table_ = nullptr;
    QLabel *scanHint_ = nullptr;            ///< «N values…» либо «No values»
    enum mpd_tag_type currentTag_ = MPD_TAG_UNKNOWN;

    QPushButton *refreshButton_ = nullptr;

    // Состояние
    QLabel *hint_ = nullptr;                ///< «нет соединения» / «данные устарели» / отказ
    quint64 request_ = 0;                   ///< номер принятого запроса, 0 — ничего не ждём
    bool loading_ = false;
    bool snapshotSeen_ = false;             ///< по этому запросу снимок уже приходил
    int loadedRows_ = 0;                    ///< строк в таблице (она растёт порциями)
    quint64 maxPlay_ = 0;                   ///< делитель доли; максимум уже вставленных

    ServerInfoSnapshot currentSnapshot_;    ///< копия последнего принятого снимка (для превью)
    QLineEdit *tagFilterEdit_ = nullptr;   ///< фильтр таблицы тегов
    QTimer *filterTimer_ = nullptr;        ///< дебаунс фильтра (200 мс)
    bool searchAsType_ = false;            ///< режим фильтра: true — textChanged, false — returnPressed
};
