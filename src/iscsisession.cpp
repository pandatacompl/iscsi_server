#include "iscsisession.h"
#include <QCryptographicHash>
#include <QRandomGenerator>
#include <QHostAddress>
#include <QtEndian>
#include <QDebug>
#include <QtConcurrent>
#include <utility>

iSCSISession::iSCSISession(QTcpSocket *socket,
                            const QMap<QString, TargetConfig> &targets,
                            QMap<QString, QSharedPointer<LunManager>> &lunManagers,
                            QObject *parent)
    : QObject(parent)
    , m_socket(socket)
    , m_allTargets(targets)
    , m_allLunManagers(lunManagers)
{
    // Disable Nagle's algorithm: without TCP_NODELAY, small PDUs like R2T (48 bytes)
    // are held until the previous packet's ACK arrives (Nagle+DelayedACK deadlock).
    // This alone can cause 200ms stall per write, collapsing throughput to ~1-15 MB/s.
    m_socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);

    // Increase socket buffers beyond the Windows default (64-256 KB) so large
    // burst transfers (MaxBurstLength up to 16 MB) do not stall the pipeline.
    m_socket->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, 4 * 1024 * 1024);
    m_socket->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, 4 * 1024 * 1024);

    connect(m_socket, &QTcpSocket::readyRead, this, &iSCSISession::onReadyRead);
    connect(m_socket, &QTcpSocket::disconnected, this, &iSCSISession::onDisconnected);

    // NOP-In keepalive timer
    m_nopTimer.setInterval(30000);
    connect(&m_nopTimer, &QTimer::timeout, this, &iSCSISession::onNopTimer);

    m_tmfTimer.setInterval(10);
    connect(&m_tmfTimer, &QTimer::timeout, this, &iSCSISession::completeTmfs);

    m_tsih = (uint16_t)(QRandomGenerator::global()->generate() & 0xFFFF);
    if (m_tsih == 0) m_tsih = 1;
}

iSCSISession::~iSCSISession()
{
    // Wait for all in-flight async SCSI I/O before releasing the handler.
    // QFutureWatcher<ScsiResult> inherits QFutureWatcherBase.
    for (auto *w : findChildren<QFutureWatcherBase*>()) {
        w->waitForFinished();
    }

    if (m_lunMgr) {
        for (uint64_t lunId : m_lunMgr->lunIds()) {
            m_lunMgr->removeClient(lunId);
        }
    }
    delete m_scsiHandler;
    if (m_socket) {
        m_socket->deleteLater();
    }
}

void iSCSISession::abortConnection()
{
    m_nopTimer.stop();
    if (m_socket)
        m_socket->abort();
}

QString iSCSISession::peerInfo() const
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return "disconnected";
    return QString("%1:%2").arg(m_socket->peerAddress().toString()).arg(m_socket->peerPort());
}

void iSCSISession::onReadyRead()
{
    m_recvBuffer.append(m_socket->readAll());
    m_missedPings = 0;   // any traffic proves the initiator is alive

    while (true) {
        int available = m_recvBuffer.size() - m_recvOffset;
        if (available < 48) break;

        // Use QByteArray::fromRawData for a zero-copy view into the buffer.
        const char *base = m_recvBuffer.constData() + m_recvOffset;
        QByteArray view = QByteArray::fromRawData(base, available);

        if (iSCSIPDU::needsMoreData(view)) break;

        int pduLen = iSCSIPDU::totalPduLength(view);
        // parse() only reads up to pduLen bytes from view
        iSCSIPDU pdu = iSCSIPDU::parse(view);
        m_recvOffset += pduLen;

        // Compact buffer once we've consumed a significant amount to prevent
        // unbounded growth. Threshold: 256 KB or half the buffer, whichever.
        if (m_recvOffset >= 262144 || m_recvOffset >= m_recvBuffer.size() / 2) {
            m_recvBuffer.remove(0, m_recvOffset);
            m_recvOffset = 0;
        }

        processPDU(pdu);
    }
}

void iSCSISession::onDisconnected()
{
    QString err = m_socket ? m_socket->errorString() : "none";
    emit logMessage(QString("[%1] Disconnected (error: %2, phase: %3)")
                    .arg(peerInfo(), err).arg((int)m_phase));
    m_nopTimer.stop();
    emit sessionClosed(this);
}

void iSCSISession::onNopTimer()
{
    // The ping asks for a NOP-Out reply (TTT != 0xFFFFFFFF). If nothing at
    // all arrived for several intervals, the connection is dead (e.g. the
    // initiator host lost power without closing TCP): drop it so its LUN
    // references and client counts are released.
    if (++m_missedPings > 3) {
        emit logMessage(QString("[%1] No response to NOP-In pings for %2 s, dropping connection")
                        .arg(peerInfo()).arg((m_missedPings - 1) * m_nopTimer.interval() / 1000));
        abortConnection();
        return;
    }

    // RFC 3720 §10.18.3: when ITT=0xFFFFFFFF (target-initiated ping),
    // StatSN carries the current value and is NOT incremented.
    iSCSIPDU nop = iSCSIPDU::buildNopIn(0xFFFFFFFF, 1, m_statSN, m_expCmdSN);
    sendPDU(nop);
}

void iSCSISession::processPDU(const iSCSIPDU &pdu)
{
    uint8_t op = pdu.opcode();

    // Track CmdSN (RFC 3720 §3.2.2.1). Immediate commands carry a CmdSN but
    // do not consume it; Data-Out has none. Login is always immediate: the
    // first command after it reuses the login's CmdSN, so ExpCmdSN = CmdSN.
    // Comparisons use serial-number arithmetic so the 32-bit wrap works.
    if (op == iSCSIOp::LOGIN_REQ) {
        if (m_phase == Login)
            m_expCmdSN = qFromBigEndian(pdu.bhs.cmd_sn);
    } else if (op != iSCSIOp::DATA_OUT && !pdu.isImmediate()) {
        uint32_t cmdSN = qFromBigEndian(pdu.bhs.cmd_sn);
        if ((int32_t)(cmdSN - m_expCmdSN) >= 0)
            m_expCmdSN = cmdSN + 1;
    }

    switch (op) {
    case iSCSIOp::LOGIN_REQ:
        handleLoginRequest(pdu);
        break;
    case iSCSIOp::TEXT_REQ:
        // Text (SendTargets) is a full-feature command; before login completes
        // it would hand out the target list without any negotiation.
        if (m_phase != FullFeature) {
            sendPDU(iSCSIPDU::buildReject(pdu, 0x04, m_statSN++, m_expCmdSN)); // Protocol error
            return;
        }
        handleTextRequest(pdu);
        break;
    case iSCSIOp::SCSI_CMD:
        if (m_phase != FullFeature) {
            emit logMessage(QString("[%1] SCSI command before full feature phase").arg(peerInfo()));
            sendPDU(iSCSIPDU::buildReject(pdu, 0x0A, m_statSN++, m_expCmdSN));
            return;
        }
        handleScsiCommand(pdu);
        break;
    case iSCSIOp::TASK_MGMT_REQ:
        if (m_phase != FullFeature) {
            sendPDU(iSCSIPDU::buildReject(pdu, 0x0A, m_statSN++, m_expCmdSN));
            return;
        }
        handleTaskMgmtRequest(pdu);
        break;
    case iSCSIOp::DATA_OUT:
        handleDataOut(pdu);
        break;
    case iSCSIOp::NOP_OUT:
        handleNopOut(pdu);
        break;
    case iSCSIOp::LOGOUT_REQ:
        handleLogoutRequest(pdu);
        break;
    default:
        emit logMessage(QString("[%1] Unknown opcode: 0x%2")
                        .arg(peerInfo()).arg(op, 2, 16, QChar('0')));
        sendPDU(iSCSIPDU::buildReject(pdu, 0x04, m_statSN++, m_expCmdSN));
        break;
    }
}

// ═══════════════════════════════════════════════════════
// LOGIN — proper state machine per RFC 3720 §5.3
//
// Windows iSCSI Initiator typical flows:
//
// A) Discovery session:
//    Login(CSG=SecurityNeg, NSG=FullFeature, T=1, SessionType=Discovery)
//    → Login Response (T=1, CSG=0, NSG=3)
//    → Text Request (SendTargets=All)
//    → Text Response
//    → Logout
//
// B) Normal session:
//    Login(CSG=SecurityNeg, NSG=LoginOp, T=1, TargetName=...)
//    → Login Response (T=1, CSG=0, NSG=1)
//    Login(CSG=LoginOp, NSG=FFP, T=1, params...)
//    → Login Response (T=1, CSG=1, NSG=3)
//    → SCSI commands...
//
// Key: TargetName is sent in the FIRST login PDU. If absent,
//      SessionType=Discovery is implied (or explicit).
// ═══════════════════════════════════════════════════════

void iSCSISession::handleLoginRequest(const iSCSIPDU &pdu)
{
    auto kvp = iSCSIPDU::parseKvData(pdu.dataSegment);

    uint8_t csg = (pdu.bhs.flags >> 2) & 0x03;
    uint8_t nsg = pdu.bhs.flags & 0x03;
    bool transitBit = (pdu.bhs.flags & 0x80) != 0;

    // Login debug
    uint32_t itt = qFromBigEndian(pdu.bhs.init_task_tag);
    uint32_t cmdSNdbg = qFromBigEndian(pdu.bhs.cmd_sn);
    QStringList kvpList;
    for (auto it = kvp.cbegin(); it != kvp.cend(); ++it)
        kvpList << (it.key() + "=" + it.value());
    emit logMessage(QString("[%1] LOGIN: CSG=%2 NSG=%3 T=%4 ITT=0x%5 CmdSN=%6 phase=%7 KV={%8}")
                    .arg(peerInfo()).arg(csg).arg(nsg).arg(transitBit ? 1 : 0)
                    .arg(itt, 8, 16, QChar('0')).arg(cmdSNdbg)
                    .arg((int)m_phase).arg(kvpList.join(", ")));

    // Guard: if already in FFP, respond to trailing Login PDUs.
    // Windows iSCSI Initiator splits operational params across multiple
    // Login PDUs (e.g. MaxConnections=Irrelevant comes after the transition).
    // We must respond to each one with a valid Login Response, but only once.
    if (m_phase == FullFeature) {
        // In FFP, we may still receive Login PDUs for operational
        // parameter negotiation (Windows sends MaxConnections=Irrelevant etc.)
        // Route CSG=1 PDUs through normal operational handler
        if (csg == LoginStage::LOGIN_OPERATIONAL) {
            handleLoginOperational(pdu, kvp, nsg, transitBit);
            m_lateLoginCount++;
            if (m_lateLoginCount <= 3) {
                emit logMessage(QString("[%1] Handled operational Login in FFP #%2")
                                .arg(peerInfo()).arg(m_lateLoginCount));
            }
            if (m_lateLoginCount > 50) {
                emit logMessage(QString("[%1] Too many operational Logins (%2), disconnecting")
                                .arg(peerInfo()).arg(m_lateLoginCount));
                m_socket->disconnectFromHost();
            }
            return;
        }
        // Any other Login in FFP is an error
        emit logMessage(QString("[%1] Unexpected Login in FFP, CSG=%2").arg(peerInfo()).arg(csg));
        sendLoginReject(pdu, 0x02, 0x00);
        return;
    }

    // ISID (BHS bytes 8-13): with InitiatorName it names the initiator port,
    // which identifies this session for SCSI reservations.
    m_isid = QByteArray(reinterpret_cast<const char *>(pdu.bhs.lun), 6);

    // Extract initiator/target names (only sent in first PDU typically)
    if (kvp.contains("InitiatorName")) {
        m_initiatorIqn = kvp["InitiatorName"];
    }
    if (kvp.contains("TargetName")) {
        m_targetIqn = kvp["TargetName"];
    }

    // Detect session type
    if (kvp.contains("SessionType")) {
        m_isDiscovery = (kvp["SessionType"] == "Discovery");
    } else if (m_targetIqn.isEmpty() && !m_isDiscovery) {
        // No TargetName and no explicit SessionType — treat as discovery
        m_isDiscovery = true;
    }

    // For normal sessions, resolve target on first login PDU
    if (!m_isDiscovery && !m_targetResolved) {
        if (m_targetIqn.isEmpty()) {
            emit logMessage(QString("[%1] Normal session without TargetName").arg(peerInfo()));
            sendLoginReject(pdu, 0x02, 0x03); // Not found
            return;
        }
        if (!m_allTargets.contains(m_targetIqn)) {
            emit logMessage(QString("[%1] Target '%2' not found").arg(peerInfo(), m_targetIqn));
            sendLoginReject(pdu, 0x02, 0x03);
            return;
        }
        m_targetConfig = m_allTargets[m_targetIqn];
        m_lunMgr = m_allLunManagers.value(m_targetIqn);
        m_targetResolved = true;
    }

    // Dispatch by CSG
    if (csg == LoginStage::SECURITY_NEGOTIATION) {
        handleLoginSecurity(pdu, kvp, nsg, transitBit);
    } else if (csg == LoginStage::LOGIN_OPERATIONAL) {
        // An initiator may start login directly in the operational stage and
        // skip security negotiation entirely. That is only allowed when the
        // target requires no authentication; otherwise it would bypass CHAP.
        if (!m_isDiscovery && m_targetConfig.chap.enabled
                && m_chapState != ChapAuthenticated) {
            emit logMessage(QString("[%1] Login rejected: operational stage without CHAP authentication")
                            .arg(peerInfo()));
            sendLoginReject(pdu, 0x02, 0x01); // Authentication failure
            return;
        }
        handleLoginOperational(pdu, kvp, nsg, transitBit);
    } else {
        sendLoginReject(pdu, 0x02, 0x00);
    }
}

void iSCSISession::handleLoginSecurity(const iSCSIPDU &pdu,
                                        const QMap<QString, QString> &kvp,
                                        uint8_t nsg, bool transitBit)
{
    QMap<QString, QString> chapReply;

    // ── CHAP authentication (only for non-discovery with CHAP enabled) ──
    if (!m_isDiscovery && m_targetResolved && m_targetConfig.chap.enabled) {
        if (m_chapState == ChapNone) {
            QString authMethod = kvp.value("AuthMethod", "");

            if (kvp.contains("CHAP_A")) {
                // Initiator confirmed algorithm — now send the challenge
                auto rk = generateChapChallenge();
                rk["AuthMethod"] = "CHAP";
                rk["CHAP_A"] = "5";

                iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
                    LoginStage::SECURITY_NEGOTIATION, LoginStage::SECURITY_NEGOTIATION,
                    false, m_tsih, m_statSN++);
                resp.dataSegment = iSCSIPDU::serializeKvData(rk);
                resp.setDataLength(resp.dataSegment.size());
                sendPDU(resp);
                m_chapState = ChapChallengeSent;
                return;
            }

            // Initiator hasn't sent CHAP_A yet — confirm AuthMethod and wait
            QMap<QString, QString> rk;
            rk["AuthMethod"] = "CHAP";
            iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
                LoginStage::SECURITY_NEGOTIATION, LoginStage::SECURITY_NEGOTIATION,
                false, m_tsih, m_statSN++);
            resp.dataSegment = iSCSIPDU::serializeKvData(rk);
            resp.setDataLength(resp.dataSegment.size());
            sendPDU(resp);
            return;
        }

        if (m_chapState == ChapChallengeSent) {
            if (!processChapResponse(kvp) || !processMutualChap(kvp, chapReply)) {
                emit logMessage(QString("[%1] CHAP authentication failed").arg(peerInfo()));
                sendLoginReject(pdu, 0x02, 0x01);
                return;
            }
            m_chapState = ChapAuthenticated;
            emit logMessage(QString("[%1] CHAP authentication OK%2").arg(peerInfo(),
                            chapReply.isEmpty() ? QString() : QStringLiteral(" (mutual)")));
            // Fall through to transition logic below
        }
    }

    // ── Build response ──
    QMap<QString, QString> rk = chapReply;   // CHAP_N/CHAP_R for mutual CHAP
    if (!m_isDiscovery && m_targetResolved && m_targetConfig.chap.enabled) {
        rk["AuthMethod"] = "CHAP";
    } else {
        rk["AuthMethod"] = "None";
    }

    if (transitBit) {
        // Initiator wants to transition
        if (nsg == LoginStage::LOGIN_OPERATIONAL) {
            // Security → Operational
            iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
                LoginStage::SECURITY_NEGOTIATION, LoginStage::LOGIN_OPERATIONAL,
                true, m_tsih, m_statSN++);
            resp.dataSegment = iSCSIPDU::serializeKvData(rk);
            resp.setDataLength(resp.dataSegment.size());
            sendPDU(resp);

        } else if (nsg == LoginStage::FULL_FEATURE_PHASE) {
            // Security → FFP directly (typical for discovery sessions)
            if (m_isDiscovery) {
                rk["SessionType"] = "Discovery";
            }
            rk["TargetPortalGroupTag"] = "1";

            iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
                LoginStage::SECURITY_NEGOTIATION, LoginStage::FULL_FEATURE_PHASE,
                true, m_tsih, m_statSN++);
            resp.dataSegment = iSCSIPDU::serializeKvData(rk);
            resp.setDataLength(resp.dataSegment.size());
            sendPDU(resp);

            enterFullFeaturePhase();
        } else {
            sendLoginReject(pdu, 0x02, 0x00);
        }
    } else {
        // No transition — stay in security negotiation
        iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
            LoginStage::SECURITY_NEGOTIATION, LoginStage::SECURITY_NEGOTIATION,
            false, m_tsih, m_statSN++);
        resp.dataSegment = iSCSIPDU::serializeKvData(rk);
        resp.setDataLength(resp.dataSegment.size());
        sendPDU(resp);
    }
}

void iSCSISession::handleLoginOperational(const iSCSIPDU &pdu,
                                           const QMap<QString, QString> &kvp,
                                           uint8_t nsg, bool transitBit)
{
    QMap<QString, QString> rk;

    // Respond only to keys the initiator sent
    for (auto it = kvp.cbegin(); it != kvp.cend(); ++it) {
        const QString &key = it.key();
        const QString &val = it.value();

        // For Discovery sessions, RFC 3720 §12.2:
        // session-wide params are "Irrelevant"
        if (m_isDiscovery && val == "Irrelevant") {
            rk[key] = "Irrelevant";
            continue;
        }

        if (key == "HeaderDigest" || key == "DataDigest") {
            // Pick "None" from offered list
            rk[key] = "None";
        } else if (key == "MaxRecvDataSegmentLength") {
            // Declarative: the initiator's receive limit, valid 512..2^24-1.
            uint32_t v = val.toUInt();
            m_maxRecvDataSegmentLength = qBound((uint32_t)512, v, (uint32_t)16777215);
            rk[key] = QString::number(m_maxRecvDataSegmentLength);
        } else if (key == "MaxBurstLength") {
            uint32_t v = val.toUInt();
            if (v < 512) v = 262144;   // RFC minimum is 512; 0 would stall every R2T
            m_maxBurstLength = qMin(v, (uint32_t)16777216);
            rk[key] = QString::number(m_maxBurstLength);
        } else if (key == "FirstBurstLength") {
            // Resolved after the loop: it is capped by MaxBurstLength, which
            // QMap iterates later (keys are sorted alphabetically).
            m_firstBurstLength = val.toUInt();
        } else if (key == "DefaultTime2Wait") {
            rk[key] = val; // Accept initiator's value
        } else if (key == "DefaultTime2Retain") {
            rk[key] = "0";
        } else if (key == "MaxOutstandingR2T") {
            rk[key] = "1";
        } else if (key == "MaxConnections") {
            rk[key] = "1";
        } else if (key == "InitialR2T") {
            m_initialR2T = (val == "Yes");
            rk[key] = m_initialR2T ? "Yes" : "No";
        } else if (key == "ImmediateData") {
            m_immediateData = (val == "Yes");
            rk[key] = m_immediateData ? "Yes" : "No";
        } else if (key == "DataPDUInOrder") {
            rk[key] = "Yes";
        } else if (key == "DataSequenceInOrder") {
            rk[key] = "Yes";
        } else if (key == "ErrorRecoveryLevel") {
            rk[key] = "0";
        } else if (key == "TargetPortalGroupTag") {
            rk[key] = "1";
        } else if (key == "IFMarker" || key == "OFMarker") {
            rk[key] = "No";
        } else if (key == "IFMarkInt" || key == "OFMarkInt") {
            rk[key] = "Irrelevant";
        } else if (key == "InitiatorName" || key == "InitiatorAlias" ||
                   key == "TargetName" || key == "TargetAlias" ||
                   key == "SessionType" || key == "AuthMethod" ||
                   key.startsWith("CHAP_")) {
            // Declarations handled elsewhere; no answer expected.
        } else {
            // RFC 3720 §5.2: every key the target does not support must be
            // answered with NotUnderstood, or the initiator waits for it.
            rk[key] = "NotUnderstood";
        }
    }

    if (kvp.contains("FirstBurstLength") || kvp.contains("MaxBurstLength")) {
        if (m_firstBurstLength == 0 || m_firstBurstLength > m_maxBurstLength)
            m_firstBurstLength = m_maxBurstLength;
        if (kvp.contains("FirstBurstLength"))
            rk["FirstBurstLength"] = QString::number(m_firstBurstLength);
    }

    if (transitBit && nsg == LoginStage::FULL_FEATURE_PHASE) {
        // Operational → FFP
        iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
            LoginStage::LOGIN_OPERATIONAL, LoginStage::FULL_FEATURE_PHASE,
            true, m_tsih, m_statSN++);
        resp.dataSegment = iSCSIPDU::serializeKvData(rk);
        resp.setDataLength(resp.dataSegment.size());
        sendPDU(resp);

        if (m_phase != FullFeature) {
            enterFullFeaturePhase();
        }
    } else {
        // Stay in operational
        iSCSIPDU resp = iSCSIPDU::buildLoginResponse(pdu,
            LoginStage::LOGIN_OPERATIONAL, LoginStage::LOGIN_OPERATIONAL,
            false, m_tsih, m_statSN++);
        resp.dataSegment = iSCSIPDU::serializeKvData(rk);
        resp.setDataLength(resp.dataSegment.size());
        sendPDU(resp);
    }
}

void iSCSISession::enterFullFeaturePhase()
{
    m_phase = FullFeature;
    m_nopTimer.start();

    if (m_isDiscovery) {
        emit logMessage(QString("[%1] Discovery session established: initiator=%2")
                        .arg(peerInfo(), m_initiatorIqn));
    } else {
        if (m_lunMgr) {
            m_scsiHandler = new ScsiHandler(m_lunMgr);
            m_scsiHandler->setVendorId(m_targetConfig.vendorId);
            m_scsiHandler->setTargetIqn(m_targetIqn);
            m_scsiHandler->setInitiatorPort(
                QString("%1,i,0x%2").arg(m_initiatorIqn, QString::fromLatin1(m_isid.toHex())));
            for (uint64_t lunId : m_lunMgr->lunIds()) {
                m_lunMgr->addClient(lunId);
                if (m_lunMgr->clientCount(lunId) > 1) {
                    emit logMessage(QString("[%1] WARNING: LUN %2 has %3 concurrent clients!")
                                    .arg(peerInfo()).arg(lunId).arg(m_lunMgr->clientCount(lunId)));
                }
            }
        }
        emit logMessage(QString("[%1] Normal session established: initiator=%2 target=%3")
                        .arg(peerInfo(), m_initiatorIqn, m_targetIqn));
    }
}

// ═══════════════════════════════════════════════
// TEXT REQUEST (Discovery / SendTargets)
// ═══════════════════════════════════════════════
void iSCSISession::handleTextRequest(const iSCSIPDU &pdu)
{
    auto kvp = iSCSIPDU::parseKvData(pdu.dataSegment);

    iSCSIPDU resp = iSCSIPDU::buildTextResponse(pdu, m_statSN++, m_expCmdSN);

    QByteArray data;
    int returned = 0;
    if (kvp.contains("SendTargets")) {
        QString which = kvp["SendTargets"];
        // Build target list with TargetAddress
        for (auto it = m_allTargets.cbegin(); it != m_allTargets.cend(); ++it) {
            if (which != "All" && !which.isEmpty() && it.key() != which)
                continue;
            ++returned;

            QByteArray nameEntry = ("TargetName=" + it.key()).toUtf8();
            data.append(nameEntry);
            data.append('\0');

            // Include TargetAddress so initiator knows where to connect
            // Use the address the initiator connected to
            if (m_socket) {
                QString addr = m_socket->localAddress().toString();
                // Strip IPv4-mapped IPv6 prefix; bracket real IPv6 literals
                // (RFC 3720 §12.8: "[ipv6]:port").
                if (addr.startsWith("::ffff:"))
                    addr = addr.mid(7);
                else if (addr.contains(':'))
                    addr = "[" + addr.section('%', 0, 0) + "]";
                quint16 port = m_socket->localPort();
                QByteArray addrEntry = QString("TargetAddress=%1:%2,1")
                    .arg(addr).arg(port).toUtf8();
                data.append(addrEntry);
                data.append('\0');
            }
        }
    }

    resp.dataSegment = data;
    resp.setDataLength(data.size());
    sendPDU(resp);

    emit logMessage(QString("[%1] SendTargets: returned %2 target(s)")
                    .arg(peerInfo()).arg(returned));
}

// ═══════════════════════════════════════════════
// SCSI COMMAND
// ═══════════════════════════════════════════════
void iSCSISession::handleScsiCommand(const iSCSIPDU &pdu)
{
    if (!m_scsiHandler || !m_lunMgr) {
        emit logMessage(QString("[%1] SCSI cmd but no handler/lunMgr!").arg(peerInfo()));
        sendPDU(iSCSIPDU::buildScsiResponse(pdu, ScsiStatus::CHECK_CONDITION, m_statSN++,
                iSCSIPDU::buildSenseData(SenseKey::ILLEGAL_REQUEST, 0x25, 0x00), m_expCmdSN));
        return;
    }

    uint64_t lunId = pdu.lunFromBhs();

    // CDB is at BHS bytes 32-47 (opcode_specific field)
    const uint8_t *cdb = pdu.bhs.opcode_specific;
    int cdbLen = 16;

    // Expected Data Transfer Length is at BHS offset 20-23
    uint32_t expectedTransferLen = qFromBigEndian(pdu.bhs.ttt);
    bool writeBit = (pdu.bhs.flags & 0x20) != 0;

    if (expectedTransferLen > kMaxTransferBytes) {
        // Refuse before allocating anything: the length is initiator-controlled.
        emit logMessage(QString("[%1] SCSI cmd rejected: transfer length %2 exceeds limit %3")
                        .arg(peerInfo()).arg(expectedTransferLen).arg(kMaxTransferBytes));
        sendPDU(iSCSIPDU::buildScsiResponse(pdu, ScsiStatus::CHECK_CONDITION, m_statSN++,
                iSCSIPDU::buildSenseData(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00), m_expCmdSN));
        return;
    }

    // An ITT identifies one task until its response (or the TMF response that
    // aborted it) was sent. Reusing a live one would mix up the two tasks:
    // the old one's status sent for the new one, a task set slot never freed.
    const uint32_t newItt = qFromBigEndian(pdu.bhs.init_task_tag);
    if (ittInUse(newItt)) {
        emit logMessage(QString("[%1] SCSI cmd rejected: ITT 0x%2 is still in use")
                        .arg(peerInfo()).arg(newItt, 8, 16, QChar('0')));
        sendPDU(iSCSIPDU::buildReject(pdu, 0x07, m_statSN++, m_expCmdSN));   // Task in progress
        return;
    }

    // The task enters the LUN's task set now (CmdSN order), even if its write
    // data is still to come.
    enqueueTask(lunId, qFromBigEndian(pdu.bhs.init_task_tag), pdu.bhs.flags & 0x07);

    if (writeBit && expectedTransferLen > 0) {
        // Write command — may need R2T
        QByteArray writeData;

        if (m_immediateData && !pdu.dataSegment.isEmpty()) {
            writeData = pdu.dataSegment;
        }

        if ((uint32_t)writeData.size() >= expectedTransferLen) {
            // All data received immediately — dispatch async
            executeScsiAsync(pdu, cdb, cdbLen, lunId, expectedTransferLen, std::move(writeData));
        } else {
            // More data needed — create pending write entry
            uint32_t ttt = nextTTT();
            PendingWrite pw;
            pw.origCmd = pdu;
            // Pre-allocate full write buffer; immediate data (if any) goes at offset 0.
            pw.data = QByteArray(expectedTransferLen, '\0');
            if (!writeData.isEmpty())
                memcpy(pw.data.data(), writeData.constData(), writeData.size());
            pw.expectedLength = expectedTransferLen;
            pw.receivedLength = writeData.size();
            pw.r2tSN = 0;
            pw.nextTTT = ttt;
            m_pendingWrites[ttt] = pw;

            // Determine whether we must send R2T now.
            //
            // InitialR2T=Yes: R2T always required before initiator sends any data.
            //
            // InitialR2T=No: initiator may send unsolicited DATA-OUT up to
            // min(FirstBurstLength, ExpectedDataTransferLength) without waiting
            // for R2T.  BUT if the SCSI CMD already carried FirstBurstLength
            // bytes of immediate data the first burst is already exhausted and
            // RFC 3720 requires the initiator to wait for an explicit R2T before
            // sending more.  Without this R2T the server waits for DATA-OUT and
            // the initiator waits for R2T — deadlock on every write >= 2×burst.
            bool firstBurstExhausted = (uint32_t)writeData.size() >= m_firstBurstLength;
            if (m_initialR2T || firstBurstExhausted) {
                auto &stored = m_pendingWrites[ttt];
                uint32_t desiredOffset = (uint32_t)writeData.size();
                uint32_t desiredLen = qMin(m_maxBurstLength, expectedTransferLen - desiredOffset);
                // RFC 3720 §10.8: R2T carries current StatSN but does NOT increment it.
                iSCSIPDU r2t = iSCSIPDU::buildR2T(pdu, m_statSN, stored.r2tSN++,
                                                   desiredOffset, desiredLen, ttt, m_expCmdSN);
                sendPDU(r2t);
            }
            // InitialR2T=No and first burst not yet full: initiator sends
            // unsolicited DATA-OUT (TTT=0xFFFFFFFF).  handleDataOut will match
            // by ITT and send R2T once FirstBurstLength is exhausted.
        }
    } else {
        // Read or no-data command — dispatch async so disk I/O doesn't
        // block the Qt event loop (which would freeze the GUI and timers).
        executeScsiAsync(pdu, cdb, cdbLen, lunId, expectedTransferLen);
    }
}

// ═══════════════════════════════════════════════
// TASK MANAGEMENT
// ═══════════════════════════════════════════════
void iSCSISession::handleTaskMgmtRequest(const iSCSIPDU &pdu)
{
    uint8_t function = pdu.bhs.flags & 0x7F;
    uint32_t refTaskTag = qFromBigEndian(pdu.bhs.ttt);

    emit logMessage(QString("[%1] TaskMgmt: function=%2 refTTT=0x%3")
                    .arg(peerInfo()).arg(function).arg(refTaskTag, 8, 16, QChar('0')));

    // Function codes: 1=ABORT_TASK, 2=ABORT_TASK_SET, 3=CLEAR_ACA,
    //   4=CLEAR_TASK_SET, 5=LUN_RESET, 6=TARGET_WARM_RESET, 7=TARGET_COLD_RESET,
    //   8=TASK_REASSIGN
    // Response codes (RFC 3720 §10.6.1): 0=Complete, 1=Task does not exist,
    //   2=LUN does not exist, 4=Reassignment not supported, 5=Not supported
    PendingTmf tmf;
    tmf.pdu = pdu;
    uint8_t &response = tmf.response;
    uint64_t lunId = pdu.lunFromBhs();

    switch (function) {
    case 1: { // ABORT TASK
        bool found = false;
        for (auto it = m_pendingWrites.begin(); it != m_pendingWrites.end(); ++it) {
            if (qFromBigEndian(it.value().origCmd.bhs.init_task_tag) == refTaskTag) {
                m_pendingWrites.erase(it);
                found = true;
                break;
            }
        }
        // Not started yet (waiting for data or held back by an ORDERED task):
        // drop it from the task set; it never runs and gets no response.
        if (!m_inflight.contains(refTaskTag)) {
            for (auto s = m_taskSets.begin(); s != m_taskSets.end(); ++s) {
                bool inSet = false;
                for (const TaskEntry &e : s.value())
                    if (e.itt == refTaskTag && !e.started) { inSet = true; break; }
                if (inSet) {
                    removeTask(s.key(), refTaskTag);   // may erase s: stop here
                    found = true;
                    break;
                }
            }
        }
        if (!found && m_inflight.contains(refTaskTag)) {
            // Already running in the pool: it cannot be stopped mid-I/O. Its
            // response is suppressed, and the TMF response waits until it has
            // finished, so the initiator cannot retry the write before the
            // old one is on the disk.
            m_abortedItts.insert(refTaskTag);
            tmf.waitItts.insert(refTaskTag);
            found = true;
        }
        // RFC 3720 §10.5.1: a task that already completed (or never arrived)
        // is reported as "does not exist".
        if (!found) response = 0x01;
        break;
    }
    case 2:   // ABORT TASK SET
    case 4:   // CLEAR TASK SET
        tmf.waitItts = abortTasks(false, lunId);
        break;
    case 5: { // LUN RESET
        if (!m_lunMgr || !m_lunMgr->hasLun(lunId)) {
            response = 0x02;
            break;
        }
        tmf.waitItts = abortTasks(false, lunId);
        // Every I_T nexus is affected (SAM-5 LOGICAL UNIT RESET): tasks of
        // other sessions that have not started yet are dropped when they
        // would start (reset epoch), running ones are waited for, and the
        // other nexuses get UNIT ATTENTION 29/03.
        const uint64_t epoch = m_lunMgr->lunReset(lunId);
        if (m_scsiHandler)
            m_scsiHandler->acknowledgeReset(lunId, epoch);
        tmf.drainLuns << lunId;
        tmf.drainBarrier = m_lunMgr->commandBarrier();
        QSharedPointer<LunManager> mgr = m_lunMgr;
        tmf.finalAction = [mgr, lunId]() {
            if (auto backend = mgr->backend(lunId)) {
                if (backend->isOpen() && !backend->flush())
                    qWarning() << "LUN RESET: flush of LUN" << lunId << "failed";
            }
            if (auto pr = mgr->reservations(lunId))
                pr->reset();   // releases an SPC-2 reservation; PRs persist
        };
        break;
    }
    case 6:   // TARGET WARM RESET
    case 7: { // TARGET COLD RESET: also drops the connection after replying
        tmf.waitItts = abortTasks(true, 0);
        if (m_lunMgr) {
            for (uint64_t id : m_lunMgr->lunIds()) {
                const uint64_t epoch = m_lunMgr->lunReset(id);
                if (m_scsiHandler)
                    m_scsiHandler->acknowledgeReset(id, epoch);
                tmf.drainLuns << id;
            }
            tmf.drainBarrier = m_lunMgr->commandBarrier();
            QSharedPointer<LunManager> mgr = m_lunMgr;
            tmf.finalAction = [mgr]() {
                for (uint64_t id : mgr->lunIds())
                    if (auto pr = mgr->reservations(id))
                        pr->reset();
            };
        }
        tmf.closeAfter = (function == 7);
        break;
    }
    case 8:   // TASK REASSIGN needs ErrorRecoveryLevel 2
        response = 0x04;
        break;
    default:  // CLEAR ACA and anything unknown
        response = 0x05;
        break;
    }

    m_pendingTmfs.append(std::move(tmf));
    completeTmfs();
}

void iSCSISession::completeTmfs()
{
    // Responses go out in arrival order: a later TMF never overtakes an
    // earlier one that is still waiting.
    while (!m_pendingTmfs.isEmpty()) {
        PendingTmf &t = m_pendingTmfs.first();
        if (!t.waitItts.isEmpty())
            break;
        bool drained = true;
        if (m_lunMgr)
            for (uint64_t id : t.drainLuns)
                if (!m_lunMgr->commandsDrained(id, t.drainBarrier)) { drained = false; break; }
        if (!drained) {
            // Commands of other sessions: no notification, poll.
            if (!m_tmfTimer.isActive())
                m_tmfTimer.start();
            break;
        }
        finishTmf(m_pendingTmfs.takeFirst());
        // finishTmf may complete asynchronously; it calls completeTmfs() again.
        return;
    }
    if (m_pendingTmfs.isEmpty() || !m_pendingTmfs.first().waitItts.isEmpty())
        m_tmfTimer.stop();
}

void iSCSISession::finishTmf(PendingTmf tmf)
{
    auto send = [this](const PendingTmf &t) {
        if (m_socket && m_socket->state() == QAbstractSocket::ConnectedState) {
            sendPDU(iSCSIPDU::buildTaskMgmtResponse(t.pdu, t.response, m_statSN++, m_expCmdSN));
            if (t.closeAfter)
                QTimer::singleShot(100, m_socket, &QTcpSocket::disconnectFromHost);
        }
    };
    if (!tmf.finalAction) {
        send(tmf);
        completeTmfs();
        return;
    }
    // The flush can take long (RAID 5 cache): run it off the GUI thread. The
    // watcher is a child of the session, whose destructor waits for it.
    auto *watcher = new QFutureWatcher<void>(this);
    QPointer<iSCSISession> self(this);
    connect(watcher, &QFutureWatcher<void>::finished, this, [self, watcher, tmf, send]() {
        if (self) {
            send(tmf);
            self->completeTmfs();
        }
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run(tmf.finalAction));
}

bool iSCSISession::ittInUse(uint32_t itt) const
{
    if (m_inflight.contains(itt))
        return true;
    for (auto it = m_pendingWrites.cbegin(); it != m_pendingWrites.cend(); ++it)
        if (qFromBigEndian(it.value().origCmd.bhs.init_task_tag) == itt)
            return true;
    for (auto s = m_taskSets.cbegin(); s != m_taskSets.cend(); ++s)
        for (const TaskEntry &e : s.value())
            if (e.itt == itt)
                return true;
    return false;
}

QSet<uint32_t> iSCSISession::abortTasks(bool allLuns, uint64_t lunId)
{
    for (auto it = m_pendingWrites.begin(); it != m_pendingWrites.end(); ) {
        if (allLuns || it.value().origCmd.lunFromBhs() == lunId)
            it = m_pendingWrites.erase(it);
        else
            ++it;
    }
    QSet<uint32_t> running;
    for (auto it = m_inflight.cbegin(); it != m_inflight.cend(); ++it) {
        if (allLuns || it.value() == lunId) {
            m_abortedItts.insert(it.key());
            running.insert(it.key());
        }
    }
    // Tasks not started yet are dropped; running ones stay in the task set
    // until they finish (their responses are suppressed above).
    for (auto s = m_taskSets.begin(); s != m_taskSets.end(); ) {
        if (allLuns || s.key() == lunId) {
            QList<TaskEntry> &set = s.value();
            for (int i = set.size() - 1; i >= 0; --i)
                if (!set[i].started) set.removeAt(i);
            if (set.isEmpty()) { s = m_taskSets.erase(s); continue; }
        }
        ++s;
    }
    return running;
}

// ═══════════════════════════════════════════════
// DATA-OUT
// ═══════════════════════════════════════════════
void iSCSISession::handleDataOut(const iSCSIPDU &pdu)
{
    uint32_t ttt = qFromBigEndian(pdu.bhs.ttt);
    uint32_t itt = qFromBigEndian(pdu.bhs.init_task_tag);

    QMap<uint32_t, PendingWrite>::iterator it;

    if (ttt == 0xFFFFFFFF) {
        // Unsolicited DATA-OUT (InitialR2T=No): the initiator does not know our
        // internally-generated TTT yet, so it uses 0xFFFFFFFF.  Match by the
        // Initiator Task Tag, which is the same as in the original SCSI command.
        it = m_pendingWrites.end();
        for (auto i = m_pendingWrites.begin(); i != m_pendingWrites.end(); ++i) {
            if (qFromBigEndian(i.value().origCmd.bhs.init_task_tag) == itt) {
                it = i;
                break;
            }
        }
    } else {
        // Solicited DATA-OUT: use our generated TTT (from R2T) directly.
        it = m_pendingWrites.find(ttt);
    }

    if (it == m_pendingWrites.end()) {
        emit logMessage(QString("[%1] DATA_OUT unknown TTT=0x%2 ITT=0x%3")
                        .arg(peerInfo())
                        .arg(ttt, 8, 16, QChar('0'))
                        .arg(itt, 8, 16, QChar('0')));
        return;
    }

    auto &pw = it.value();

    // RFC 3720 §10.7: DATA-OUT carries a Buffer Offset — use it to place data
    // at the correct position in the pre-allocated write buffer.
    uint32_t bufferOffset = readBE32(pdu.bhs.opcode_specific + 8);
    uint32_t chunkSize    = (uint32_t)pdu.dataSegment.size();
    // DataPDUInOrder=Yes and DataSequenceInOrder=Yes are negotiated, and
    // MaxOutstandingR2T=1: the data must arrive strictly in order, so each
    // PDU starts exactly where the previous one ended. Anything else (a gap,
    // an overlap, data past the end) would leave zero-filled holes or mix
    // two versions of a range; the command fails instead of writing that.
    // 64-bit sum: a 32-bit one wraps for offsets near 4 GB.
    if (bufferOffset != pw.receivedLength
            || (uint64_t)bufferOffset + chunkSize > pw.expectedLength) {
        emit logMessage(QString("[%1] DATA_OUT out of order: offset=%2 size=%3 expected offset=%4 "
                                "of %5, failing command")
                        .arg(peerInfo()).arg(bufferOffset).arg(chunkSize)
                        .arg(pw.receivedLength).arg(pw.expectedLength));
        iSCSIPDU origCmd = pw.origCmd;
        m_pendingWrites.erase(it);
        sendPDU(iSCSIPDU::buildScsiResponse(origCmd, ScsiStatus::CHECK_CONDITION, m_statSN++,
                iSCSIPDU::buildSenseData(SenseKey::ABORTED_COMMAND, 0x4B, 0x00), // data phase error
                m_expCmdSN));
        removeTask(origCmd.lunFromBhs(), qFromBigEndian(origCmd.bhs.init_task_tag));
        return;
    }
    memcpy(pw.data.data() + bufferOffset, pdu.dataSegment.constData(), chunkSize);
    pw.receivedLength = bufferOffset + chunkSize;

    bool isFinal = (pdu.bhs.flags & 0x80) != 0;

    if (pw.receivedLength == pw.expectedLength) {
        // All write data accumulated — move out and dispatch async.
        iSCSIPDU origCmd   = pw.origCmd;
        QByteArray allData = std::move(pw.data); // move: no copy of the write buffer
        uint32_t expLen    = pw.expectedLength;
        m_pendingWrites.erase(it); // remove before async so TTT is free

        const uint8_t *cdb = origCmd.bhs.opcode_specific;
        uint64_t lunId = origCmd.lunFromBhs();
        executeScsiAsync(origCmd, cdb, 16, lunId, expLen, std::move(allData));
    } else if (isFinal) {
        // Burst complete but more data needed — send next R2T.
        // Use pw.nextTTT (our generated TTT) so the initiator uses it for
        // the subsequent solicited DATA-OUT, making lookup unambiguous.
        // Use pw.r2tSN (post-increment) to keep R2TSN monotonically increasing
        // regardless of whether an initial R2T was sent or not.
        uint32_t desiredOffset = pw.receivedLength;
        uint32_t desiredLen = qMin(m_maxBurstLength, pw.expectedLength - pw.receivedLength);
        // RFC 3720 §10.8: R2T carries current StatSN but does NOT increment it.
        iSCSIPDU r2t = iSCSIPDU::buildR2T(pw.origCmd, m_statSN, pw.r2tSN++,
                                            desiredOffset, desiredLen, pw.nextTTT, m_expCmdSN);
        sendPDU(r2t);
    }
}

// ═══════════════════════════════════════════════
// NOP-OUT
// ═══════════════════════════════════════════════
void iSCSISession::handleNopOut(const iSCSIPDU &pdu)
{
    uint32_t itt = qFromBigEndian(pdu.bhs.init_task_tag);
    if (itt != 0xFFFFFFFF) {
        // Initiator-initiated NOP, respond
        iSCSIPDU nop = iSCSIPDU::buildNopIn(pdu.bhs.init_task_tag, 0xFFFFFFFF,
                                              m_statSN++, m_expCmdSN);
        if (!pdu.dataSegment.isEmpty()) {
            nop.dataSegment = pdu.dataSegment;
            nop.setDataLength(pdu.dataSegment.size());
        }
        sendPDU(nop);
    }
    // ITT=0xFFFFFFFF = response to our NOP-In ping — ignore
}

// ═══════════════════════════════════════════════
// LOGOUT
// ═══════════════════════════════════════════════
void iSCSISession::handleLogoutRequest(const iSCSIPDU &pdu)
{
    emit logMessage(QString("[%1] Logout requested").arg(peerInfo()));
    m_phase = Logout;
    m_nopTimer.stop();

    iSCSIPDU resp = iSCSIPDU::buildLogoutResponse(pdu, m_statSN++, m_expCmdSN);
    sendPDU(resp);

    QTimer::singleShot(100, m_socket, &QTcpSocket::disconnectFromHost);
}

// ═══════════════════════════════════════════════
// CHAP
// ═══════════════════════════════════════════════
QMap<QString, QString> iSCSISession::generateChapChallenge()
{
    QMap<QString, QString> kvp;
    kvp["CHAP_A"] = "5"; // MD5

    // QRandomGenerator::system() is the OS CSPRNG; global() is a seeded PRNG
    // and is not meant for authentication challenges.
    QRandomGenerator *rng = QRandomGenerator::system();
    m_chapId = (uint8_t)(rng->generate() & 0xFF);
    kvp["CHAP_I"] = QString::number(m_chapId);

    m_chapChallenge.resize(16);
    for (int i = 0; i < 16; ++i)
        m_chapChallenge[i] = (char)(rng->generate() & 0xFF);

    kvp["CHAP_C"] = "0x" + m_chapChallenge.toHex();
    return kvp;
}

bool iSCSISession::processChapResponse(const QMap<QString, QString> &kvp)
{
    if (!kvp.contains("CHAP_N") || !kvp.contains("CHAP_R")) {
        emit logMessage(QString("[%1] CHAP: missing CHAP_N or CHAP_R in response").arg(peerInfo()));
        return false;
    }

    QString name = kvp["CHAP_N"];
    QString responseHex = kvp["CHAP_R"];

    if (name != m_targetConfig.chap.username) {
        emit logMessage(QString("[%1] CHAP: username mismatch: got '%2', expected '%3'")
                        .arg(peerInfo(), name, m_targetConfig.chap.username));
        return false;
    }

    // RFC 3720 §5.1: binary values are hex ("0x…") or base64 ("0b…").
    QByteArray clientResponse;
    if (responseHex.startsWith("0x") || responseHex.startsWith("0X"))
        clientResponse = QByteArray::fromHex(responseHex.mid(2).toUtf8());
    else if (responseHex.startsWith("0b") || responseHex.startsWith("0B"))
        clientResponse = QByteArray::fromBase64(responseHex.mid(2).toUtf8());
    else
        clientResponse = QByteArray::fromHex(responseHex.toUtf8());

    QByteArray expected;
    expected.append((char)m_chapId);
    expected.append(m_targetConfig.chap.secret.toUtf8());
    expected.append(m_chapChallenge);

    QByteArray hash = QCryptographicHash::hash(expected, QCryptographicHash::Md5);

    // Constant-time comparison; the expected hash is never logged.
    uint8_t diff = (hash.size() == clientResponse.size()) ? 0 : 1;
    for (int i = 0; i < hash.size() && i < clientResponse.size(); ++i)
        diff |= (uint8_t)(hash[i] ^ clientResponse[i]);
    if (diff != 0) {
        emit logMessage(QString("[%1] CHAP: response does not match the configured secret")
                        .arg(peerInfo()));
        return false;
    }

    return true;
}

static QByteArray decodeChapBinary(const QString &v)
{
    // RFC 3720 §5.1: binary values are hex ("0x…") or base64 ("0b…").
    if (v.startsWith("0x") || v.startsWith("0X"))
        return QByteArray::fromHex(v.mid(2).toUtf8());
    if (v.startsWith("0b") || v.startsWith("0B"))
        return QByteArray::fromBase64(v.mid(2).toUtf8());
    return QByteArray::fromHex(v.toUtf8());
}

bool iSCSISession::processMutualChap(const QMap<QString, QString> &kvp,
                                     QMap<QString, QString> &reply)
{
    const ChapConfig &chap = m_targetConfig.chap;
    const bool asked = kvp.contains("CHAP_I") || kvp.contains("CHAP_C");

    if (!asked) {
        if (chap.mutual) {
            emit logMessage(QString("[%1] CHAP: mutual CHAP is required but the initiator "
                                    "did not send CHAP_I/CHAP_C").arg(peerInfo()));
            return false;
        }
        return true;
    }
    if (!chap.mutual || chap.mutualSecret.isEmpty()) {
        emit logMessage(QString("[%1] CHAP: initiator requested mutual CHAP, "
                                "which is not configured for this target").arg(peerInfo()));
        return false;
    }

    bool ok = false;
    const uint id = kvp.value("CHAP_I").toUInt(&ok, 0);
    const QByteArray challenge = decodeChapBinary(kvp.value("CHAP_C"));
    if (!ok || id > 255 || challenge.isEmpty() || challenge.size() > 1024) {
        emit logMessage(QString("[%1] CHAP: invalid CHAP_I/CHAP_C from initiator").arg(peerInfo()));
        return false;
    }
    // A reflected challenge would let an attacker get our own challenge
    // answered by us (RFC 3720 §8.2.1).
    if (challenge == m_chapChallenge) {
        emit logMessage(QString("[%1] CHAP: initiator reflected the target challenge").arg(peerInfo()));
        return false;
    }
    if (chap.mutualSecret == chap.secret) {
        emit logMessage(QString("[%1] CHAP: mutual secret equals the initiator secret; refusing")
                        .arg(peerInfo()));
        return false;
    }

    QByteArray input;
    input.append((char)id);
    input.append(chap.mutualSecret.toUtf8());
    input.append(challenge);
    reply["CHAP_N"] = chap.mutualUsername;
    reply["CHAP_R"] = "0x" + QCryptographicHash::hash(input, QCryptographicHash::Md5).toHex();
    return true;
}

// ═══════════════════════════════════════════════
// ASYNC SCSI DISPATCH
// ═══════════════════════════════════════════════
void iSCSISession::enqueueTask(uint64_t lunId, uint32_t itt, uint8_t attr)
{
    TaskEntry e;
    e.itt = itt;
    e.attr = attr;
    e.resetEpoch = m_lunMgr ? m_lunMgr->resetEpoch(lunId) : 0;
    m_taskSets[lunId].append(std::move(e));
}

void iSCSISession::removeTask(uint64_t lunId, uint32_t itt)
{
    auto it = m_taskSets.find(lunId);
    if (it == m_taskSets.end()) return;
    QList<TaskEntry> &set = it.value();
    for (int i = 0; i < set.size(); ++i) {
        if (set[i].itt == itt) {
            set.removeAt(i);
            break;
        }
    }
    if (set.isEmpty())
        m_taskSets.erase(it);
    else
        pumpTaskSet(lunId);
}

void iSCSISession::pumpTaskSet(uint64_t lunId)
{
    enum { AttrSimple = 1, AttrOrdered = 2, AttrHeadOfQueue = 3 };
    auto it = m_taskSets.find(lunId);
    if (it == m_taskSets.end()) return;
    QList<TaskEntry> &set = it.value();

    // A LUN reset from another session aborted the tasks that arrived before
    // it: those that have not started are dropped without a response (TAS=0).
    if (m_lunMgr) {
        const uint64_t epoch = m_lunMgr->resetEpoch(lunId);
        for (int i = set.size() - 1; i >= 0; --i)
            if (!set[i].started && set[i].resetEpoch != epoch)
                set.removeAt(i);
        if (set.isEmpty()) {
            m_taskSets.erase(it);
            return;
        }
    }

    QList<std::function<void()>> toStart;
    bool olderUnfinished = false;   // some older task has not completed
    bool blocked = false;           // an older ORDERED task has not completed
    for (TaskEntry &e : set) {
        const bool canStart = e.ready && !e.started;
        if (e.attr == AttrHeadOfQueue) {
            if (canStart) { e.started = true; toStart.append(std::move(e.start)); }
        } else if (e.attr == AttrOrdered) {
            if (canStart && !olderUnfinished) { e.started = true; toStart.append(std::move(e.start)); }
            blocked = true;
        } else if (canStart && !blocked) {
            e.started = true;
            toStart.append(std::move(e.start));
        }
        olderUnfinished = true;
    }
    // Started after the scan: start() only queues work to the thread pool,
    // but it must not run while `set` is being iterated.
    for (auto &f : toStart)
        f();
}

void iSCSISession::executeScsiAsync(const iSCSIPDU &origPdu,
                                     const uint8_t *cdb, int cdbLen,
                                     uint64_t lunId, uint32_t expectedLen,
                                     QByteArray writeData)
{
    if (!m_scsiHandler) return;

    QByteArray cdbData(reinterpret_cast<const char*>(cdb), cdbLen);
    const uint32_t itt = qFromBigEndian(origPdu.bhs.init_task_tag);
    auto launch = [this, origPdu, cdbData, lunId, expectedLen, writeData]() {
        startScsi(origPdu, cdbData, lunId, expectedLen, writeData);
    };

    auto setIt = m_taskSets.find(lunId);
    if (setIt != m_taskSets.end()) {
        for (TaskEntry &e : setIt.value()) {
            if (e.itt == itt && !e.ready) {
                e.ready = true;
                e.start = launch;
                pumpTaskSet(lunId);
                return;
            }
        }
    }
    // Not in the task set: it was aborted (task management or a LUN reset
    // from another session) while its data was still arriving. Never run it.
    emit logMessage(QString("[%1] Task ITT 0x%2 was aborted before it started, dropped")
                    .arg(peerInfo()).arg(itt, 8, 16, QChar('0')));
}

void iSCSISession::startScsi(const iSCSIPDU &origPdu, const QByteArray &cdbData,
                             uint64_t lunId, uint32_t expectedLen, QByteArray writeData)
{
    if (!m_scsiHandler) return;
    ScsiHandler *handler = m_scsiHandler;

    auto *watcher = new QFutureWatcher<ScsiResult>(this);
    QPointer<iSCSISession> self(this);

    uint32_t itt = qFromBigEndian(origPdu.bhs.init_task_tag);
    // handleScsiCommand refuses a live ITT, so this never replaces an entry.
    m_inflight.insert(itt, lunId);

    connect(watcher, &QFutureWatcher<ScsiResult>::finished, this,
            [self, watcher, origPdu, lunId]() mutable {
        if (self)
            self->onAsyncScsiDone(origPdu, lunId, watcher->result());
        watcher->deleteLater();
    });

    // Registered with the LunManager for the whole execution, so a LUN reset
    // from any session can wait until this command is off the disk.
    QSharedPointer<LunManager> mgr = m_lunMgr;
    const uint64_t token = mgr ? mgr->beginCommand(lunId) : 0;

    // Move write data into the lambda to avoid copying large write buffers.
    watcher->setFuture(QtConcurrent::run(
        [handler, mgr, token, cdbData, lunId, expectedLen,
         writeData = std::move(writeData)]() mutable -> ScsiResult {
            ScsiResult r = handler->handleCommand(
                reinterpret_cast<const uint8_t*>(cdbData.constData()),
                cdbData.size(), lunId, expectedLen, writeData);
            if (mgr)
                mgr->endCommand(lunId, token);
            return r;
        }
    ));
}

void iSCSISession::onAsyncScsiDone(const iSCSIPDU &origPdu, uint64_t lunId,
                                   const ScsiResult &result)
{
    uint32_t itt = qFromBigEndian(origPdu.bhs.init_task_tag);
    m_inflight.remove(itt);
    // Frees the task set slot; tasks it held back are queued to the pool now,
    // their responses can only follow this one (sent below, same thread).
    removeTask(lunId, itt);
    if (m_abortedItts.remove(itt)) {
        // Aborted by task management: no response for this task. A TMF
        // response that waited for it may go out now.
        for (PendingTmf &t : m_pendingTmfs)
            t.waitItts.remove(itt);
        completeTmfs();
        return;
    }

    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return;

    if (result.status != ScsiStatus::GOOD) {
        QString senseInfo;
        if (result.senseData.size() >= 14) {
            const uint8_t *s = reinterpret_cast<const uint8_t*>(result.senseData.constData());
            uint8_t senseKey = s[2] & 0x0F;
            uint8_t asc = s[12];
            uint8_t ascq = s[13];
            senseInfo = QString(" senseKey=0x%1 asc=0x%2 ascq=0x%3")
                        .arg(senseKey, 2, 16, QChar('0'))
                        .arg(asc, 2, 16, QChar('0'))
                        .arg(ascq, 2, 16, QChar('0'));
        }
        emit logMessage(QString("[%1] SCSI error: status=0x%2 senseLen=%3%4")
                        .arg(peerInfo())
                        .arg(result.status, 2, 16, QChar('0'))
                        .arg(result.senseData.size())
                        .arg(senseInfo));
    }

    // Status may ride on the last Data-In only when it is GOOD; an error
    // with sense data needs a SCSI Response PDU (RFC 3720 §10.7.3).
    if (result.status == ScsiStatus::GOOD && result.hasData && !result.responseData.isEmpty()) {
        sendDataIn(origPdu, result.responseData, result.status);
    } else {
        // A read that returned nothing still owes the initiator a residual:
        // the whole expected length was not transferred.
        uint32_t underflow = 0;
        bool readBit = (origPdu.bhs.flags & 0x40) != 0;
        if (result.status == ScsiStatus::GOOD && readBit)
            underflow = qFromBigEndian(origPdu.bhs.ttt);   // Expected Data Transfer Length
        sendPDU(iSCSIPDU::buildScsiResponse(origPdu, result.status, m_statSN++,
                                             result.senseData, m_expCmdSN, underflow));
    }
}

// ═══════════════════════════════════════════════
// SEND HELPERS
// ═══════════════════════════════════════════════
void iSCSISession::sendPDU(const iSCSIPDU &pdu)
{
    if (m_socket && m_socket->state() == QAbstractSocket::ConnectedState) {
        QByteArray data = pdu.serialize();
        m_socket->write(data);
        m_socket->flush();
    }
}

void iSCSISession::sendDataIn(const iSCSIPDU &request, const QByteArray &data, uint8_t scsiStatus)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return;

    uint32_t maxSegment = qMin(m_maxRecvDataSegmentLength, MAX_DATA_IN_PDU_SIZE);
    if (maxSegment == 0) maxSegment = 8192; // Safety minimum

    // Get expected transfer length from the SCSI Command PDU
    uint32_t expectedTransferLen = qFromBigEndian(request.bhs.ttt);

    uint32_t offset = 0;
    uint32_t dataSN = 0;
    uint32_t totalLen = data.size();

    // Never send more than the initiator's buffer holds: truncate to the
    // Expected Data Transfer Length and report the excess as overflow.
    uint32_t overflow = 0;
    if (totalLen > expectedTransferLen) {
        overflow = totalLen - expectedTransferLen;
        totalLen = expectedTransferLen;
    }
    if (totalLen == 0) {
        sendPDU(iSCSIPDU::buildScsiResponse(request, scsiStatus, m_statSN++,
                                             QByteArray(), m_expCmdSN));
        return;
    }

    // Accumulate all PDUs into one buffer and write in a single syscall.
    // This reduces per-PDU overhead and lets the OS TCP stack coalesce packets.
    QByteArray outBuf;
    outBuf.reserve(totalLen + (totalLen / maxSegment + 1) * 48);

    while (offset < totalLen) {
        uint32_t chunkLen = qMin(maxSegment, totalLen - offset);
        bool isFinal = (offset + chunkLen >= totalLen);

        QByteArray chunk = data.mid(offset, chunkLen);

        iSCSIPDU di = iSCSIPDU::buildDataIn(request, chunk, m_statSN,
                                              dataSN++, offset, isFinal,
                                              isFinal, scsiStatus,
                                              m_expCmdSN, expectedTransferLen,
                                              isFinal ? overflow : 0);
        if (isFinal) m_statSN++;
        outBuf.append(di.serialize());
        offset += chunkLen;
    }

    m_socket->write(outBuf);
    m_socket->flush();
}

void iSCSISession::sendLoginReject(const iSCSIPDU &request, uint8_t statusClass, uint8_t statusDetail)
{
    iSCSIPDU resp = iSCSIPDU::buildLoginResponse(request,
        LoginStage::SECURITY_NEGOTIATION, LoginStage::SECURITY_NEGOTIATION,
        false, 0, m_statSN++);
    resp.bhs.opcode_specific[4] = statusClass;
    resp.bhs.opcode_specific[5] = statusDetail;
    sendPDU(resp);

    QTimer::singleShot(100, m_socket, &QTcpSocket::disconnectFromHost);
}
