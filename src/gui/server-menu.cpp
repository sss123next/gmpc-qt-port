#include "server-menu.h"

#include "core/config.h"
#include "core/connection-target.h"
#include "core/connection.h"
#include "core/mpd-commands.h"

#include <QAction>
#include <QMenu>
#include <QPointer>

ServerMenu::ServerMenu(Connection *conn, MpdCommands *cmds, ConnectionTarget *target,
                       QObject *parent)
    : QObject(parent), conn_(conn), cmds_(cmds), target_(target)
{
    // Relay async database update results to our signals
    connect(cmds_, &MpdCommands::databaseUpdateStarted, this,
            [this](int jobId, bool /*isRescan*/) {
        if (jobId < 0)
            emit statusMessage(tr("Database update failed — not connected?"));
        else
            emit databaseOperationStarted(jobId);
    });
}

QString ServerMenu::title()
{
    return tr("&Server");
}

void ServerMenu::populate(QMenu *menu)
{
    QAction *updateAct = menu->addAction(tr("Update Database"));
    connect(updateAct, &QAction::triggered, this, [this] {
        cmds_->updateDatabase();
    });

    QAction *rescanAct = menu->addAction(tr("Rescan Database"));
    connect(rescanAct, &QAction::triggered, this, [this] {
        cmds_->rescanDatabase();
    });

    menu->addSeparator();

    // ── Чей адрес действителен ────────────────────────────────────────────
    //
    // Переключатель переехал из меню «File»: исполняет его тот пункт «Connect»,
    // который живёт здесь, а выбор адреса в соседнем меню выглядел настройкой,
    // а не намерением — и отвечало за него теперь два места.  В трей попадает тем
    // же `populate()`: сменить сервер, не разворачивая окно, ровно за тем же,
    // ради чего там висит «Disconnect».
    //
    // Галка ставится по состоянию на момент открытия: профили и выбор пишутся из
    // окна настроек, которое могло быть открыто и закрыто, пока меню молчало.
    QMenu *ownerMenu = menu->addMenu(tr("Connection"));
    connect(ownerMenu, &QMenu::aboutToShow, this,
            [this, ownerMenu] { fillOwners(ownerMenu); });
    connect(ownerMenu, &QMenu::triggered, this, [this](QAction *act) {
        // Данные есть у всех пунктов, кроме разделителя и служебного «нет
        // профилей» — те погашены и досюда не доходят.  Пустое имя — не отсутствие
        // данных, а ручной режим: проверить `isValid()` нельзя.
        emit ownerSelected(act->data().toString());
    });

    QAction *connectAct = menu->addAction(tr("&Connect"));
    connect(connectAct, &QAction::triggered, this, [this] {
        emit connectRequested();
    });

    QAction *disconnectAct = menu->addAction(tr("&Disconnect"));
    connect(disconnectAct, &QAction::triggered, this, [this] {
        conn_->disconnect();
    });

    // Выходы сервера — те же тумблеры, что в окне настроек: решение принял, оно
    // уже на сервере.  Список наливается при каждом открытии подменю, а не один
    // раз при построении меню: живет он у MPD — состав меняют рестарт сервера и
    // переподключение, а состояние щёлкает любой другой клиент.  Перечитывать по
    // сигналу `connected` было бы ничем не лучше для глаза и дороже для сети:
    // открытие подменю стоит одно короткое чтение, зато список не успевает
    // устареть ни при каком переподключении — даже при том, что случилось, когда
    // меню было закрыто и перестраивать было нечего.
    QMenu *outputsMenu = menu->addMenu(tr("Audio &Outputs"));
    connect(outputsMenu, &QMenu::aboutToShow, this,
            [this, outputsMenu] { fillOutputs(outputsMenu); });

    // Вне соединения индексировать нечего и отключаться не от чего.  Считается по
    // сигналам соединения, а не по состоянию другого меню: меню в трее и в строке
    // меню включаются вместе, потому что слушают один и тот же сигнал.
    //
    // Подменю владельцев адреса в этом списке нет намеренно: адрес выбирают и
    // вне соединения — оно затем из выбранного адреса себя и заводит.  Гасить его
    // значило бы лишить трей единственного способа подключиться к другому серверу.
    const auto setConnected =
        [updateAct, rescanAct, connectAct, disconnectAct, outputsMenu](bool on) {
        updateAct->setEnabled(on);
        rescanAct->setEnabled(on);
        disconnectAct->setEnabled(on);
        connectAct->setEnabled(!on);
        outputsMenu->setEnabled(on);
        // Сброс, а не только гашение: оставленные галки наврали бы в меню,
        // которое открыли после reconnect, если перечитать список оно не успело.
        if (!on)
            outputsMenu->clear();
    };
    connect(conn_, &Connection::connected, menu,
            [setConnected] { setConnected(true); });
    connect(conn_, &Connection::disconnected, menu,
            [setConnected] { setConnected(false); });
    setConnected(conn_->isConnected());

    menu->addSeparator();

    QAction *infoAct = menu->addAction(tr("Server &Information..."));
    connect(infoAct, &QAction::triggered, this, [this] {
        emit serverInfoRequested();
    });
}

void ServerMenu::fillOwners(QMenu *menu)
{
    menu->clear();

    const QList<ConnectionProfile> profiles = Config::instance().profiles();
    const QString active = target_->activeProfile();

    QAction *manualAct = menu->addAction(tr("Manual settings"));
    manualAct->setCheckable(true);
    manualAct->setChecked(active.isEmpty());
    manualAct->setToolTip(tr("Address from Preferences → Connection "
                             "(and MPD_HOST/MPD_PORT when they are empty)"));
    manualAct->setData(QString());   // пустое имя = ручной режим

    // Второй служебный владелец: адрес целиком дают `MPD_*`. Пункт есть всегда,
    // даже когда переменные молчат, — выбор обязан переживать их исчезновение:
    // пропавший пункт унёс бы галку и, что хуже, сам выбор (ближайший Ok в
    // настройках записал бы вместо него ручные настройки).
    QAction *envAct = menu->addAction(tr("Environment"));
    envAct->setCheckable(true);
    envAct->setChecked(active == ConnectionTarget::environmentOwnerName());
    envAct->setData(ConnectionTarget::environmentOwnerName());
    envAct->setToolTip(tr("Address from MPD_HOST / MPD_PORT / MPD_PASSWORD — "
                          "right now %1").arg(ConnectionTarget::describeEnvironment()));

    menu->addSeparator();
    if (profiles.isEmpty()) {
        QAction *none = menu->addAction(tr("(no saved profiles)"));
        none->setEnabled(false);
    }
    // Отметку несёт ровно один пункт, и именно тот, чей адрес возьмёт разрешение:
    // `activeProfileData()` берёт первого совпавшего, а «Manual settings» и
    // «Environment» закрывают остальные два случая (`activeProfile()` не знает
    // третьего).  Ручная правка `profiles/N/*` доступна всякому, а `Config` список
    // не проверяет — значит в списке легко оказаться пустому имени (совпало бы с
    // пустым `active` ручного режима), резервному имени владельца (отметилось бы
    // рядом с «Environment») и дубликату (отметились бы все до одного).  Диалог
    // настроек такого не запишет, но меню обязано врать меньше, чем ему покажут.
    bool marked = false;
    for (const ConnectionProfile &p : profiles) {
        QAction *act = menu->addAction(
            p.name.isEmpty() ? tr("(unnamed)") : p.name);
        act->setCheckable(true);
        const bool owns = !marked && !p.name.isEmpty()
                          && p.name != ConnectionTarget::environmentOwnerName()
                          && p.name == active;
        marked = marked || owns;
        act->setChecked(owns);
        act->setData(p.name);
        // Безымянный профиль не выбрать: данные пункта — его имя, а пустое имя
        // означает ручной режим. Раньше такой пункт молча ничего не делал, что
        // выглядело сломанным меню, а не неполным профилем.
        act->setEnabled(!p.name.isEmpty());
        act->setToolTip(p.name.isEmpty()
            ? tr("Give this profile a name in Preferences → Connection")
            : ConnectionTarget::describeProfile(p));
    }
}

namespace {
void populateOutputMenu(QMenu *menu, MpdCommands *cmds,
                        const QVector<MpdOutput> &devices)
{
    if (devices.isEmpty()) {
        QAction *none = menu->addAction(ServerMenu::tr("No outputs"));
        none->setEnabled(false);
        return;
    }
    for (const MpdOutput &dev : devices) {
        QAction *act = menu->addAction(dev.displayName());
        act->setCheckable(true);
        act->setChecked(dev.enabled);
        const int id = dev.id;
        QObject::connect(act, &QAction::toggled, menu,
                [cmds, id](bool on) {
            cmds->setOutputEnabled(id, on);
        });
    }
}
} // anonymous namespace

void ServerMenu::fillOutputs(QMenu *menu)
{
    menu->clear();

    if (!cmds_ || !conn_->isConnected())
        return;

    // Показываем кэш, если есть, и всегда обновляем с сервера асинхронно.
    if (!cmds_->cachedOutputs().isEmpty())
        populateOutputMenu(menu, cmds_, cmds_->cachedOutputs());
    else
        menu->addAction(tr("Loading…"))->setEnabled(false);

    // Async refresh — меню обновится, когда сервер ответит.
    const QPointer<QMenu> guard(menu);
    auto *conn = new QMetaObject::Connection;
    *conn = connect(cmds_, &MpdCommands::outputsReady, this,
            [this, conn, guard]() {
        disconnect(*conn);
        delete conn;
        if (guard.isNull())
            return;   // меню уже закрыто
        guard->clear();
        populateOutputMenu(guard, cmds_, cmds_->cachedOutputs());
    });
    cmds_->requestOutputs();
}
