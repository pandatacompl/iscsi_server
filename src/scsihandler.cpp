#include "scsihandler.h"
#include <QDebug>
#include <cstring>

ScsiHandler::ScsiHandler(QSharedPointer<LunManager> lunMgr)
    : m_lunMgr(std::move(lunMgr))
{
    // Changes that happened before this session logged in are not news to it.
    m_seenLunSetGen = m_lunMgr->lunSetGeneration();
    for (uint64_t id : m_lunMgr->lunIds()) {
        uint64_t gen; uint8_t asc, ascq;
        if (m_lunMgr->lunChange(id, gen, asc, ascq))
            m_seenLunGen.insert(id, gen);
        m_seenResetEpoch.insert(id, m_lunMgr->resetEpoch(id));
    }
}

void ScsiHandler::acknowledgeReset(uint64_t lunId, uint64_t epoch)
{
    QMutexLocker lock(&m_uaMutex);
    m_seenResetEpoch.insert(lunId, epoch);
}

ScsiHandler::~ScsiHandler()
{
    // The session (I_T nexus) is gone: its SPC-2 reservations are released.
    if (m_nexus.isEmpty()) return;
    for (uint64_t id : m_lunMgr->lunIds())
        if (auto pr = m_lunMgr->reservations(id))
            pr->nexusLost(m_nexus);
}

void ScsiHandler::setInitiatorPort(const QString &name)
{
    m_nexus = name;
    m_transportId = PersistentReservations::makeTransportId(name);
}

bool ScsiHandler::takeUnitAttention(uint64_t lunId, ScsiResult &out)
{
    QMutexLocker lock(&m_uaMutex);

    uint64_t setGen = m_lunMgr->lunSetGeneration();
    if (setGen != m_seenLunSetGen) {
        m_seenLunSetGen = setGen;
        out = makeCheckCondition(SenseKey::UNIT_ATTENTION, 0x3F, 0x0E); // REPORTED LUNS DATA HAS CHANGED
        return true;
    }

    // LUN reset issued through another session: its tasks on this nexus
    // were aborted.
    {
        const uint64_t epoch = m_lunMgr->resetEpoch(lunId);
        auto rit = m_seenResetEpoch.find(lunId);
        if (rit == m_seenResetEpoch.end()) {
            m_seenResetEpoch.insert(lunId, epoch);
        } else if (rit.value() != epoch) {
            rit.value() = epoch;
            out = makeCheckCondition(SenseKey::UNIT_ATTENTION, 0x29, 0x03); // LOGICAL UNIT RESET OCCURRED
            return true;
        }
    }

    // Reservations preempted / released / cleared by another session.
    if (!m_nexus.isEmpty()) {
        if (auto pr = m_lunMgr->reservations(lunId)) {
            uint8_t prAsc, prAscq;
            if (pr->takeUnitAttention(m_nexus, prAsc, prAscq)) {
                out = makeCheckCondition(SenseKey::UNIT_ATTENTION, prAsc, prAscq);
                return true;
            }
        }
    }

    uint64_t gen; uint8_t asc, ascq;
    if (!m_lunMgr->lunChange(lunId, gen, asc, ascq))
        return false;
    auto it = m_seenLunGen.find(lunId);
    if (it == m_seenLunGen.end()) {
        // New LUN: already announced through REPORTED LUNS DATA HAS CHANGED.
        m_seenLunGen.insert(lunId, gen);
        return false;
    }
    if (it.value() != gen) {
        it.value() = gen;
        out = makeCheckCondition(SenseKey::UNIT_ATTENTION, asc, ascq);
        return true;
    }
    return false;
}

uint64_t ScsiHandler::deviceIdHash(uint64_t lunId) const
{
    // FNV-1a over "IQN/LUN": stable across restarts, different per target.
    QByteArray key = m_targetIqn.toUtf8() + '/' + QByteArray::number((qulonglong)lunId);
    uint64_t h = 1469598103934665603ULL;
    for (char c : key) {
        h ^= (uint8_t)c;
        h *= 1099511628211ULL;
    }
    return h;
}

// The response data is cut to the ALLOCATION LENGTH of the CDB (SPC-4 4.2.5.6),
// not to the iSCSI Expected Data Transfer Length: sendDataIn cuts it to that
// and reports the excess as residual overflow (O bit), which the initiator
// needs to learn the full length. Allocation length 0 means no data.
static QByteArray toAllocLen(const QByteArray &data, uint32_t allocLen)
{
    return (allocLen >= (uint32_t)data.size()) ? data : data.left((int)allocLen);
}

ScsiResult ScsiHandler::makeCheckCondition(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    ScsiResult r;
    r.status = ScsiStatus::CHECK_CONDITION;
    r.senseData = iSCSIPDU::buildSenseData(senseKey, asc, ascq);
    return r;
}

ScsiResult ScsiHandler::handleCommand(const uint8_t *cdb, int cdbLen, uint64_t lunId,
                                       uint32_t expectedTransferLen,
                                       const QByteArray &writeData)
{
    if (cdbLen < 1) {
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x20, 0x00); // Invalid command
    }

    uint8_t opcode = cdb[0];

    // REPORT LUNS, INQUIRY, and REQUEST SENSE work without a valid LUN
    if (opcode == ScsiOp::REPORT_LUNS) {
        return handleReportLuns(cdb, expectedTransferLen);
    }

    if (opcode == ScsiOp::INQUIRY) {
        return handleInquiry(cdb, lunId, expectedTransferLen);
    }

    if (opcode == ScsiOp::REQUEST_SENSE) {
        return handleRequestSense(cdb, expectedTransferLen);
    }

    // All other commands require a valid LUN
    if (!m_lunMgr->hasLun(lunId)) {
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x25, 0x00); // LUN not supported
    }

    // After a hot-reload replaced or changed this LUN, the first command
    // gets UNIT ATTENTION so the initiator re-reads capacity / mode data
    // instead of trusting its cached view of the old device.
    {
        ScsiResult ua;
        if (takeUnitAttention(lunId, ua))
            return ua;
    }

    if (!reservationAllows(opcode, lunId)) {
        ScsiResult r;
        r.status = ScsiStatus::RESERVATION_CONFLICT;
        return r;
    }

    switch (opcode) {
    case ScsiOp::TEST_UNIT_READY:
        return handleTestUnitReady(lunId);

    case ScsiOp::READ_CAPACITY_10:
        return handleReadCapacity10(lunId);

    case ScsiOp::SERVICE_ACTION_16: {
        uint8_t sa = cdb[1] & 0x1F;
        if (sa == ScsiOp::READ_CAPACITY_16) {
            uint32_t allocLen = readBE32(cdb + 10);
            return handleReadCapacity16(cdb, lunId, allocLen);
        }
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x20, 0x00);
    }

    case ScsiOp::READ_10:
        return handleRead10(cdb, lunId, expectedTransferLen);

    case ScsiOp::READ_16:
        return handleRead16(cdb, lunId, expectedTransferLen);

    case ScsiOp::WRITE_10:
        return handleWrite10(cdb, lunId, writeData);

    case ScsiOp::WRITE_16:
        return handleWrite16(cdb, lunId, writeData);

    case ScsiOp::MODE_SENSE_6:
        return handleModeSense6(cdb, lunId, expectedTransferLen);

    case ScsiOp::MODE_SENSE_10:
        return handleModeSense10(cdb, lunId, expectedTransferLen);

    case ScsiOp::MODE_SELECT_6:
        return handleModeSel6(cdb, lunId, writeData);

    case ScsiOp::MODE_SELECT_10:
        return handleModeSel10(cdb, lunId, writeData);

    case ScsiOp::START_STOP_UNIT:
        return handleStartStopUnit(cdb, lunId);

    case ScsiOp::RESERVE_6:
    case ScsiOp::RESERVE_10:
        return handleReserve(lunId);

    case ScsiOp::RELEASE_6:
    case ScsiOp::RELEASE_10:
        return handleRelease(lunId);

    case ScsiOp::PERSISTENT_RESERVE_IN:
        return handlePrIn(cdb, lunId, expectedTransferLen);

    case ScsiOp::PERSISTENT_RESERVE_OUT:
        return handlePrOut(cdb, lunId, writeData);

    case ScsiOp::SYNCHRONIZE_CACHE_10:
    case ScsiOp::SYNCHRONIZE_CACHE_16:
        return handleSynchronizeCache(lunId);

    case ScsiOp::VERIFY_10:
        return handleVerify10(cdb, lunId, writeData);

    case ScsiOp::VERIFY_16:
        return handleVerify16(cdb, lunId, writeData);

    case ScsiOp::WRITE_SAME_10:
        return handleWriteSame10(cdb, lunId, writeData);

    case ScsiOp::WRITE_SAME_16:
        return handleWriteSame16(cdb, lunId, writeData);

    default:
        qDebug() << "Unsupported SCSI opcode:" << Qt::hex << opcode;
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x20, 0x00); // Invalid command
    }
}

// ─── INQUIRY ───
ScsiResult ScsiHandler::handleInquiry(const uint8_t *cdb, uint64_t lunId, uint32_t /*edtl*/)
{
    bool evpd = (cdb[1] & 0x01) != 0;
    uint8_t pageCode = cdb[2];
    const uint32_t allocLen = readBE16(cdb + 3);

    ScsiResult r;

    if (evpd) {
        if (pageCode == 0x00) {
            // Supported VPD Pages
            QByteArray data(7, '\0');
            uint8_t *d = reinterpret_cast<uint8_t*>(data.data());
            d[0] = 0x00; // Peripheral qualifier + device type (disk)
            d[1] = 0x00; // Page code
            d[3] = 3;    // Page length
            d[4] = 0x00; // Supported pages: 0x00
            d[5] = 0x80; // Supported pages: 0x80 (unit serial number)
            d[6] = 0x83; // Supported pages: 0x83 (device identification)
            r.responseData = toAllocLen(data, allocLen);
        } else if (pageCode == 0x80) {
            // Unit Serial Number VPD. Without a configured serial, use a
            // stable per-target/per-LUN value: an empty serial makes LUNs of
            // different targets indistinguishable to the initiator.
            QString serial = m_lunMgr->lunSerialNumber(lunId);
            if (serial.isEmpty())
                serial = QString("%1").arg(deviceIdHash(lunId), 16, 16, QChar('0')).toUpper();
            QByteArray serialBytes = serial.toLatin1().left(20); // max 20 chars
            QByteArray data(4 + serialBytes.size(), '\0');
            uint8_t *d = reinterpret_cast<uint8_t*>(data.data());
            d[0] = 0x00; // Peripheral device type
            d[1] = 0x80; // Page code
            d[2] = 0x00; // Reserved
            d[3] = (uint8_t)serialBytes.size();
            memcpy(d + 4, serialBytes.constData(), serialBytes.size());
            r.responseData = toAllocLen(data, allocLen);
        } else if (pageCode == 0x83) {
            // Device Identification VPD. Identifiers are derived from the
            // target IQN + LUN, so LUN 0 of two targets is never reported as
            // the same device (Windows/MPIO would merge or offline them).
            const uint64_t h = deviceIdHash(lunId);
            QByteArray data(4, '\0');

            // Descriptor 1: NAA type 3 ("locally assigned", 8 bytes).
            {
                QByteArray desc(4 + 8, '\0');
                uint8_t *p = reinterpret_cast<uint8_t*>(desc.data());
                p[0] = 0x01;  // code set: binary
                p[1] = 0x03;  // association: LUN, designator type: NAA
                p[3] = 8;
                writeBE64(p + 4, (3ULL << 60) | (h & 0x0FFFFFFFFFFFFFFFULL));
                data.append(desc);
            }
            // Descriptor 2: T10 vendor ID (vendor + unique hex), ASCII.
            {
                QByteArray ident = m_vendorId.toLatin1().leftJustified(8, ' ', true)
                                 + QByteArray::number((qulonglong)h, 16).rightJustified(16, '0').toUpper();
                QByteArray desc(4, '\0');
                uint8_t *p = reinterpret_cast<uint8_t*>(desc.data());
                p[0] = 0x02;  // code set: ASCII
                p[1] = 0x01;  // association: LUN, designator type: T10 vendor ID
                p[3] = (uint8_t)ident.size();
                data.append(desc);
                data.append(ident);
            }

            uint8_t *d = reinterpret_cast<uint8_t*>(data.data());
            d[0] = 0x00; // Peripheral device type
            d[1] = 0x83; // Page code
            writeBE16(d + 2, (uint16_t)(data.size() - 4)); // Page length

            r.responseData = toAllocLen(data, allocLen);
        } else {
            return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00); // Invalid field in CDB
        }
    } else {
        // Standard INQUIRY. A page code without EVPD is invalid (SPC-4).
        if (pageCode != 0)
            return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);
        QByteArray data(96, '\0');
        uint8_t *d = reinterpret_cast<uint8_t*>(data.data());

        if (!m_lunMgr->hasLun(lunId)) {
            d[0] = 0x7F; // Peripheral qualifier=3 (not accessible), type=0x1F
        } else {
            d[0] = 0x00; // Disk device
        }

        d[1] = 0x00; // Not removable
        d[2] = 0x06; // SPC-4 version
        d[3] = 0x02; // Response data format = 2 (SPC)
        d[4] = 91;   // Additional length (96 - 5)
        d[5] = 0x00;
        d[6] = 0x00;
        d[7] = 0x02; // CmdQue=1

        // Vendor ID (8 bytes at offset 8)
        QByteArray vendor = m_vendorId.toUtf8().leftJustified(8, ' ', true);
        memcpy(d + 8, vendor.constData(), 8);

        // Product ID (16 bytes at offset 16): use LUN serial number if set
        QString serial = m_lunMgr->lunSerialNumber(lunId);
        QString productStr = serial.isEmpty() ? m_productId : serial;
        QByteArray product = productStr.toUtf8().leftJustified(16, ' ', true);
        memcpy(d + 16, product.constData(), 16);

        // Product Revision (4 bytes at offset 32)
        memcpy(d + 32, "0.0 ", 4);

        r.responseData = toAllocLen(data, allocLen);
    }

    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// ─── TEST UNIT READY ───
ScsiResult ScsiHandler::handleTestUnitReady(uint64_t lunId)
{
    auto backend = m_lunMgr->backend(lunId);
    if (!backend)   // LUN exists but its backend is being reopened
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x01); // becoming ready
    if (!backend->isOpen()) {
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x03); // Manual intervention required
    }
    ScsiResult r;
    r.status = ScsiStatus::GOOD;
    return r;
}

// ─── READ CAPACITY (10) ───
ScsiResult ScsiHandler::handleReadCapacity10(uint64_t lunId)
{
    uint64_t sectors = m_lunMgr->lunSizeSectors(lunId);
    if (sectors == 0) {
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x03);
    }

    ScsiResult r;
    r.responseData.resize(8);
    uint8_t *d = reinterpret_cast<uint8_t*>(r.responseData.data());

    uint64_t lastLBA = sectors - 1;
    if (lastLBA > 0xFFFFFFFF) {
        // Too large for READ CAPACITY 10, return 0xFFFFFFFF
        writeBE32(d, 0xFFFFFFFF);
    } else {
        writeBE32(d, (uint32_t)lastLBA);
    }
    writeBE32(d + 4, m_lunMgr->lunSectorSize(lunId));

    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// ─── READ CAPACITY (16) ───
ScsiResult ScsiHandler::handleReadCapacity16(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen)
{
    Q_UNUSED(cdb)
    uint64_t sectors = m_lunMgr->lunSizeSectors(lunId);
    if (sectors == 0) {
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x03);
    }

    QByteArray data(32, '\0');
    uint8_t *d = reinterpret_cast<uint8_t*>(data.data());

    uint64_t lastLBA = sectors - 1;
    writeBE64(d, lastLBA);
    writeBE32(d + 8, m_lunMgr->lunSectorSize(lunId));

    ScsiResult r;
    r.responseData = toAllocLen(data, allocLen);
    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// True when [lba, lba + count) lies inside a LUN of `total` sectors.
// Written so that neither side can overflow: lba near 2^64 used to wrap
// `lba + count` and pass the check, reaching sectors before the LUN window.
static bool lbaRangeValid(uint64_t lba, uint64_t count, uint64_t total)
{
    return lba <= total && count <= total - lba;
}

// ─── READ (10) / READ (16) ───
ScsiResult ScsiHandler::handleRead10(const uint8_t *cdb, uint64_t lunId, uint32_t /*transferLen*/)
{
    return doRead(lunId, readBE32(cdb + 2), readBE16(cdb + 7));
}

ScsiResult ScsiHandler::handleRead16(const uint8_t *cdb, uint64_t lunId, uint32_t /*transferLen*/)
{
    return doRead(lunId, readBE64(cdb + 2), readBE32(cdb + 10));
}

ScsiResult ScsiHandler::doRead(uint64_t lunId, uint64_t lba, uint32_t blockCount)
{
    if (blockCount == 0) {
        ScsiResult r;
        r.status = ScsiStatus::GOOD;
        return r;
    }

    if (!lbaRangeValid(lba, blockCount, m_lunMgr->lunSizeSectors(lunId)))
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x21, 0x00); // LBA out of range

    const uint32_t ss = m_lunMgr->lunSectorSize(lunId);
    uint64_t bytes = (uint64_t)blockCount * ss;
    if (bytes > kMaxTransferBytes)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00); // Invalid field in CDB

    QByteArray buf((int)bytes, '\0');
    int64_t bytesRead = m_lunMgr->readLun(lunId, lba, blockCount, ss,
                                           reinterpret_cast<uint8_t*>(buf.data()));
    if (bytesRead == kLunNotReady)
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x01); // becoming ready: retry
    if (bytesRead < 0)
        return makeCheckCondition(SenseKey::MEDIUM_ERROR, 0x11, 0x00); // Unrecovered read error

    ScsiResult r;
    r.responseData = buf.left((int)bytesRead);
    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// ─── WRITE (10) / WRITE (16) ───
ScsiResult ScsiHandler::handleWrite10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    return doWrite(lunId, readBE32(cdb + 2), readBE16(cdb + 7), data, (cdb[1] & 0x08) != 0);
}

ScsiResult ScsiHandler::handleWrite16(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    return doWrite(lunId, readBE64(cdb + 2), readBE32(cdb + 10), data, (cdb[1] & 0x08) != 0);
}

ScsiResult ScsiHandler::doWrite(uint64_t lunId, uint64_t lba, uint32_t blockCount,
                                const QByteArray &data, bool fua)
{
    if (m_lunMgr->isLunReadOnly(lunId))
        return makeCheckCondition(SenseKey::DATA_PROTECT, 0x27, 0x00); // Write protected

    if (blockCount == 0) {
        ScsiResult r;
        r.status = ScsiStatus::GOOD;
        return r;
    }

    if (!lbaRangeValid(lba, blockCount, m_lunMgr->lunSizeSectors(lunId)))
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x21, 0x00);

    const uint32_t ss = m_lunMgr->lunSectorSize(lunId);
    uint64_t expectedBytes = (uint64_t)blockCount * ss;
    if (expectedBytes > kMaxTransferBytes)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);
    if ((uint64_t)data.size() < expectedBytes)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);

    int64_t written = m_lunMgr->writeLun(lunId, lba, blockCount, ss,
                                          reinterpret_cast<const uint8_t*>(data.constData()),
                                          fua);
    if (written == kLunNotReady)
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x01); // becoming ready: retry
    if (written < 0)
        return makeCheckCondition(SenseKey::MEDIUM_ERROR, 0x0C, 0x00); // Write error
    // FUA: GOOD may only be returned once the data is on stable storage
    // (NTFS uses FUA for its log). The backends have no per-write FUA, so
    // writeLun flushes the whole backend that took the write (also commits a
    // RAID 5 row cache).

    ScsiResult r;
    r.status = ScsiStatus::GOOD;
    return r;
}

bool ScsiHandler::buildModePages(uint8_t pageCode, uint8_t pc, QByteArray &out)
{
    // Nothing is changeable through MODE SELECT, so the "changeable" view is
    // each page with all parameter bytes zero (only code and length set).
    const bool changeable = (pc == 1);

    if (pageCode != 0x3F && pageCode != 0x08 && pageCode != 0x0A)
        return false;

    if (pageCode == 0x3F || pageCode == 0x08) {
        // Caching mode page
        QByteArray cachePage(20, '\0');
        uint8_t *cp = reinterpret_cast<uint8_t*>(cachePage.data());
        cp[0] = 0x08; // Page code
        cp[1] = 18;   // Page length
        if (!changeable)
            cp[2] = 0x04; // WCE=1 (write cache enabled) — flushed on SYNCHRONIZE_CACHE / FUA
        out.append(cachePage);
    }

    if (pageCode == 0x3F || pageCode == 0x0A) {
        // Control mode page
        QByteArray ctrlPage(12, '\0');
        uint8_t *cp = reinterpret_cast<uint8_t*>(ctrlPage.data());
        cp[0] = 0x0A; // Page code
        cp[1] = 10;   // Page length
        if (!changeable) {
            // TST=001: each session (I_T nexus) has its own task set, which is
            // where ORDERED / HEAD OF QUEUE are enforced (iSCSISession).
            cp[2] = 0x20;
            // QUEUE ALGORITHM MODIFIER=1: SIMPLE commands run in parallel and
            // may complete in any order.
            cp[3] = 0x10;
        }
        out.append(ctrlPage);
    }
    return true;
}

// ─── MODE SENSE (6) ───
ScsiResult ScsiHandler::handleModeSense6(const uint8_t *cdb, uint64_t lunId, uint32_t /*edtl*/)
{
    uint8_t pc = cdb[2] >> 6;
    uint8_t pageCode = cdb[2] & 0x3F;
    const uint32_t allocLen = cdb[4];

    if (pc == 3)   // saved values are not supported
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x39, 0x00);

    bool isReadOnly = m_lunMgr->isLunReadOnly(lunId);

    QByteArray data;
    // Mode Parameter Header (6) - 4 bytes
    data.resize(4);
    uint8_t *d = reinterpret_cast<uint8_t*>(data.data());
    d[0] = 0; // Mode data length (filled later)
    d[1] = 0; // Medium type
    d[2] = isReadOnly ? 0x80 : 0x00; // Device-specific: WP bit
    d[3] = 0; // Block descriptor length

    if (!buildModePages(pageCode, pc, data))
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00); // Invalid field in CDB

    // Update mode data length
    data[0] = data.size() - 1;

    ScsiResult r;
    r.responseData = toAllocLen(data, allocLen);
    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// ─── MODE SENSE (10) ───
ScsiResult ScsiHandler::handleModeSense10(const uint8_t *cdb, uint64_t lunId, uint32_t /*edtl*/)
{
    uint8_t pc = cdb[2] >> 6;
    uint8_t pageCode = cdb[2] & 0x3F;
    const uint32_t allocLen = readBE16(cdb + 7);

    if (pc == 3)   // saved values are not supported
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x39, 0x00);

    bool isReadOnly = m_lunMgr->isLunReadOnly(lunId);

    QByteArray data;
    // Mode Parameter Header (10) - 8 bytes
    data.resize(8);
    uint8_t *d = reinterpret_cast<uint8_t*>(data.data());
    memset(d, 0, 8);
    d[3] = isReadOnly ? 0x80 : 0x00; // Device-specific: WP bit
    // d[6..7] = block descriptor length = 0

    if (!buildModePages(pageCode, pc, data))
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);

    // Update mode data length (bytes 0-1)
    uint16_t modeLen = data.size() - 2;
    writeBE16(reinterpret_cast<uint8_t*>(data.data()), modeLen);

    ScsiResult r;
    r.responseData = toAllocLen(data, allocLen);
    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// ─── VERIFY (10) / VERIFY (16) ───
ScsiResult ScsiHandler::handleVerify10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    return doVerify(lunId, readBE32(cdb + 2), readBE16(cdb + 7), (cdb[1] >> 1) & 0x03, data);
}

ScsiResult ScsiHandler::handleVerify16(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    return doVerify(lunId, readBE64(cdb + 2), readBE32(cdb + 10), (cdb[1] >> 1) & 0x03, data);
}

ScsiResult ScsiHandler::doVerify(uint64_t lunId, uint64_t lba, uint32_t blockCount,
                                 uint8_t bytchk, const QByteArray &data)
{
    if (bytchk == 2)   // reserved (SBC-3)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);
    if (!lbaRangeValid(lba, blockCount, m_lunMgr->lunSizeSectors(lunId)))
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x21, 0x00);

    ScsiResult good; good.status = ScsiStatus::GOOD;
    if (bytchk == 0 || blockCount == 0)
        return good;   // medium verification only: nothing to compare

    // BYTCHK 01: the Data-Out buffer holds every block; 11: one block that
    // every block in the range must match. A miscompare must not be
    // reported as GOOD.
    const uint32_t ss = m_lunMgr->lunSectorSize(lunId);
    const uint64_t expected = (bytchk == 1) ? (uint64_t)blockCount * ss : ss;
    if (expected > kMaxTransferBytes)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);
    if ((uint64_t)data.size() < expected)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);

    const uint32_t chunkBlocks = qMax<uint32_t>(1, (4u << 20) / ss);
    QByteArray buf;
    uint64_t done = 0;
    while (done < blockCount) {
        const uint32_t n = (uint32_t)qMin<uint64_t>(chunkBlocks, blockCount - done);
        buf.resize((int)(n * ss));
        int64_t r = m_lunMgr->readLun(lunId, lba + done, n, ss, reinterpret_cast<uint8_t*>(buf.data()));
        if (r == kLunNotReady)
            return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x01);
        if (r < 0)
            return makeCheckCondition(SenseKey::MEDIUM_ERROR, 0x11, 0x00);
        for (uint32_t b = 0; b < n; ++b) {
            const char *disk = buf.constData() + (size_t)b * ss;
            const char *ref  = (bytchk == 1) ? data.constData() + (size_t)(done + b) * ss
                                             : data.constData();
            if (memcmp(disk, ref, ss) != 0)
                return makeCheckCondition(SenseKey::MISCOMPARE, 0x1D, 0x00); // MISCOMPARE DURING VERIFY
        }
        done += n;
    }
    return good;
}

// ─── WRITE SAME (10) / WRITE SAME (16) ───
ScsiResult ScsiHandler::handleWriteSame10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    return doWriteSame(lunId, readBE32(cdb + 2), readBE16(cdb + 7), data);
}

ScsiResult ScsiHandler::handleWriteSame16(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    return doWriteSame(lunId, readBE64(cdb + 2), readBE32(cdb + 10), data);
}

ScsiResult ScsiHandler::doWriteSame(uint64_t lunId, uint64_t lba, uint32_t blockCount,
                                    const QByteArray &data)
{
    if (m_lunMgr->isLunReadOnly(lunId))
        return makeCheckCondition(SenseKey::DATA_PROTECT, 0x27, 0x00);

    uint32_t ss           = m_lunMgr->lunSectorSize(lunId);
    uint64_t totalSectors = m_lunMgr->lunSizeSectors(lunId);

    // Check lba first: with blockCount == 0 ("to end of LUN") the count is
    // derived from it, and lba > total would underflow.
    if (lba > totalSectors)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x21, 0x00);
    uint64_t count64 = (blockCount == 0) ? (totalSectors - lba) : (uint64_t)blockCount;

    if (!lbaRangeValid(lba, count64, totalSectors))
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x21, 0x00);
    if ((uint32_t)data.size() < ss)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x24, 0x00);

    // Build a 1-MiB chunk filled with the repeated single-sector pattern so
    // we can write many sectors per writeLun() call instead of one-by-one.
    // Without this, chkdsk / format sends WRITE SAME with blockCount=0
    // (meaning "to end of device") and the server would hang for millions of
    // individual WriteFile calls.
    const uint32_t CHUNK_SECTORS = (1u << 20) / ss; // ~2048 for 512-byte sectors
    QByteArray chunk(CHUNK_SECTORS * ss, '\0');
    for (uint32_t i = 0; i < CHUNK_SECTORS; ++i)
        memcpy(chunk.data() + i * ss, data.constData(), ss);

    uint64_t remaining = count64;
    uint64_t curLba    = lba;
    while (remaining > 0) {
        uint32_t n = (uint32_t)qMin((uint64_t)CHUNK_SECTORS, remaining);
        int64_t w = m_lunMgr->writeLun(lunId, curLba, n, ss,
                                       reinterpret_cast<const uint8_t*>(chunk.constData()));
        if (w == kLunNotReady)
            return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x01);
        if (w < 0)
            return makeCheckCondition(SenseKey::MEDIUM_ERROR, 0x0C, 0x00);
        curLba    += n;
        remaining -= n;
    }

    ScsiResult r; r.status = ScsiStatus::GOOD; return r;
}

// ─── MODE SELECT (6) ───
ScsiResult ScsiHandler::handleModeSel6(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    Q_UNUSED(cdb) Q_UNUSED(lunId) Q_UNUSED(data)
    // Accept mode select silently — we don't change behavior based on it,
    // but returning GOOD prevents Windows from treating the disk as faulty.
    ScsiResult r;
    r.status = ScsiStatus::GOOD;
    return r;
}

// ─── MODE SELECT (10) ───
ScsiResult ScsiHandler::handleModeSel10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    Q_UNUSED(cdb) Q_UNUSED(lunId) Q_UNUSED(data)
    ScsiResult r;
    r.status = ScsiStatus::GOOD;
    return r;
}

// ─── REQUEST SENSE ───
ScsiResult ScsiHandler::handleRequestSense(const uint8_t *cdb, uint32_t /*edtl*/)
{
    const uint32_t allocLen = cdb[4];

    // Return "no sense" — no pending error condition
    QByteArray sense = iSCSIPDU::buildSenseData(SenseKey::NO_SENSE, 0x00, 0x00);

    ScsiResult r;
    r.responseData = toAllocLen(sense, allocLen);
    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}

// ─── START STOP UNIT ───
ScsiResult ScsiHandler::handleStartStopUnit(const uint8_t *cdb, uint64_t lunId)
{
    Q_UNUSED(cdb) Q_UNUSED(lunId)
    ScsiResult r;
    r.status = ScsiStatus::GOOD;
    return r;
}

// ─── RESERVATIONS ───
ScsiResult ScsiHandler::fromPr(const PersistentReservations::Result &pr)
{
    if (pr.status == ScsiStatus::CHECK_CONDITION)
        return makeCheckCondition(pr.senseKey, pr.asc, pr.ascq);
    ScsiResult r;
    r.status = pr.status;
    if (!pr.data.isEmpty()) {
        r.responseData = pr.data;
        r.hasData = true;
    }
    return r;
}

bool ScsiHandler::reservationAllows(uint8_t opcode, uint64_t lunId)
{
    using Access = PersistentReservations::Access;
    Access access;
    switch (opcode) {
    case ScsiOp::READ_CAPACITY_10:
    case ScsiOp::SERVICE_ACTION_16:
    case ScsiOp::PERSISTENT_RESERVE_IN:
        access = Access::Info;
        break;
    case ScsiOp::READ_10:
    case ScsiOp::READ_16:
    case ScsiOp::VERIFY_10:
    case ScsiOp::VERIFY_16:
    case ScsiOp::MODE_SENSE_6:
    case ScsiOp::MODE_SENSE_10:
    case ScsiOp::TEST_UNIT_READY:
        access = Access::Read;
        break;
    case ScsiOp::WRITE_10:
    case ScsiOp::WRITE_16:
    case ScsiOp::WRITE_SAME_10:
    case ScsiOp::WRITE_SAME_16:
    case ScsiOp::SYNCHRONIZE_CACHE_10:
    case ScsiOp::SYNCHRONIZE_CACHE_16:
    case ScsiOp::MODE_SELECT_6:
    case ScsiOp::MODE_SELECT_10:
    case ScsiOp::START_STOP_UNIT:
        access = Access::Write;
        break;
    default:
        return true;   // RESERVE/RELEASE and PR OUT check themselves
    }
    auto pr = m_lunMgr->reservations(lunId);
    return !pr || pr->allowed(m_nexus, access);
}

ScsiResult ScsiHandler::handleReserve(uint64_t lunId)
{
    auto pr = m_lunMgr->reservations(lunId);
    if (!pr) return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x25, 0x00);
    return fromPr(pr->reserve(m_nexus));
}

ScsiResult ScsiHandler::handleRelease(uint64_t lunId)
{
    auto pr = m_lunMgr->reservations(lunId);
    if (!pr) return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x25, 0x00);
    return fromPr(pr->release(m_nexus));
}

ScsiResult ScsiHandler::handlePrIn(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen)
{
    auto pr = m_lunMgr->reservations(lunId);
    if (!pr) return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x25, 0x00);
    Q_UNUSED(allocLen)   // EDTL: sendDataIn cuts to it and reports overflow
    return fromPr(pr->in(m_nexus, cdb[1] & 0x1F, readBE16(cdb + 7)));
}

ScsiResult ScsiHandler::handlePrOut(const uint8_t *cdb, uint64_t lunId, const QByteArray &data)
{
    auto pr = m_lunMgr->reservations(lunId);
    if (!pr) return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x25, 0x00);
    const uint32_t paramLen = readBE32(cdb + 5);
    if ((uint32_t)data.size() < paramLen)
        return makeCheckCondition(SenseKey::ILLEGAL_REQUEST, 0x1A, 0x00);
    return fromPr(pr->out(m_nexus, m_transportId, cdb[1] & 0x1F,
                          cdb[2] >> 4, cdb[2] & 0x0F, data.left((int)paramLen)));
}
// ─── SYNCHRONIZE CACHE ───
ScsiResult ScsiHandler::handleSynchronizeCache(uint64_t lunId)
{
    auto backend = m_lunMgr->backend(lunId);
    if (!backend)   // being reopened by hot-reload: retry, do not claim durability
        return makeCheckCondition(SenseKey::NOT_READY, 0x04, 0x01);
    if (backend->isOpen()) {
        if (!backend->flush())
            // Pending writes could not be committed (I/O error, or an alignment
            // failure on a sub-4K RAID 5 stripe). Report WRITE ERROR instead of
            // GOOD so the initiator does not treat the data as durable.
            return makeCheckCondition(SenseKey::MEDIUM_ERROR, 0x0C, 0x00);
    }

    ScsiResult r;
    r.status = ScsiStatus::GOOD;
    return r;
}

// ─── REPORT LUNS ───
ScsiResult ScsiHandler::handleReportLuns(const uint8_t *cdb, uint32_t /*edtl*/)
{
    const uint32_t allocLen = readBE32(cdb + 6);
    QList<uint64_t> ids = m_lunMgr->lunIds();

    // Header: 4 bytes LUN list length + 4 reserved
    // Then 8 bytes per LUN
    uint32_t listLen = ids.size() * 8;
    QByteArray data(8 + listLen, '\0');
    uint8_t *d = reinterpret_cast<uint8_t*>(data.data());

    writeBE32(d, listLen);

    for (int i = 0; i < ids.size(); ++i) {
        uint8_t *lunEntry = d + 8 + i * 8;
        // Single-level LUN: peripheral addressing below 256, flat space
        // (method 01) above. Must mirror iSCSIPDU::lunFromBhs.
        if (ids[i] < 256) {
            lunEntry[0] = 0x00;
            lunEntry[1] = ids[i] & 0xFF;
        } else {
            lunEntry[0] = 0x40 | ((ids[i] >> 8) & 0x3F);
            lunEntry[1] = ids[i] & 0xFF;
        }
    }

    ScsiResult r;
    r.responseData = toAllocLen(data, allocLen);
    r.status = ScsiStatus::GOOD;
    r.hasData = true;
    return r;
}
