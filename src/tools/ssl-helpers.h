#pragma once

/** @file ssl-helpers.h
 *  @brief Windows-only SSL certificate verification workaround.
 *
 *  On Windows, Qt 6's Schannel backend may fail to locate the system CA
 *  bundle, causing every HTTPS request to abort with SslHandshakeFailedError.
 *  This inline connects a QNetworkReply's sslErrors signal to
 *  ignoreSslErrors(), allowing connections to proceed without CA verification.
 *
 *  Call right after every QNetworkAccessManager::get()/head()/post().
 */

#include <QNetworkReply>

#ifdef Q_OS_WIN
#include <QSslError>
inline void disableSslVerification(QNetworkReply *reply)
{
    // &QNetworkReply::ignoreSslErrors is ambiguous since Qt 6.9
    // (two overloads), so a lambda disambiguates cleanly.
    QObject::connect(reply, &QNetworkReply::sslErrors,
                     reply, [reply](const QList<QSslError> &) {
                         reply->ignoreSslErrors();
                     });
}
#else
inline void disableSslVerification(QNetworkReply *) {}
#endif
