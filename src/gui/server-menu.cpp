#include "server-menu.h"

#include "core/connection.h"
#include "core/mpd-commands.h"

#include <QAction>
#include <QMenu>

ServerMenu::ServerMenu(Connection *conn, MpdCommands *cmds, QObject *parent)
    : QObject(parent), conn_(conn), cmds_(cmds)
{
}

QString ServerMenu::title()
{
    return tr("&Server");
}

void ServerMenu::populate(QMenu *menu)
{
    QAction *updateAct = menu->addAction(tr("Update Database"));
    connect(updateAct, &QAction::triggered, this, [this] {
        const int jobId = cmds_->updateDatabase();
        if (jobId < 0)
            emit statusMessage(tr("Update failed — not connected?"));
        else
            emit statusMessage(tr("Database update started (job %1)").arg(jobId));
    });

    QAction *rescanAct = menu->addAction(tr("Rescan Database"));
    connect(rescanAct, &QAction::triggered, this, [this] {
        const int jobId = cmds_->rescanDatabase();
        if (jobId < 0)
            emit statusMessage(tr("Rescan failed — not connected?"));
        else
            emit statusMessage(tr("Database rescan started (job %1)").arg(jobId));
    });

    menu->addSeparator();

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

void ServerMenu::fillOutputs(QMenu *menu)
{
    menu->clear();

    // Вне соединения читать некого: `outputs()` отвечает пустым списком.  Подменю
    // к этому моменту уже погашено, и до открытия дело не доходит, но пустой ответ
    // возможен и на настоящем соединении — тогда уж лучше одно объясняющее слово,
    // чем молчаливая дыра в меню.
    const QVector<MpdOutput> devices = cmds_->outputs();
    if (devices.isEmpty()) {
        QAction *none = menu->addAction(tr("No outputs"));
        none->setEnabled(false);
        return;
    }

    for (const MpdOutput &dev : devices) {
        QAction *act = menu->addAction(dev.displayName());
        act->setCheckable(true);
        act->setChecked(dev.enabled);
        // Соединение — после `setChecked`, а не до: иначе каждая заливка списка
        // отправляла бы серверу ту же команду, которую только что прочитала с него.
        // Идентификатор, а не имя: два выхода могут зваться одинаково.
        const int id = dev.id;
        connect(act, &QAction::toggled, this,
                [this, id](bool on) { cmds_->setOutputEnabled(id, on); });
    }
}
