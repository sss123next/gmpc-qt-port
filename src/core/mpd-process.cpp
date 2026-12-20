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

#include "tools/log.h"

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

// ── NtQueryInformationProcess для чтения командной строки чужого процесса ──
// Объявляем вручную (а не через winternl.h): MinGW-кросс-компилятор не всегда
// предоставляет эти структуры, а в MSVC они тоже опциональны.

typedef LONG NTSTATUS;

typedef struct _PROCESS_BASIC_INFORMATION {
    NTSTATUS ExitStatus;
    PVOID    PebBaseAddress;
    ULONG_PTR AffinityMask;
    LONG     BasePriority;
    ULONG_PTR UniqueProcessId;
    ULONG_PTR InheritedFromUniqueProcessId;
} PROCESS_BASIC_INFORMATION;

typedef struct _UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR  Buffer;
} UNICODE_STRING;

typedef struct _RTL_USER_PROCESS_PARAMETERS {
    BYTE           Reserved1[16];
    PVOID          Reserved2[10];
    UNICODE_STRING ImagePathName;
    UNICODE_STRING CommandLine;
} RTL_USER_PROCESS_PARAMETERS, *PRTL_USER_PROCESS_PARAMETERS;

typedef struct _PEB_LDR_DATA { BYTE Reserved1[8]; PVOID Reserved2[3]; } PEB_LDR_DATA, *PPEB_LDR_DATA;

typedef struct _PEB {
    BYTE              Reserved1[2];
    BYTE              BeingDebugged;
    BYTE              Reserved2[1];
    PVOID             Reserved3[2];
    PPEB_LDR_DATA     Ldr;
    PRTL_USER_PROCESS_PARAMETERS ProcessParameters;
} PEB, *PPEB;

// NtQueryInformationProcess из ntdll.
static NTSTATUS (WINAPI *pNtQueryInformationProcess)(
    HANDLE, DWORD, PVOID, ULONG, PULONG) = nullptr;
static bool ntApiLoaded = false;
static bool loadNtApi()
{
    if (ntApiLoaded)
        return pNtQueryInformationProcess != nullptr;
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll)
        pNtQueryInformationProcess = reinterpret_cast<decltype(pNtQueryInformationProcess)>(
            GetProcAddress(ntdll, "NtQueryInformationProcess"));
    ntApiLoaded = true;
    return pNtQueryInformationProcess != nullptr;
}

/** @brief Командная строка запущенного процесса; пусто — нет прав или ошибка.
 *
 *  Читает PEB через NtQueryInformationProcess + ReadProcessMemory. Позволяет
 *  узнать, с каким относительным конфигом был запущен MPD, — Windows-аналог
 *  /proc/<pid>/cmdline. */
QString processCommandLine(DWORD pid)
{
    if (!loadNtApi())
        return {};

    HANDLE process = OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, pid);
    if (process == nullptr)
        return {};

    PROCESS_BASIC_INFORMATION pbi;
    ULONG size = 0;
    if (pNtQueryInformationProcess(process, 0, &pbi, sizeof(pbi), &size) < 0
        || pbi.PebBaseAddress == nullptr) {
        CloseHandle(process);
        return {};
    }

    PEB peb;
    SIZE_T readBytes = 0;
    if (!ReadProcessMemory(process, pbi.PebBaseAddress, &peb, sizeof(peb), &readBytes)
        || readBytes != sizeof(peb)
        || peb.ProcessParameters == nullptr) {
        CloseHandle(process);
        return {};
    }

    RTL_USER_PROCESS_PARAMETERS params;
    if (!ReadProcessMemory(process, peb.ProcessParameters, &params,
                           sizeof(params), &readBytes)
        || readBytes != sizeof(params)) {
        CloseHandle(process);
        return {};
    }

    // Длина CommandLine в байтах, включая терминатор.
    const int len = int(params.CommandLine.Length);
    if (len <= 0 || len > 32768) {
        CloseHandle(process);
        return {};
    }

    QByteArray buf(len, '\0');
    if (!ReadProcessMemory(process, params.CommandLine.Buffer, buf.data(),
                           size_t(len), &readBytes)
        || int(readBytes) != len) {
        CloseHandle(process);
        return {};
    }

    CloseHandle(process);
    return QString::fromWCharArray(
        reinterpret_cast<const wchar_t *>(buf.constData()), len / int(sizeof(wchar_t)));
}

} // namespace

/** @brief Конфиги, названные в командных строках служб, чей исполняемый файл — mpd.exe.
 *
 *  У службы argv лежит в реестре (`ImagePath`) — это ровно те аргументы, с какими
 *  MPD и запустился, то есть тот же источник истины, что `/proc/<pid>/cmdline` на
 *  Linux. Обход всех служб вместо поиска по имени «MPD»: установщики называют её
 *  по-разному («MPD», «mpd», «Music Player Daemon»).
 *
 *  Если в аргументах службы путь к конфигу относительный (например, просто
 *  «mpd.conf»), он разрешается относительно каталога исполняемого файла — так
 *  работает и сам MPD, и sc.exe при register.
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
            const QString imagePath = QString::fromWCharArray(value);
            const QStringList args = splitCommandLine(imagePath);
            if (!args.isEmpty()
                && QFileInfo(QDir::fromNativeSeparators(args.first()))
                       .completeBaseName()
                       .compare(kProcessName, Qt::CaseInsensitive) == 0) {
                const QString exeDir = QFileInfo(QDir::fromNativeSeparators(args.first())).absolutePath();
                QString conf = confPathFromArgs(args.mid(1));
                // Относительный путь конфига разрешаем от каталога mpd.exe — в точности
                // как это делает сам MPD: argv[0] + относительный conf → его CWD.
                if (!conf.isEmpty() && QDir::isRelativePath(conf))
                    conf = exeDir + QLatin1Char('/') + conf;
                LOG_INFO("mpd serviceConfPaths: service '{}' ImagePath='{}' → config='{}'",
                         QString::fromWCharArray(keyName), imagePath, conf);
                if (!conf.isEmpty())
                    out << QDir::fromNativeSeparators(conf);
            }
        }
        RegCloseKey(service);
    }

    RegCloseKey(services);
    return out;
}

MpdProcessInfo discover()
{
    MpdProcessInfo info;
    QStringList notes;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        info.note = QStringLiteral("CreateToolhelp32Snapshot failed (%1)")
                        .arg(GetLastError());
        LOG_INFO("mpd discover: snapshot failed — {}", info.note);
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
        LOG_INFO("mpd discover: no mpd.exe found in process snapshot");
        return info;
    }
    info.found = true;
    info.pid = qint64(pid);
    info.exePath = processImagePath(pid);
    LOG_INFO("mpd discover: found mpd.exe pid={} exePath={}", pid,
             info.exePath.isEmpty() ? QStringLiteral("(empty)") : info.exePath);

    // ── Прямой путь: читаем командную строку процесса (аналог /proc/pid/cmdline) ──
    // Это гораздо точнее, чем гадать по реестру служб или типовым путям: мы видим
    // буквально argv, с которым запущен именно этот экземпляр mpd.exe.
    const QString cmdLine = processCommandLine(pid);
    if (!cmdLine.isEmpty()) {
        LOG_INFO("mpd discover: command line from PEB: {}", cmdLine);
        const QStringList args = splitCommandLine(cmdLine);
        QStringList mpdArgs;
        if (args.size() > 1)
            mpdArgs = args.mid(1);   // args[0] — сам exe, пропускаем
        const QString confFromArgs = confPathFromArgs(mpdArgs);
        if (!confFromArgs.isEmpty()) {
            // Разрешаем относительный путь от каталога exe (для службы CWD = System32,
            // но конфиг обычно рядом с mpd.exe, а не в System32).
            QString confPath = confFromArgs;
            const QString exeDir = QFileInfo(info.exePath).absolutePath();
            if (QDir::isRelativePath(confPath) && !exeDir.isEmpty())
                confPath = exeDir + QLatin1Char('/') + confPath;
            confPath = QDir::cleanPath(confPath);
            LOG_INFO("mpd discover: config from process argv: {}", confPath);

            QString text;
            if (readConfText(confPath, text)) {
                QString music = musicDirectoryFromConf(text);
                if (!music.isEmpty()) {
                    LOG_INFO("mpd discover:   music_directory raw: {}", music);
                    const bool wasRelative = QDir::isRelativePath(music);
                    if (wasRelative)
                        music = QFileInfo(confPath).absolutePath() + QLatin1Char('/') + music;
                    music = QDir::cleanPath(music);
                    LOG_INFO("mpd discover:   music_directory resolved: {} (was relative: {})",
                             music, wasRelative);
                    if (QFileInfo::exists(music)) {
                        info.confPath = confPath;
                        info.musicDirectory = music;
                        info.note = notes.join(QStringLiteral("; "));
                        LOG_INFO("mpd discover: ✓ success from process argv — conf={}, music={}",
                                 confPath, music);
                        return info;
                    }
                    notes << QStringLiteral("%1 does not exist here").arg(music);
                    LOG_INFO("mpd discover:   — music directory does not exist");
                } else {
                    notes << QStringLiteral("%1 sets no music_directory").arg(confPath);
                    LOG_INFO("mpd discover:   — no music_directory found");
                }
            } else {
                notes << QStringLiteral("cannot read %1").arg(confPath);
                LOG_INFO("mpd discover:   — cannot read config from process argv");
            }
        } else {
            LOG_INFO("mpd discover: no config path in process command line");
            notes << QStringLiteral("no config path in process command line");
        }
    } else {
        LOG_INFO("mpd discover: could not read process command line (falling back to candidates)");
        notes << QStringLiteral("could not read command line via PEB");
    }

    // ── Обходной путь: службы, типовые пути ──
    // Этот блок — fallback на случай, если processCommandLine не сработала (нет прав,
    // PEB недоступен, процесс 64→32 битный). Тогда пытаемся угадать конфиг по реестру
    // служб и стандартным расположениям.
    QStringList candidates = serviceConfPaths();
    if (!info.exePath.isEmpty())
        candidates << QFileInfo(info.exePath).absolutePath() + QStringLiteral("/mpd.conf");
    const QByteArray programData = qgetenv("PROGRAMDATA");
    if (!programData.isEmpty())
        candidates << QString::fromLocal8Bit(programData)
                          + QStringLiteral("/mpd/mpd.conf");
    // %APPDATA%/mpd/mpd.conf — стандартный per-user путь (XDG_CONFIG_HOME на Windows).
    const QByteArray appData = qgetenv("APPDATA");
    if (!appData.isEmpty())
        candidates << QString::fromLocal8Bit(appData)
                          + QStringLiteral("/mpd/mpd.conf");
    candidates << QDir::homePath() + QStringLiteral("/mpd.conf");

    LOG_INFO("mpd discover: {} candidate(s) for mpd.conf", candidates.size());
    for (const QString &candidate : candidates) {
        const QString confPath = QDir::cleanPath(candidate);
        LOG_INFO("mpd discover: trying config path: {}", confPath);
        QString text;
        if (!readConfText(confPath, text)) {
            notes << QStringLiteral("cannot read %1").arg(confPath);
            LOG_INFO("mpd discover:   — cannot read");
            continue;
        }
        QString music = musicDirectoryFromConf(text);
        if (music.isEmpty()) {
            notes << QStringLiteral("%1 sets no music_directory").arg(confPath);
            LOG_INFO("mpd discover:   — no music_directory found");
            continue;
        }
        LOG_INFO("mpd discover:   music_directory raw: {}", music);
        // Относительный путь MPD разрешает от CWD процесса, а у службы это каталог
        // System32 — взят каталог конфига как тот, где библиотеку и ждут.
        const bool wasRelative = QDir::isRelativePath(music);
        if (wasRelative)
            music = QFileInfo(confPath).absolutePath() + QLatin1Char('/') + music;
        music = QDir::cleanPath(music);
        LOG_INFO("mpd discover:   music_directory resolved: {} (was relative: {})",
                 music, wasRelative);
        if (!QFileInfo::exists(music)) {
            notes << QStringLiteral("%1 does not exist here").arg(music);
            LOG_INFO("mpd discover:   — directory does not exist on this machine");
            continue;
        }

        info.confPath = confPath;
        info.musicDirectory = music;
        info.note = notes.join(QStringLiteral("; "));
        LOG_INFO("mpd discover: ✓ success — conf={}, music={}", confPath, music);
        return info;
    }

    info.note = notes.join(QStringLiteral("; "));
    LOG_INFO("mpd discover: no working config found — notes: {}", info.note);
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
