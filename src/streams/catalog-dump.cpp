/**
 * @file catalog-dump.cpp
 * @brief Файл дампа, его свежесть и загрузка, которую не дублируют.
 */

#include "catalog-dump.h"

#include "stream-constants.h"
#include "tools/ssl-helpers.h"
#include "tools/log.h"

#include <QFileInfo>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSaveFile>
#include <QDir>
#include <QDateTime>

#include <memory>

namespace {

/// Один и тот же запрос для дампа и для пачки: юзер-агент, тайм-аут, никаких
/// сжатых кодировок.
/** @brief QNetworkAccessManager сжатого ответа не разжимает — а nginx у обоих
 *         каталогов согласился бы его прислать.  Просить identity значит
 *         получить ровно те байты, которые весит дамп, а не мусор, который не
 *         разберётся. */
QNetworkRequest dumpRequest(const QUrl &url)
{
    QNetworkRequest req{url};
    req.setTransferTimeout(kStreamCatalogTimeoutMs);
    req.setHeader(QNetworkRequest::UserAgentHeader,
                  QString::fromLatin1(kStreamUserAgent));
    req.setRawHeader(QByteArrayLiteral("Accept-Encoding"),
                     QByteArrayLiteral("identity"));
    return req;
}

} // namespace

CatalogDump::CatalogDump(QString fileName, int ttlHours, QObject *parent)
    : QObject(parent)
    , fileName_(std::move(fileName))
    , ttlHours_(ttlHours)
{
}

void CatalogDump::setDir(const QString &dir)
{
    dir_ = dir;
    if (!dir_.isEmpty())
        QDir().mkpath(dir_);
}

QString CatalogDump::filePath() const
{
    if (dir_.isEmpty() || fileName_.isEmpty())
        return {};
    return dir_ + QLatin1Char('/') + fileName_;
}

bool CatalogDump::fresh() const
{
    const QString path = filePath();
    if (path.isEmpty())
        return false;
    const QFileInfo info(path);
    if (!info.exists() || info.size() == 0)
        return false;
    return info.lastModified().secsTo(QDateTime::currentDateTimeUtc())
           < qint64(ttlHours_) * 3600;
}

int CatalogDump::ageHours() const
{
    const QString path = filePath();
    if (path.isEmpty())
        return -1;
    const QFileInfo info(path);
    if (!info.exists())
        return -1;
    return int(info.lastModified().secsTo(QDateTime::currentDateTimeUtc()) / 3600);
}

QByteArray CatalogDump::load() const
{
    const QString path = filePath();
    if (path.isEmpty())
        return {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

bool CatalogDump::save(const QByteArray &body)
{
    const QString path = filePath();
    if (path.isEmpty())
        return false;
    // QSaveFile: оборванная запись не оставит после себя полдампа, который на
    // следущий старт будет выглядеть свежим и разберётся в ноль станций.
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    if (f.write(body) != body.size()) {
        f.cancelWriting();
        return false;
    }
    return f.commit();
}

void CatalogDump::clear()
{
    const QString path = filePath();
    if (!path.isEmpty())
        QFile::remove(path);
}

void CatalogDump::download(
    const QUrl &url, std::function<void(bool ok, QByteArray body, QString error)> done)
{
    if (!url.isValid() || url.isEmpty()) {
        LOG_WARN("[CATALOG] {} download requested with empty/invalid URL", fileName_);
        if (done)
            done(false, {}, QStringLiteral("no address to ask"));
        return;
    }
    if (done)
        waiters_.append(std::move(done));
    // Один адрес на объект: второй запрос во время загрузки — это тот же дамп,
    // спросить который успели двое.
    if (fetching_)
        return;
    fetching_ = true;

    LOG_INFO("[CATALOG] {} downloading {} ...", fileName_, url.toString());

    if (!nam_)
        nam_ = new QNetworkAccessManager(this);
    QNetworkReply *reply = nam_->get(dumpRequest(url));
    disableSslVerification(reply);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() {
        PendingFetch result;
        const int status =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        result.body = reply->readAll();
        result.ok = reply->error() == QNetworkReply::NoError && !result.body.isEmpty();
        if (!result.ok) {
            result.error = status > 0
                ? QStringLiteral("HTTP %1").arg(status)
                : reply->errorString();
            if (result.error.isEmpty())
                result.error = QStringLiteral("empty answer");
        }
        reply->deleteLater();

        LOG_INFO("[CATALOG] {} \u2192 {} ({} bytes, {})",
                 fileName_, result.ok ? "ok" : "FAIL",
                 result.body.size(),
                 result.ok ? "" : result.error);

        finishWaiters(result);
    });
}

void CatalogDump::downloadMany(
    const QVector<QUrl> &urls,
    std::function<void(QHash<QString, QByteArray> bodies)> done)
{
    if (urls.isEmpty()) {
        LOG_WARN("[CATALOG] {} downloadMany called with empty URL list", fileName_);
        if (done)
            done({});
        return;
    }
    if (!nam_)
        nam_ = new QNetworkAccessManager(this);

    LOG_INFO("[CATALOG] {} downloadMany: {} URLs", fileName_, urls.size());

    struct Many : ManyContext {
        QHash<QString, QByteArray> bodies;
        int left = 0;
        int total = 0;
        std::function<void(QHash<QString, QByteArray>)> done;
    };
    auto many = std::make_shared<Many>();
    many->left = urls.size();
    many->total = urls.size();
    many->done = std::move(done);
    liveMany_.append(many);

    for (const QUrl &url : urls) {
        QNetworkReply *reply = nam_->get(dumpRequest(url));
        disableSslVerification(reply);
        connect(reply, &QNetworkReply::finished, this, [many, reply, url]() {
            const QByteArray body = reply->readAll();
            const int status = reply->attribute(
                QNetworkRequest::HttpStatusCodeAttribute).toInt();
            const bool ok = reply->error() == QNetworkReply::NoError && !body.isEmpty();
            LOG_INFO("[CATALOG] {} downloadMany {} \u2192 {} ({} bytes{}{})",
                     many->done ? "active" : "cancelled",
                     url.toString(), ok ? "ok" : "FAIL",
                     body.size(),
                     ok ? "" : QStringLiteral(", "),
                     ok ? "" : (status > 0 ? QString::number(status) : reply->errorString()));
            if (ok)
                many->bodies.insert(url.toString(), body);
            reply->deleteLater();
            if (--many->left == 0 && many->live && many->done)
                many->done(many->bodies);
        });
    }
}

void CatalogDump::cancel()
{
    // Ожидающие уходят, полёт остаётся: см. fetching_.
    waiters_.clear();
    for (const std::shared_ptr<ManyContext> &many : liveMany_)
        many->live = false;
    liveMany_.clear();
}

void CatalogDump::finishWaiters(const PendingFetch &result)
{
    fetching_ = false;
    const QVector<std::function<void(bool, QByteArray, QString)>> waiters = waiters_;
    waiters_.clear();
    for (const auto &waiter : waiters)
        if (waiter)
            waiter(result.ok, result.body, result.error);
}
