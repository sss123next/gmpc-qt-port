#pragma once

/**
 * @file radio-browser-source.h
 * @brief radio-browser.info как один из онлайн-каталогов поиска.
 *
 * Клиента это не новый: RadioBrowserApi existed раньше интерфейса и умеет
 * гораздо больше, чем поиск по строке — фасеты, полный индекс, счётчик кликов,
 * резолвер адресов.  Всё это остаётся у клиента и вызывается напрямую; здесь
 * только та часть, которую поиск вправе требовать от любого каталога.
 */

#include "streams/radio-browser-api.h"
#include "streams/station-source.h"

#include <QObject>
#include <memory>

/// radio-browser.info в раскладке StationSource.
class RadioBrowserSource : public QObject, public StationSource
{
    Q_OBJECT
public:
    /// @p api не владеется этим объектом: он переживает поиск и нужен браузеру
    /// для фасетов и полного индекса.  nullptr допустим — каталог отвечает
    /// «некого спросить», не падая.
    explicit RadioBrowserSource(RadioBrowserApi *api, QObject *parent = nullptr);

    const char *serviceName() const override;
    QString baseUrl() const override;
    QString probeUrl() const override;
    void search(const QString &query, SourceAnswerHandler done) override;
    void cancelPending() override;

    /// Ответ сервера → строки интерфейса.  Наружу, потому что полный индекс
    /// проходит тот же перевод, а дублировать его в двух местах — значит
    /// однажды забыть перенести туда новое поле.
    static QVector<SourceStation> translate(const QVector<RadioBrowserApi::RawStation> &rows);

private:
    /// Один запрос в воздухе.  Отменённый выбрасывается из списка, но живёт,
    /// пока не придёт его ответ: опоздавший колбэк должен быть куда положить
    /// и от чего промолчать.
    struct Call {
        bool failed = false;
        QString error;
        bool live = true;
    };

    RadioBrowserApi *api_ = nullptr;
    QVector<std::shared_ptr<Call>> pending_;
};
