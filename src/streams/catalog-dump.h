#pragma once

/**
 * @file catalog-dump.h
 * @brief Дамп онлайн-каталога на диске: скачать один раз, пользоваться TTL.
 *
 * У SomaFM и Icecast YP поиск устроен одинаково и иначе не устроен: каталог
 * отдаёт всё одним файлом, а не ответом на запрос.  Значит сеть нужна один раз
 * на TTL, а не на каждую букву, и байты этого файла переживают перезапуск —
 * офлайн тоже должен иметь что показать.
 *
 * Класс знает про файл и про HTTP.  Что означают байты, решает клиент
 * каталога: здесь нет ни JSON, ни XML.
 */

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QObject>
#include <QString>
#include <QUrl>
#include <QVector>

#include <functional>
#include <memory>

class QNetworkAccessManager;

/** @brief Один дамп: файл в каталоге стримов, свежесть по mtime, загрузка с
 *         очередью ожидающих.
 *
 *  Отдельный объект, а не база клиентов каталогов, потому что общий у них
 *  именно файл с загрузкой: разбирать SomaFM и YP приходится по-разному, а
 *  наследование от «умеет скачивать» заставило бы одного из них прыгать через
 *  собственный шаг (у SomaFM за каналами ещё идут зеркала). */
class CatalogDump : public QObject
{
    Q_OBJECT
public:
    /// @p ttlHours — сколько часов файл считается свежим.
    CatalogDump(QString fileName, int ttlHours, QObject *parent = nullptr);

    /** @brief Где лежит файл.
     *
     *  Не задан — кэша нет: каждый запрос в сеть, ничего не сохраняется.  Так
     *  работает тест, которому не нужен пережитый перезапуск. */
    void setDir(const QString &dir);
    QString dir() const { return dir_; }
    QString filePath() const;

    /// Файл на месте и моложе TTL.  Сам по себе ещё не значит «разберётся».
    bool fresh() const;
    /// Сколько часов назад файл скачали; -1 — на диске его нет.
    int ageHours() const;

    /// Содержимое файла.  Пусто — кэша нет или он не читается.
    QByteArray load() const;
    /// Заменяет содержимое файла; mtime становится отметкой свежести.
    bool save(const QByteArray &body);
    /// Убирает файл — на случай дампа, который не разобрался ни разу.
    void clear();

    /** @brief Скачивает @p url.
     *
     *  @p done — ровно один раз на потоке вызвавшего.  Вызов во время идущей
     *  загрузки не дублирует запрос: ожидающий получит те же байты тем же
     *  вызовом.  Пустой url — ответ «нечего спросить» без похода в сеть. */
    void download(const QUrl &url,
                  std::function<void(bool ok, QByteArray body, QString error)> done);

    /** @brief Пачка мелких файлов одним заходом, параллельно.
     *
     *  Нужна SomaFM: адрес потока лежит не в списке каналов, а в `.pls` каждого
     *  канала, и скачивать пятьдесят файлов по очереди — минус десять секунд у
     *  первого запроса суток.  @p done — ровно один раз, со списком `<url →
     *  тело>`; неотвеченные адреса в него не входят. */
    void downloadMany(const QVector<QUrl> &urls,
                      std::function<void(QHash<QString, QByteArray> bodies)> done);

    /// Забывает ожидающих: их вызвавшим больше нечего отвечать.
    void cancel();
    bool busy() const { return !waiters_.isEmpty(); }

private:
    /** @brief Живость одной пачки.
     *
     *  Ответы на мелочь приходят кто во что горазд, и к моменту cancel() часть
     *  их уже успела собраться.  Пачка, помеченная мёртвой, добирает список
     *  молча. */
    struct ManyContext {
        bool live = true;
    };

    struct PendingFetch {
        QByteArray body;
        QString error;
        bool ok = false;
    };

    void finishWaiters(const PendingFetch &result);

    QString dir_;
    QString fileName_;
    int ttlHours_ = 24;
    QNetworkAccessManager *nam_ = nullptr;
    /// Очередь на одну загрузку: все, кто спросил, пока она шла.
    QVector<std::function<void(bool ok, QByteArray body, QString error)>> waiters_;
    /** @brief Загрузка в воздухе — независимо от того, ждёт ли её кто-нибудь.
     *
     *  cancel() забирает ожидающих, но не отменяет полёт: отменить и тут же
     *  спросить то же самое значит скачать 9.4 МБ дважды.  Новый вопрос
     *  присоединяется к тому, что уже летит. */
    bool fetching_ = false;
    QVector<std::shared_ptr<ManyContext>> liveMany_;
};
