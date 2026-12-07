#ifndef ISCSISERVER_H
#define ISCSISERVER_H

#include <QObject>
#include <QTcpServer>
#include <QList>
#include <QMap>
#include "iscsisession.h"
#include "targetconfig.h"
#include "lunmanager.h"

class iSCSIServer : public QObject {
    Q_OBJECT
public:
    explicit iSCSIServer(QObject *parent = nullptr);
    ~iSCSIServer();

    // Configure targets and LUNs (before start)
    void setTargets(const QMap<QString, TargetConfig> &targets);

    // Hot-reload targets/LUNs while the server is running.
    // Returns false and sets errorMsg on failure.
    bool applyTargets(const QMap<QString, TargetConfig> &targets, QString &errorMsg);

    // Start/stop server
    bool start(const QString &address, quint16 port);
    void stop();
    bool isRunning() const;

    QString listenAddress() const;
    quint16 listenPort() const;

    int sessionCount() const { return m_sessions.size(); }

    // LUN manager of a running target (null if none): the GUI reads RAID
    // member health through it.
    QSharedPointer<LunManager> lunManager(const QString &iqn) const { return m_lunManagers.value(iqn); }

signals:
    void logMessage(const QString &msg);
    void serverStarted();
    void serverStopped();
    void sessionCountChanged(int count);
    // A RAID member of a LUN failed (also while the array is closing): the
    // config must record it before the next start.
    void raidMemberFailed(const QString &iqn, quint64 lunId, int member);

private slots:
    void onNewConnection();
    void onSessionClosed(iSCSISession *session);
    void onSessionLog(const QString &msg);

private:
    QTcpServer *m_tcpServer;
    QMap<QString, TargetConfig> m_targets;
    // Shared with sessions: removing a target from this map never destroys a
    // manager that a live session or an in-flight command still uses.
    QMap<QString, QSharedPointer<LunManager>> m_lunManagers;
    QList<iSCSISession*> m_sessions;

    bool openLunManagers(QString &errorMsg);
    QSharedPointer<LunManager> newLunManager(const QString &iqn);
    void closeLunManagers();
};

#endif // ISCSISERVER_H
