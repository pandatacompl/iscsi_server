#ifndef ISCSISESSION_H
#define ISCSISESSION_H

#include <QObject>
#include <QTcpSocket>
#include <QByteArray>
#include <QMap>
#include <QHash>
#include <QSet>
#include <QTimer>
#include <QPointer>
#include <QFutureWatcher>
#include <QFutureWatcherBase>
#include <functional>
#include "iscsipdu.h"
#include "scsihandler.h"
#include "targetconfig.h"
#include "lunmanager.h"

class iSCSISession : public QObject {
    Q_OBJECT
public:
    explicit iSCSISession(QTcpSocket *socket,
                          const QMap<QString, TargetConfig> &targets,
                          QMap<QString, QSharedPointer<LunManager>> &lunManagers,
                          QObject *parent = nullptr);
    ~iSCSISession();

    QString peerInfo() const;

    // IQN of the target this normal session is bound to (empty for discovery
    // sessions and before login resolves the target).
    QString targetIqn() const { return m_targetResolved ? m_targetIqn : QString(); }

    // Drop the connection immediately (e.g. its target was removed by a
    // hot-reload). sessionClosed() follows via the socket's disconnected().
    void abortConnection();

signals:
    void logMessage(const QString &msg);
    void sessionClosed(iSCSISession *session);

private slots:
    void onReadyRead();
    void onDisconnected();
    void onNopTimer();

private:
    QTcpSocket *m_socket;
    QByteArray m_recvBuffer;
    int m_recvOffset = 0;   // read position into m_recvBuffer (avoids O(n) shifts)
    QTimer m_nopTimer;
    int m_missedPings = 0;  // NOP-In intervals with no traffic from the initiator

    // Session state
    enum SessionPhase { Login, FullFeature, Logout };
    SessionPhase m_phase = Login;

    // Target binding
    QString m_targetIqn;
    QString m_initiatorIqn;
    QByteArray m_isid;               // 6-byte ISID from the Login Request
    TargetConfig m_targetConfig;
    QSharedPointer<LunManager> m_lunMgr;   // shared: survives hot-reload removal
    ScsiHandler *m_scsiHandler = nullptr;
    bool m_isDiscovery = false;      // True if discovery session (no TargetName)
    bool m_targetResolved = false;   // True once target config is loaded
    int m_lateLoginCount = 0;        // Counter for trailing Login PDUs after FFP

    // Sequence numbers
    uint32_t m_statSN = 1;
    uint32_t m_expCmdSN = 1;
    uint16_t m_tsih = 0;

    // Session parameters
    // Initiator's MaxRecvDataSegmentLength: RFC 3720 §12.12 default 8192
    // when the initiator does not declare it.
    uint32_t m_maxRecvDataSegmentLength = 8192;
    uint32_t m_maxBurstLength = 262144;
    uint32_t m_firstBurstLength = 65536;
    bool m_initialR2T = true;
    bool m_immediateData = true;

    // CHAP state
    enum ChapState { ChapNone, ChapChallengeSent, ChapAuthenticated };
    ChapState m_chapState = ChapNone;
    QByteArray m_chapChallenge;
    uint8_t m_chapId = 0;

    // Write aggregation for R2T
    struct PendingWrite {
        iSCSIPDU origCmd;
        QByteArray data;
        uint32_t expectedLength;
        uint32_t receivedLength;   // bytes received so far (data arrives in order)
        uint32_t r2tSN;
        uint32_t nextTTT;
    };
    QMap<uint32_t, PendingWrite> m_pendingWrites; // keyed by TTT

    // Commands running in the thread pool: ITT -> LUN. Task management uses
    // it to find tasks; aborted ITTs get no response when they finish.
    QHash<uint32_t, uint64_t> m_inflight;
    QSet<uint32_t> m_abortedItts;

    // Task set per LUN in arrival (CmdSN) order, enforcing the SAM task
    // attributes: ORDERED starts only after every older task finished and
    // holds back newer ones; HEAD OF QUEUE starts at once; SIMPLE (also
    // untagged and ACA) run in parallel unless an older ORDERED is unfinished.
    // A write enters at its SCSI Command PDU and becomes ready when its data
    // has arrived.
    struct TaskEntry {
        uint32_t itt = 0;
        uint8_t  attr = 0;           // ATTR field of the SCSI Command PDU
        bool     ready = false;      // all data received
        bool     started = false;    // handed to the thread pool
        uint64_t resetEpoch = 0;     // LunManager::resetEpoch() when it arrived
        std::function<void()> start;
    };
    QHash<uint64_t, QList<TaskEntry>> m_taskSets;
    void enqueueTask(uint64_t lunId, uint32_t itt, uint8_t attr);
    // True if a task with this ITT is still known (waiting, running or aborted
    // but not yet finished): the initiator must not reuse it.
    bool ittInUse(uint32_t itt) const;

    // Task management responses wait until the aborted tasks really finished
    // (SAM: no response before the task is gone), and for LUN / target reset
    // until every command on the LUN(s) from all sessions has drained, so an
    // aborted write can never reach the disk after the initiator was told it
    // is gone and retried it.
    struct PendingTmf {
        iSCSIPDU pdu;
        uint8_t response = 0;
        QSet<uint32_t> waitItts;          // aborted tasks still running here
        QList<uint64_t> drainLuns;        // LUNs whose commands must drain
        uint64_t drainBarrier = 0;        // LunManager::commandBarrier() at the reset
        std::function<void()> finalAction;   // run in the pool before the reply
        bool closeAfter = false;
    };
    QList<PendingTmf> m_pendingTmfs;
    QTimer m_tmfTimer;                    // polls the cross-session drain
    void completeTmfs();
    void finishTmf(PendingTmf tmf);
    // Removes a task (finished, failed or aborted) and starts what it held back.
    void removeTask(uint64_t lunId, uint32_t itt);
    void pumpTaskSet(uint64_t lunId);

    uint32_t m_nextTtt = 1;

    // Available targets for discovery
    const QMap<QString, TargetConfig> &m_allTargets;
    QMap<QString, QSharedPointer<LunManager>> &m_allLunManagers;

    // PDU processing
    void processPDU(const iSCSIPDU &pdu);
    void handleLoginRequest(const iSCSIPDU &pdu);
    void handleTextRequest(const iSCSIPDU &pdu);
    void handleScsiCommand(const iSCSIPDU &pdu);
    void handleTaskMgmtRequest(const iSCSIPDU &pdu);
    void handleDataOut(const iSCSIPDU &pdu);
    void handleNopOut(const iSCSIPDU &pdu);
    void handleLogoutRequest(const iSCSIPDU &pdu);

    // Async SCSI I/O — runs handleCommand in thread pool, posts result back
    void executeScsiAsync(const iSCSIPDU &origPdu, const uint8_t *cdb, int cdbLen,
                          uint64_t lunId, uint32_t expectedLen,
                          QByteArray writeData = QByteArray());
    void startScsi(const iSCSIPDU &origPdu, const QByteArray &cdbData,
                   uint64_t lunId, uint32_t expectedLen, QByteArray writeData);
    void onAsyncScsiDone(const iSCSIPDU &origPdu, uint64_t lunId, const ScsiResult &result);

    // Login sub-handlers (with parsed stage info)
    void handleLoginSecurity(const iSCSIPDU &pdu, const QMap<QString, QString> &kvp,
                             uint8_t nsg, bool transitBit);
    void handleLoginOperational(const iSCSIPDU &pdu, const QMap<QString, QString> &kvp,
                                uint8_t nsg, bool transitBit);

    // CHAP
    bool processChapResponse(const QMap<QString, QString> &kvp);
    // Mutual CHAP: validates the initiator's CHAP_I/CHAP_C (if any) against the
    // config and fills `reply` with the target's CHAP_N/CHAP_R.
    bool processMutualChap(const QMap<QString, QString> &kvp, QMap<QString, QString> &reply);
    QMap<QString, QString> generateChapChallenge();

    // Session transition
    void enterFullFeaturePhase();

    // Send helpers
    void sendPDU(const iSCSIPDU &pdu);
    void sendDataIn(const iSCSIPDU &request, const QByteArray &data, uint8_t scsiStatus);
    void sendLoginReject(const iSCSIPDU &request, uint8_t statusClass, uint8_t statusDetail);

    // Data segment size for responses
    static const uint32_t MAX_DATA_IN_PDU_SIZE = 262144;

    // Per-session Target Transfer Tag; never the reserved 0xFFFFFFFF.
    uint32_t nextTTT() {
        if (m_nextTtt == 0xFFFFFFFF) m_nextTtt = 1;
        return m_nextTtt++;
    }

    // Abort tasks on a LUN (or all LUNs): drops pending writes and marks
    // running commands so their responses are not sent. Returns the ITTs of
    // the running ones (the TMF response waits for them).
    QSet<uint32_t> abortTasks(bool allLuns, uint64_t lunId);
};

#endif // ISCSISESSION_H
