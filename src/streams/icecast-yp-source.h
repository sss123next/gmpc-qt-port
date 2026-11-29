#pragma once

/**
 * @file icecast-yp-source.h
 * @brief Icecast YP (dir.xiph.org) как онлайн-каталог поиска.
 *
 * Каталог отдаёт всё одним файлом: yp.xml, 9.4 МБ и ~33 тысячи записей.
 * Ответа на запрос у него нет, поэтому дамп качается раз в TTL часов,
 * разбирается в список и лежит рядом с базой стримов; запрос режет список.
 *
 * Измерено на живом каталоге: 20111 записей из 33394 (60%) не имеют listen_url
 * — сервер зарегистрирован, а что с него течёт, неизвестно.  Такие записи в
 * снимок не попадают: станция без адреса — не результат, а пустая строка
 * таблицы.  Отсюда и выключенное по умолчанию состояние каталога в реестре.
 *
 * Проверять живость его же дампом нельзя: на HEAD nginx отвечает 404 при живом
 * GET, а весит файл 9.4 МБ.  Для пробы есть страница-указатель (28 КБ).
 */

#include "streams/catalog-dump.h"
#include "streams/station-source.h"
#include "streams/stream-constants.h"

#include <QObject>
#include <QString>
#include <QVector>

/// Icecast YP в раскладке StationSource.
class IcecastYpSource : public QObject, public StationSource
{
    Q_OBJECT
public:
    explicit IcecastYpSource(QObject *parent = nullptr);

    /// Адрес вместо боевого — тесту стоять на локальном сервере.
    void setBaseUrl(const QString &url);
    /// Где лежит разобранный дамп.  Не задан — кэша нет, каждый поиск тянет
    /// 9.4 МБ заново.
    void setCacheDir(const QString &dir);

    const char *serviceName() const override;
    QString baseUrl() const override { return base_; }
    /// Страница-указатель, не дамп: см. комментарий к файлу.
    QString probeUrl() const override { return base_ + QString::fromLatin1(kIcecastYpProbePath); }

    void search(const QString &query, SourceAnswerHandler done) override;
    void cancelPending() override;

    /// Разбирает yp.xml.  Записи без listen_url отбрасываются на входе — их
    /// число возвращается в @p skipped, чтобы «нашли ноль» можно было объяснить.
    static QVector<SourceStation> parseDump(const QByteArray &xml, int *skipped = nullptr);

    /// Формат кэша: только то, что попало в индекс (без 60% мёртвых записей —
    /// 1.5 МБ вместо 9.4).
    static QByteArray serializeIndex(const QVector<SourceStation> &index);
    static QVector<SourceStation> deserializeIndex(const QByteArray &saved);

private:
    void haveIndex(std::function<void(bool ok, QString error)> ready);
    void drainWaiting(bool ok, const QString &error);
    /// Разобрался ли дамп — и что делать, если нет.
    void onDump(QByteArray body, std::function<void(bool, QString)> ready);
    static QVector<SourceStation> filter(const QVector<SourceStation> &index,
                                         const QString &query);

    QString base_ = QString::fromLatin1(kIcecastYpDefaultBase);
    CatalogDump dump_{QStringLiteral("icecast-yp-index.json"), kIcecastYpTtlHours};
    QVector<SourceStation> index_;
    bool loaded_ = false;
    bool building_ = false;
    QVector<std::function<void(bool ok, QString error)>> waiting_;
};
