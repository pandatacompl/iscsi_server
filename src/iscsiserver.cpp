#include "iscsiserver.h"
#include <QHostAddress>
#include <QDebug>
#include <QPointer>
#include <QThreadPool>

namespace {
// Worker threads for SCSI commands (see the constructor).
const int kScsiPoolThreads = 64;
}

iSCSIServer::iSCSIServer(QObject *parent)
    : QObject(parent)
    , m_tcpServer(new QTcpServer(this))
{
    connect(m_tcpServer, &QTcpServer::newConnection, this, &iSCSIServer::onNewConnection);

    // SCSI commands run in the global pool and block there on disk I/O (or on
    // a full RAID 5 cache, a long WRITE SAME, a SYNCHRONIZE CACHE). The
    // default size, one thread per core, would let a few such commands hold
    // every thread while reads wait in the pool's queue, and would cap the
    // queue depth the disks see. The threads only wait, so many are cheap.
    QThreadPool *pool = QThreadPool::globalInstance();
    if (pool->maxThreadCount() < kScsiPoolThreads)
        pool->setMaxThreadCount(kScsiPoolThreads);
}

iSCSIServer::~iSCSIServer()
{
    stop();
}

void iSCSIServer::setTargets(const QMap<QString, TargetConfig> &targets)
{
    m_targets = targets;
}

bool iSCSIServer::start(const QString &address, quint16 port)
{
    if (m_tcpServer->isListening()) {
        emit logMessage("Server is already running");
        return false;
    }

    // Open all LUN backends
    QString errorMsg;
    if (!openLunManagers(errorMsg)) {
        emit logMessage("Failed to open LUNs: " + errorMsg);
        return false;
    }

    QHostAddress addr;
    if (address == "0.0.0.0" || address.isEmpty()) {
        addr = QHostAddress::Any;
    } else {
        addr = QHostAddress(address);
    }

    if (!m_tcpServer->listen(addr, port)) {
        emit logMessage("Failed to listen on " + address + ":" + QString::number(port) +
                        " - " + m_tcpServer->errorString());
        closeLunManagers();
        return false;
    }

    emit logMessage(QString("iSCSI Target server started on %1:%2")
                    .arg(address).arg(port));
    emit logMessage(QString("Serving %1 target(s)").arg(m_targets.size()));
    for (auto it = m_targets.cbegin(); it != m_targets.cend(); ++it) {
        emit logMessage(QString("  Target: %1 (%2 LUNs)")
                        .arg(it.key()).arg(it.value().luns.size()));
    }

    emit serverStarted();
    return true;
}

void iSCSIServer::stop()
{
    if (m_tcpServer->isListening()) {
        m_tcpServer->close();
    }

    // Close all sessions
    for (auto *session : m_sessions) {
        delete session;
    }
    m_sessions.clear();

    closeLunManagers();

    emit logMessage("Server stopped");
    emit serverStopped();
    emit sessionCountChanged(0);
}

bool iSCSIServer::isRunning() const
{
    return m_tcpServer->isListening();
}

QString iSCSIServer::listenAddress() const
{
    return m_tcpServer->serverAddress().toString();
}

quint16 iSCSIServer::listenPort() const
{
    return m_tcpServer->serverPort();
}

void iSCSIServer::onNewConnection()
{
    while (m_tcpServer->hasPendingConnections()) {
        QTcpSocket *socket = m_tcpServer->nextPendingConnection();
        if (!socket) continue;

        auto *session = new iSCSISession(socket, m_targets, m_lunManagers, this);

        connect(session, &iSCSISession::logMessage, this, &iSCSIServer::onSessionLog);
        connect(session, &iSCSISession::sessionClosed, this, &iSCSIServer::onSessionClosed);

        m_sessions.append(session);

        emit logMessage(QString("New connection from %1").arg(session->peerInfo()));
        emit sessionCountChanged(m_sessions.size());
    }
}

void iSCSIServer::onSessionClosed(iSCSISession *session)
{
    m_sessions.removeAll(session);
    session->deleteLater();
    emit sessionCountChanged(m_sessions.size());
}

void iSCSIServer::onSessionLog(const QString &msg)
{
    emit logMessage(msg);
}

bool iSCSIServer::applyTargets(const QMap<QString, TargetConfig> &targets, QString &errorMsg)
{
    // Remove targets that no longer exist. Sessions logged in to such a target
    // are dropped; each keeps its own reference to the LunManager, so the
    // manager (and its backends) is destroyed only after the last session has
    // finished its in-flight commands.
    for (const QString &iqn : m_lunManagers.keys()) {
        if (!targets.contains(iqn)) {
            // Iterate a copy: abortConnection() emits sessionClosed() synchronously,
            // which removes the session from m_sessions.
            const QList<iSCSISession*> sessions = m_sessions;
            for (iSCSISession *s : sessions) {
                if (s->targetIqn() == iqn) {
                    emit logMessage(QString("Hot-reload: disconnecting %1 from removed target %2")
                                    .arg(s->peerInfo(), iqn));
                    s->abortConnection();
                }
            }
            m_lunManagers.remove(iqn);
            emit logMessage(QString("Hot-reload: removed target %1").arg(iqn));
        }
    }

    // Update existing targets and add new ones.
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
        const QString &iqn = it.key();
        const QList<LunConfig> &luns = it.value().luns;

        if (m_lunManagers.contains(iqn)) {
            if (!m_lunManagers[iqn]->applyConfig(luns, errorMsg)) {
                emit logMessage(QString("Hot-reload failed for %1: %2").arg(iqn, errorMsg));
                return false;
            }
            emit logMessage(QString("Hot-reload: updated LUNs for %1").arg(iqn));
        } else {
            QSharedPointer<LunManager> mgr = newLunManager(iqn);
            if (!mgr->configureLuns(luns, errorMsg)) {
                emit logMessage(QString("Hot-reload failed to add %1: %2").arg(iqn, errorMsg));
                return false;
            }
            m_lunManagers[iqn] = mgr;
            emit logMessage(QString("Hot-reload: added target %1").arg(iqn));
        }
    }

    m_targets = targets;
    return true;
}

bool iSCSIServer::openLunManagers(QString &errorMsg)
{
    closeLunManagers();

    for (auto it = m_targets.cbegin(); it != m_targets.cend(); ++it) {
        QSharedPointer<LunManager> mgr = newLunManager(it.key());
        if (!mgr->configureLuns(it.value().luns, errorMsg)) {
            closeLunManagers();
            return false;
        }
        m_lunManagers[it.key()] = mgr;
    }
    return true;
}

QSharedPointer<LunManager> iSCSIServer::newLunManager(const QString &iqn)
{
    QSharedPointer<LunManager> mgr(new LunManager());
    // Called from worker / flush threads, or from close() in this thread:
    // only queue the signal.
    QPointer<iSCSIServer> self(this);
    mgr->setMemberFailedHandler([self, iqn](uint64_t lunId, int member) {
        if (!self) return;
        QMetaObject::invokeMethod(self.data(), [self, iqn, lunId, member]() {
            if (self)
                emit self->raidMemberFailed(iqn, (quint64)lunId, member);
        }, Qt::QueuedConnection);
    });
    return mgr;
}

void iSCSIServer::closeLunManagers()
{
    // Sessions are deleted before this runs (stop()), so these are normally the
    // last references; closeAll() makes the release explicit regardless.
    for (const auto &mgr : m_lunManagers)
        mgr->closeAll();
    m_lunManagers.clear();
}
