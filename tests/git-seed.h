#pragma once
#ifndef GMPCTestGitSeedH
#define GMPCTestGitSeedH

/**
 * @file git-seed.h
 * @brief Настоящий локальный git-репозиторий для тестов.
 *
 * Проверяется поведение git, а его не смоделируешь строкой: клон, pull и
 * ls-remote должны ответить по-настоящему.  Поэтому рядом поднимается голый
 * репозиторий с одним коммитом, а адрес из реестра переписывается на него
 * через url.<file://…>.insteadOf и GIT_ALLOW_PROTOCOL=file: git работает как с
 * настоящим удалённым репозиторием и не отправляет наружу ни одного пакета.
 */

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QString>
#include <QStringList>

namespace GitSeed {

/// Есть ли git в PATH; без него тестам, которым он нужен, делать нечего.
inline bool available()
{
    return !QStandardPaths::findExecutable(QStringLiteral("git")).isEmpty();
}

/// Запускает git и ждёт; возвращает код возврата, -1 если не завершился.
inline int run(const QString &dir, const QStringList &args)
{
    QProcess git;
    git.setProcessChannelMode(QProcess::MergedChannels);
    if (!dir.isEmpty())
        git.setWorkingDirectory(dir);
    git.start(QStringLiteral("git"), args);
    if (!git.waitForFinished(30000)) {
        git.kill();
        git.waitForFinished(2000);
        return -1;
    }
    return git.exitCode();
}

/**
 * Голый репозиторий в @p barePath: одна ветка main и один коммит с README.md
 * (признак «клон на диске») и rock.m3u (то, что скан ищет в корне).  Родительский
 * каталог создаётся сам; HEAD такого репозитория стабилен, и тест может считать
 * его сколько угодно раз.
 */
inline bool repo(const QString &barePath)
{
    QDir().mkpath(QFileInfo(barePath).path());
    if (run(QString(), {QStringLiteral("init"), QStringLiteral("--bare"),
                        QStringLiteral("--quiet"), barePath}) != 0)
        return false;
    // Головому репозиторию надо указать ветку: по умолчанию git берёт ту, что
    // настроена у пользователя, а clone/pull ниже считают её с main.
    if (run(QString(), {QStringLiteral("--git-dir=") + barePath,
                        QStringLiteral("symbolic-ref"), QStringLiteral("HEAD"),
                        QStringLiteral("refs/heads/main")}) != 0)
        return false;

    const QString work = barePath + QStringLiteral("-work");
    QDir().mkpath(QFileInfo(work).path());
    if (run(QString(), {QStringLiteral("clone"), QStringLiteral("--quiet"),
                        barePath, work}) != 0)
        return false;

    const auto put = [&work](const char *name, const QByteArray &body) {
        QFile f(work + QLatin1Char('/') + QString::fromLatin1(name));
        if (!f.open(QIODevice::WriteOnly))
            return false;
        f.write(body);
        f.close();
        return true;
    };
    if (!put("README.md", QByteArrayLiteral("# seed catalog\n"))
        || !put("rock.m3u", QByteArrayLiteral("#EXTM3U\n"
                                              "#EXTINF:-1,Seed Wave\n"
                                              "http://seed.example/1.mp3\n")))
        return false;

    if (run(work, {QStringLiteral("add"), QStringLiteral("README.md"),
                   QStringLiteral("rock.m3u")}) != 0)
        return false;
    // Имя и почта автора в тестовой среде не настроены — подставляем свои,
    // иначе commit отказывается. Подпись выключается тем же `-c`: на машине,
    // где `commit.gpgsign=true`, а ключа в связке нет, коммит падал с «gpg
    // failed to sign the data» — тестовый посев не должен зависеть от того,
    // кто и как подписывает настоящие коммиты.
    if (run(work, {QStringLiteral("-c"), QStringLiteral("user.name=gmpc-qt tests"),
                   QStringLiteral("-c"), QStringLiteral("user.email=tests@gmpc-qt.invalid"),
                   QStringLiteral("-c"), QStringLiteral("commit.gpgsign=false"),
                   QStringLiteral("commit"), QStringLiteral("--quiet"),
                   QStringLiteral("-m"), QStringLiteral("seed")}) != 0)
        return false;
    return run(work, {QStringLiteral("push"), QStringLiteral("--quiet"),
                      QStringLiteral("origin"), QStringLiteral("main")}) == 0;
}

} // namespace GitSeed

#endif // GMPCTestGitSeedH
