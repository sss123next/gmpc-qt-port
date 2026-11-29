#pragma once

/**
 * @file somafm-source.h
 * @brief SomaFM как онлайн-каталог поиска.
 *
 * Своего поиска у SomaFM нет: есть channels.json со всеми пятьюдесятью
 * каналами (58 КБ) — его и режем на месте.  Одна загвоздка: в списке каналов
 * адреса потока нет, он лежит в `.pls` каждого канала (и то как четыре зеркала,
 * из которых берётся первое).  Поэтому индекс строится в два шага — список,
 * потом пачка мелких `.pls` — и целиком переписывается раз в TTL, а не на
 * каждый запрос.
 *
 * На диске живёт не сырой channels.json, а уже разобранный индекс с адресами:
 * тогда свежий кэш — это нулевых запросов в сеть, а не пятьдесят.
 */

#include "streams/catalog-dump.h"
#include "streams/station-source.h"
#include "streams/stream-constants.h"

#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QVector>

/// SomaFM в раскладке StationSource.
class SomaFmSource : public QObject, public StationSource
{
    Q_OBJECT
public:
    explicit SomaFmSource(QObject *parent = nullptr);

    /// Адрес вместо боевого — он нужен тесту, стоящему на локальном сервере.
    void setBaseUrl(const QString &url);
    /// Где лежит индекс.  Не задан — кэша нет, каждый поиск идёт в сеть.
    void setCacheDir(const QString &dir);

    const char *serviceName() const override;
    QString baseUrl() const override { return base_; }
    /// Дёшево и по делу: тот же channels.json, что нужен и поиску.
    QString probeUrl() const override { return base_ + QString::fromLatin1(kSomaFmChannelsPath); }

    void search(const QString &query, SourceAnswerHandler done) override;
    void cancelPending() override;

    /// Список каналов из ответа SomaFM.  Адресов потока в нём ещё нет; @p
    /// playlists, если задан, получает карту «станция → адрес её плейлиста»,
    /// без которой дальше нечем расплачиваться.
    static QVector<SourceStation> parseChannels(
        const QByteArray &json, QHash<QString, QString> *playlists = nullptr);
    /// Раскладывает `.pls` по каналам: первый File1 каждого — адрес потока.
    /// Канал, на плейлист которого не ответили, остаётся без url.
    static void applyPlaylists(QVector<SourceStation> &channels,
                               const QHash<QString, QString> &playlistUrls,
                               const QHash<QString, QByteArray> &bodies);
    /// Список каналов, в котором уже есть адреса, — тот формат, что лежит на
    /// диске между запусками.
    static QByteArray serializeIndex(const QVector<SourceStation> &index);
    static QVector<SourceStation> deserializeIndex(const QByteArray &saved);

    /// Имя плейлиста канала, который стоит спросить: mp3 наивысшего качества.
    static QString preferredPlaylist(const QJsonObject &channel);

private:
    /** @brief Добывает индекс и отвечает всем ожидающим.
     *
     *  ok == false бывает двояко: «индекса нет совсем» и «индекс старый, зато
     *  есть» — error различает их текстом, и для снимка это разные новости. */
    void haveIndex(std::function<void(bool ok, QString error)> ready);
    /// Отвечает всем ожидающим и снимает флаг стройки — одному потоку известно,
    /// что индекс либо готов, либо не получится.
    void drainWaiting(bool ok, const QString &error);
    /// Пришёл channels.json: за ним — пачка `.pls`, и только после неё индекс.
    void onChannels(const QByteArray &body);
    /// name + tags, без регистров.  Описания каналов в индексе нет нарочно: в
    /// дереве тегов «A late night blend of deep-house» стало бы фасетом.
    static QVector<SourceStation> filter(const QVector<SourceStation> &index,
                                         const QString &query);

    QString base_ = QString::fromLatin1(kSomaFmDefaultBase);
    CatalogDump dump_{QStringLiteral("somafm-index.json"), kSomaFmIndexTtlHours};
    QVector<SourceStation> index_;
    /// Индекс уже в памяти — разбирать файл и тем более ходить в сеть не надо.
    bool loaded_ = false;
    /// Индекс строится: каналы скачаны, ждутся `.pls`.
    bool building_ = false;
    /// Кто ждёт индекса: вопросы, пришедшие, пока он строился.
    QVector<std::function<void(bool ok, QString error)>> waiting_;
};
