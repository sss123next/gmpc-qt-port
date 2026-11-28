#pragma once

/**
 * @file add-url-dialog.h
 * @brief Окно «Add URL» — поле адреса и кнопки Close / Add.
 *
 * Повторяет `gmpc-add-url.ui` оригинала: пока в поле ничено нет, Add гаснет —
 * отдавать серверу нечего. Окно ничего не знает о транспорте и об очереди:
 * оно лишь возвращает адрес, а команду шлёт вызвавший (MainWindow).
 */

#include <QDialog>

class QLineEdit;
class QPushButton;
class QLabel;

/// Модальное окно ввода URL для добавления его в очередь.
class AddUrlDialog : public QDialog {
    Q_OBJECT
public:
    explicit AddUrlDialog(const QStringList &urlSchemes = {},
                          QWidget *parent = nullptr);

    /// Предзаполнить поле (например, выбранным текстом из буфера обмена).
    void setUrl(const QString &url);
    /** @brief Адрес без хвостовых пробелов; пусто — пользователь ничего не ввёл.
     *
     *  Add при этом и так гаснет, поэтому вызвавший может проверять лишь
     *  result() окна, а строку брать уже после Accepted.
     */
    const QString url() const;

    /** @brief Показать результат операции (цветной текст).
     *  @param ok    true — зеленый «Added», false — красная ошибка.
     *  @param detail Текст статуса. */
    void showResult(bool ok, const QString &detail);

private:
    /// Доступность Add по содержимому поля: пустой адрес отдавать нечего.
    void updateAddButton();
    /// Переключить видимость панели схем.
    void toggleSchemes();

    QLineEdit *entry_ = nullptr;
    QPushButton *closeBtn_ = nullptr;
    QPushButton *addBtn_ = nullptr;
    QLabel *statusLabel_ = nullptr;
    QPushButton *schemesBtn_ = nullptr;
    QWidget *schemesPanel_ = nullptr;
    QStringList urlSchemes_;
};