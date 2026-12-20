/**
 * @file mpd-process.cpp
 * @brief Разбор argv и mpd.conf; платформенный поиск процесса MPD.
 *
 * Разбор намеренно отделён от разведки процессов: `splitCommandLine`,
 * `confPathFromArgs` и `musicDirectoryFromConf` — чистые функции, и именно в них
 * вся тонкость (кавычки, комментарии, блоки). платформенный код, наоборот, старается
 * быть плоским: он проверяется только сборкой под свою ОС.
 */

#include "mpd-process.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <algorithm>

#ifdef Q_OS_WIN
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace {

/// Имя исполняемого файла MPD в снимке процессов (Windows) и в /proc/<pid>/comm.
constexpr QLatin1String kProcessName{"mpd"};

/// Весь файл целиком; false — открыть не удалось (нет прав, нет файла, это каталог).
bool readAll(const QString &path, QByteArray &out)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return false;
    out = file.readAll();
    return true;
}

/// Текст mpd.conf: UTF-8 без BOM (так его требует и сам MPD, и docs/windows.md).
bool readConfText(const QString &path, QString &text)
{
    QByteArray raw;
    if (!readAll(path, raw))
        return false;
    if (raw.startsWith("\xEF\xBB\xBF"))
        raw.remove(0, 3);
    text = QString::fromUtf8(raw);
    return true;
}

/// Аргументы из `/proc/<pid>/cmdline`: NUL-разделитель, пустые поля отбрасываются.
QStringList splitNullList(const QByteArray &raw)
{
    QStringList out;
    int start = 0;
    for (int i = 0; i <= raw.size(); ++i) {
        if (i < raw.size() && raw.at(i) != '\0')
            continue;
        if (i > start)
            out << QString::fromLocal8Bit(raw.constData() + start, i - start);
        start = i + 1;
    }
    return out;
}

/** @brief Один токен mpd.conf, начиная с i (i продвигается за его конец).
 *
 *  Кавычки — не украшение: `music_directory "My Music"` без учёта кавычек дало бы
 *  путь «My» и каталог, которого нет. `\"` и `\\` внутри — экранирование MPD.
 */
QString confToken(const QString &text, int &i)
{
    const int n = text.size();
    if (i >= n)
        return {};

    if (text.at(i) == QLatin1Char('"')) {
        ++i;
        QString out;
        while (i < n) {
            const QChar c = text.at(i);
            if (c == QLatin1Char('\\') && i + 1 < n) {
                out += text.at(i + 1);
                i += 2;
                continue;
            }
            if (c == QLatin1Char('"')) {
                ++i;
                return out;
            }
            out += c;
            ++i;
        }
        return out;   // незакрытая кавычка: что дочитали, то и значение
    }

    QString out;
    while (i < n) {
        const QChar c = text.at(i);
        if (c.isSpace() || c == QLatin1Char('#') || c == QLatin1Char('{')
            || c == QLatin1Char('}'))
            break;
        out += c;
        ++i;
    }
    return out;
}

/// Скобки остатка строки: `{` открывает блок, `}` закрывает (однострочный блок — обе).
int braceDeltaToEndOfLine(const QString &text, int &i)
{
    int delta = 0;
    while (i < text.size() && text.at(i) != QLatin1Char('\n')) {
        const QChar c = text.at(i);
        if (c == QLatin1Char('#'))
            break;   // остаток строки — комментарий, скобок в нём нет
        if (c == QLatin1Char('"')) {
            // Кавычки пропускать: `zeroconf_name "MPD {salon}"` блок не открывает.
            ++i;
            while (i < text.size() && text.at(i) != QLatin1Char('"')
                   && text.at(i) != QLatin1Char('\n')) {
                if (text.at(i) == QLatin1Char('\\'))
                    ++i;
                ++i;
            }
            if (i < text.size() && text.at(i) == QLatin1Char('"'))
                ++i;
            continue;
        }
        if (c == QLatin1Char('{'))
            ++delta;
        else if (c == QLatin1Char('}'))
            --delta;
        ++i;
    }
    return delta;
}

} // namespace

namespace mpdprocess {

QStringList splitCommandLine(const QString &line)
{
    QStringList out;
    QString token;
    bool inQuotes = false;
    bool quoted = false;

    for (int i = 0; i < line.size(); ++i) {
        const QChar c = line.at(i);
        if (inQuotes) {
            if (c == QLatin1Char('"'))
                inQuotes = false;
            else
                token += c;
        } else if (c == QLatin1Char('"')) {
            inQuotes = true;
            quoted = true;
        } else if (c == QLatin1Char('\\') && i + 1 < line.size()
                   && line.at(i + 1) == QLatin1Char('"')) {
            token += QLatin1Char('"');
            ++i;
        } else if (c.isSpace()) {
            if (quoted || !token.isEmpty())
                out << token;
            token.clear();
            quoted = false;
        } else {
            token += c;
        }
    }

    if (quoted || !token.isEmpty())
        out << token;
    return out;
}

QString confPathFromArgs(const QStringList &args)
{
    for (int i = 0; i < args.size(); ++i) {
        const QString &arg = args.at(i);

        // Новый MPD: конфиг позиционный. Старый: -c FILE / --config=FILE.
        if (arg == QLatin1String("-c") || arg == QLatin1String("--config"))
            return i + 1 < args.size() ? args.at(i + 1) : QString();
        if (arg.startsWith(QLatin1String("--config=")))
            return arg.mid(9);
        if (arg.startsWith(QLatin1String("-c")) && arg.size() > 2)
            return arg.mid(2);

        if (arg.startsWith(QLatin1Char('-')))
            continue;   // флаг (--verbose, --no-daemon, --kill) — не путь
        return arg;
    }
    return {};
}

QString musicDirectoryFromConf(const QString &text)
{
    int i = 0;
    int depth = 0;

    while (i < text.size()) {
        while (i < text.size() && text.at(i).isSpace())
            ++i;
        if (i >= text.size())
            break;

        if (text.at(i) == QLatin1Char('#')) {
            while (i < text.size() && text.at(i) != QLatin1Char('\n'))
                ++i;
            continue;
        }
        if (text.at(i) == QLatin1Char('}')) {   // закрыл блок, открывавшийся раньше
            --depth;
            if (depth < 0)
                depth = 0;
            ++i;
            continue;
        }

        const int lineStart = i;
        const int depthAtKey = depth;
        const QString key = confToken(text, i);
        if (key.isEmpty()) {
            i = lineStart + 1;   // символ не разобрали — идём дальше, не зацикливаясь
            continue;
        }

        // Значение обязано стоять на той же строке: перевод строки заканчивает
        // параметр, а `#` после ключа — комментарий, а не значение.
        QString value;
        int openedHere = 0;
        int j = i;
        while (j < text.size() && (text.at(j) == QLatin1Char(' ')
                                   || text.at(j) == QLatin1Char('\t')))
            ++j;
        if (j < text.size()) {
            const QChar c = text.at(j);
            if (c == QLatin1Char('{')) {
                i = j + 1;
                openedHere = 1;   // открывающую скобку съели здесь — учти её
            } else if (c != QLatin1Char('\n') && c != QLatin1Char('\r')
                       && c != QLatin1Char('#')) {
                i = j;
                value = confToken(text, i);
            }
        }

        depth = qMax(0, depth + openedHere + braceDeltaToEndOfLine(text, i));

        // Только верхний уровень: внутри `audio_output { … }` своих параметров
        // десяток, и имя какого-нибудь из них когда-нибудь совпадёт с нашим.
        if (depthAtKey == 0 && !value.isEmpty()
            && key.compare(QLatin1String("music_directory"), Qt::CaseInsensitive) == 0)
            return value;
    }

    return {};
}

MpdProcessInfo discoverInProc(const QString &procRoot)
{
    MpdProcessInfo info;
    QStringList notes;

    QDir proc(procRoot);
    if (!proc.exists()) {
        info.note = QStringLiteral("%1 is not readable").arg(procRoot);
        return info;
    }

    QList<qint64> pids;
    const QStringList entries = proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : entries) {
        bool ok = false;
        const qint64 pid = name.toLongLong(&ok);
        if (ok)
            pids << pid;
    }
    // Порядок должен быть предсказуем: у машины может быть два экземпляра MPD, и
    // побеждать должен меньший pid, а не тот, что первым выдала файловая система.
    std::sort(pids.begin(), pids.end());

    for (const qint64 pid : pids) {
        const QString dir = proc.absolutePath() + QLatin1Char('/')
                          + QString::number(pid);

        QByteArray comm;
        if (!readAll(dir + QStringLiteral("/comm"), comm))
            continue;
        if (QString::fromLocal8Bit(comm).trimmed().compare(kProcessName,
                                                           Qt::CaseInsensitive) != 0)
            continue;

        if (!info.found) {
            info.found = true;
            info.pid = pid;
            info.exePath = QFile::symLinkTarget(dir + QStringLiteral("/exe"));
        }

        QByteArray raw;
        QStringList args;
        if (readAll(dir + QStringLiteral("/cmdline"), raw))
            args = splitNullList(raw);
        if (!args.isEmpty())
            args.removeFirst();   // argv[0] — сама программа, не аргумент

        const QString conf = confPathFromArgs(args);
        if (conf.isEmpty()) {
            notes << QStringLiteral("pid %1 has no config path in its command line")
                         .arg(pid);
            continue;
        }

        const QString cwd = QFile::symLinkTarget(dir + QStringLiteral("/cwd"));
        const QString root = QFile::symLinkTarget(dir + QStringLiteral("/root"));

        // Путь в argv мог быть относительным (база — CWD процесса), а сам процесс —
        // сидеть в chroot или контейнере: тогда для нас те же пути лежат под
        // /proc/<pid>/root.
        auto withPrefix = [&](const QString &prefix) {
            QString path = conf;
            if (QDir::isRelativePath(path) && !cwd.isEmpty())
                path = cwd + QLatin1Char('/') + path;
            if (!prefix.isEmpty())
                path = prefix + QLatin1Char('/') + path;
            return QDir::cleanPath(path);
        };

        QString prefix;
        QString confPath = withPrefix(prefix);
        QString text;
        if (!readConfText(confPath, text)) {
            if (root.isEmpty() || root == QLatin1String("/")) {
                notes << QStringLiteral("cannot read %1").arg(confPath);
                continue;
            }
            prefix = root;
            confPath = withPrefix(prefix);
            if (!readConfText(confPath, text)) {
                notes << QStringLiteral("cannot read %1").arg(confPath);
                continue;
            }
        }

        QString music = musicDirectoryFromConf(text);
        if (music.isEmpty()) {
            notes << QStringLiteral("%1 sets no music_directory").arg(confPath);
            continue;
        }

        // MPD не раскрывает `~` и разрешает относительный путь от CWD процесса
        // (после демонизации это «/» — src/unix/Daemon.cxx), а не от конфига.
        if (QDir::isRelativePath(music) && !cwd.isEmpty())
            music = cwd + QLatin1Char('/') + music;
        if (!prefix.isEmpty() && QDir::isAbsolutePath(music))
            music = prefix + QLatin1Char('/') + music;
        music = QDir::cleanPath(music);

        // Чтец этого пути всё равно проверит файлы (PlayerLocality::classify), но
        // несуществующий каталог отсекаем здесь: он значит, что путь виден только
        // внутри процесса (чужой namespace, неподмонитированный диск), а не у нас.
        if (!QFileInfo::exists(music)) {
            notes << QStringLiteral("%1 does not exist here").arg(music);
            continue;
        }

        info.confPath = confPath;
        info.musicDirectory = music;
        info.note = notes.join(QStringLiteral("; "));
        return info;
    }

    if (!info.found)
        notes << QStringLiteral("no running mpd process under %1").arg(procRoot);
    info.note = notes.join(QStringLiteral("; "));
    return info;
}

#ifdef Q_OS_WIN
namespace {

/// Полный путь исполняемого файла процесса; пусто — процесс чужой или уже умер.
QString processImagePath(DWORD pid)
{
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr)
        return {};

    wchar_t buffer[4096];
    DWORD chars = DWORD(sizeof(buffer) / sizeof(buffer[0]));
    QString path;
    if (QueryFullProcessImageNameW(process, 0, buffer, &chars))
        path = QDir::fromNativeSeparators(QString::fromWCharArray(buffer, int(chars)));
    CloseHandle(process);
    return path;
}

/** @brief Конфиги, названные в командных строках служб, чей исполняемый файл — mpd.exe.
 *
 *  У службы argv лежит в реестре (`ImagePath`) — это ровно те аргументы, с какими
 *  MPD и запустился, то есть тот же источник истины, что `/proc/<pid>/cmdline` на
 *  Linux. Обход всех служб вместо поиска по имени «MPD»: установщики называют её
 *  по-разному («MPD», «mpd», «Music Player Daemon»).
 */
QStringList serviceConfPaths()
{
    QStringList out;

    HKEY services = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services", 0,
                      KEY_READ, &services) != ERROR_SUCCESS)
        return out;

    for (DWORD index = 0;; ++index) {
        wchar_t keyName[256];
        DWORD nameChars = DWORD(sizeof(keyName) / sizeof(keyName[0]));
        if (RegEnumKeyExW(services, index, keyName, &nameChars, nullptr, nullptr,
                          nullptr, nullptr) != ERROR_SUCCESS)
            break;

        HKEY service = nullptr;
        if (RegOpenKeyExW(services, keyName, 0, KEY_READ, &service) != ERROR_SUCCESS)
            continue;

        wchar_t value[1024] = {};   // обнулён: терминатора в реестре может не быть
        DWORD type = 0;
        DWORD bytes = DWORD(sizeof(value) - sizeof(wchar_t));
        if (RegQueryValueExW(service, L"ImagePath", nullptr, &type,
                             reinterpret_cast<LPBYTE>(value), &bytes) == ERROR_SUCCESS
            && (type == REG_SZ || type == REG_EXPAND_SZ)) {
            const QStringList args = splitCommandLine(QString::fromWCharArray(value));
            if (!args.isEmpty()
                && QFileInfo(QDir::fromNativeSeparators(args.first()))
                       .completeBaseName()
                       .compare(kProcessName, Qt::CaseInsensitive) == 0) {
                const QString conf = confPathFromArgs(args.mid(1));
                if (!conf.isEmpty())
                    out << QDir::fromNativeSeparators(conf);
            }
        }
        RegCloseKey(service);
    }

    RegCloseKey(services);
    return out;
}

} // namespace

MpdProcessInfo discover()
{
    MpdProcessInfo info;
    QStringList notes;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        info.note = QStringLiteral("CreateToolhelp32Snapshot failed (%1)")
                        .arg(GetLastError());
        return info;
    }

    DWORD pid = 0;
    PROCESSENTRY32W entry;
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            if (QString::fromWCharArray(entry.szExeFile)
                    .compare(QLatin1String("mpd.exe"), Qt::CaseInsensitive) == 0) {
                pid = entry.th32ProcessID;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);

    if (pid == 0) {
        info.note = QStringLiteral("no running mpd.exe process");
        return info;
    }
    info.found = true;
    info.pid = qint64(pid);
    info.exePath = processImagePath(pid);

    // Порядок кандидатов — от точного к общему: сперва то, что названо в командной
    // строке службы, потом типовые места. Каждый обязан и читаться, и содержать
    // music_directory, который существует, а окончательный вердикт всё равно за
    // проверкой файлов.
    QStringList candidates = serviceConfPaths();
    if (!info.exePath.isEmpty())
        candidates << QFileInfo(info.exePath).absolutePath() + QStringLiteral("/mpd.conf");
    const QByteArray programData = qgetenv("PROGRAMDATA");
    if (!programData.isEmpty())
        candidates << QString::fromLocal8Bit(programData)
                          + QStringLiteral("/mpd/mpd.conf");
    candidates << QDir::homePath() + QStringLiteral("/mpd.conf");

    for (const QString &candidate : candidates) {
        const QString confPath = QDir::cleanPath(candidate);
        QString text;
        if (!readConfText(confPath, text)) {
            notes << QStringLiteral("cannot read %1").arg(confPath);
            continue;
        }
        QString music = musicDirectoryFromConf(text);
        if (music.isEmpty()) {
            notes << QStringLiteral("%1 sets no music_directory").arg(confPath);
            continue;
        }
        // Относительный путь MPD разрешает от CWD процесса, а у службы это каталог
        // System32 — взят каталог конфига как тот, где библиотеку и ждут.
        if (QDir::isRelativePath(music))
            music = QFileInfo(confPath).absolutePath() + QLatin1Char('/') + music;
        music = QDir::cleanPath(music);
        if (!QFileInfo::exists(music)) {
            notes << QStringLiteral("%1 does not exist here").arg(music);
            continue;
        }

        info.confPath = confPath;
        info.musicDirectory = music;
        info.note = notes.join(QStringLiteral("; "));
        return info;
    }

    info.note = notes.join(QStringLiteral("; "));
    return info;
}

#else

MpdProcessInfo discover()
{
#ifdef Q_OS_LINUX
    return discoverInProc(QStringLiteral("/proc"));
#else
    // Ни /proc, ни снимка процессов: выдумывать нечем, путь пусть скажет человек.
    MpdProcessInfo info;
    info.note = QStringLiteral("finding the MPD process is not implemented on this platform");
    return info;
#endif
}

#endif

} // namespace mpdprocess
