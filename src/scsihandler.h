#ifndef SCSIHANDLER_H
#define SCSIHANDLER_H

#include "iscsipdu.h"
#include "lunmanager.h"
#include <QByteArray>
#include <QList>
#include <QHash>
#include <QMutex>
#include <functional>

// Upper bound on a single command's data transfer. Buffers of this size are
// allocated per command, so it must stay well below QByteArray's 2 GB limit
// and keep a misbehaving initiator from exhausting memory.
constexpr uint32_t kMaxTransferBytes = 64u * 1024 * 1024;

// Result of SCSI command processing
struct ScsiResult {
    uint8_t status = ScsiStatus::GOOD;
    QByteArray responseData;  // Data to send back (e.g., INQUIRY, READ CAPACITY, READ data)
    QByteArray senseData;     // Sense data if CHECK CONDITION
    bool hasData = false;     // True if responseData should be sent as Data-In
    uint32_t residualCount = 0;
};

class ScsiHandler {
public:
    explicit ScsiHandler(QSharedPointer<LunManager> lunMgr);
    ~ScsiHandler();

    // Process a SCSI CDB from an iSCSI SCSI Command PDU
    // cdb: the Command Descriptor Block (from the PDU)
    // lunId: target LUN
    // expectedDataTransferLength: from the iSCSI PDU
    // writeData: data from Data-Out PDUs (for WRITE commands)
    ScsiResult handleCommand(const uint8_t *cdb, int cdbLen, uint64_t lunId,
                             uint32_t expectedTransferLen,
                             const QByteArray &writeData = QByteArray());

    // Vendor/product strings
    void setVendorId(const QString &v) { m_vendorId = v; }
    void setProductId(const QString &p) { m_productId = p; }

    // Target IQN: makes the VPD 0x83 device identifiers unique per target.
    void setTargetIqn(const QString &iqn) { m_targetIqn = iqn; }

    // iSCSI initiator port name "<InitiatorName>,i,0x<ISID>": identifies this
    // session (I_T nexus) for reservations.
    void setInitiatorPort(const QString &name);

    // This session issued the LUN reset that produced `epoch`: it gets no
    // UNIT ATTENTION for it (the other nexuses do).
    void acknowledgeReset(uint64_t lunId, uint64_t epoch);

private:
    QString m_targetIqn;
    QString m_nexus;            // initiator port name
    QByteArray m_transportId;   // its iSCSI TransportID

    // UNIT ATTENTION bookkeeping (per session, since one handler serves one
    // session). Commands of a session run concurrently in the pool, so the
    // "seen" state is guarded by its own mutex.
    QMutex m_uaMutex;
    uint64_t m_seenLunSetGen = 0;
    QHash<uint64_t, uint64_t> m_seenLunGen;   // lunId -> generation already reported
    QHash<uint64_t, uint64_t> m_seenResetEpoch;   // lunId -> reset epoch already reported

    // Returns true and fills `out` when a pending UNIT ATTENTION must be
    // reported for this LUN instead of executing the command.
    bool takeUnitAttention(uint64_t lunId, ScsiResult &out);

    // 8-byte stable hash of target IQN + LUN, used for VPD identifiers.
    uint64_t deviceIdHash(uint64_t lunId) const;
    // Shared so the manager outlives a hot-reload that drops its target
    // while commands are still running on worker threads.
    QSharedPointer<LunManager> m_lunMgr;
    QString m_vendorId = "PANDATA";
    QString m_productId = "VirtualDisk";

    ScsiResult handleInquiry(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen);
    ScsiResult handleTestUnitReady(uint64_t lunId);
    ScsiResult handleReadCapacity10(uint64_t lunId);
    ScsiResult handleReadCapacity16(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen);
    ScsiResult handleRead10(const uint8_t *cdb, uint64_t lunId, uint32_t transferLen);
    ScsiResult handleRead16(const uint8_t *cdb, uint64_t lunId, uint32_t transferLen);
    ScsiResult handleWrite10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleWrite16(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleModeSense6(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen);
    ScsiResult handleModeSense10(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen);
    ScsiResult handleReportLuns(const uint8_t *cdb, uint32_t allocLen);
    ScsiResult handleSynchronizeCache(uint64_t lunId);
    ScsiResult handleVerify10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleVerify16(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleWriteSame10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleWriteSame16(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleModeSel6(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleModeSel10(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult handleRequestSense(const uint8_t *cdb, uint32_t allocLen);
    ScsiResult handleStartStopUnit(const uint8_t *cdb, uint64_t lunId);
    ScsiResult handleReserve(uint64_t lunId);
    ScsiResult handleRelease(uint64_t lunId);
    ScsiResult handlePrIn(const uint8_t *cdb, uint64_t lunId, uint32_t allocLen);
    ScsiResult handlePrOut(const uint8_t *cdb, uint64_t lunId, const QByteArray &data);
    ScsiResult fromPr(const PersistentReservations::Result &r);
    // RESERVATION CONFLICT check for an opcode; true if the command may run.
    bool reservationAllows(uint8_t opcode, uint64_t lunId);

    // Shared bodies of the 10- and 16-byte CDB variants.
    ScsiResult doRead(uint64_t lunId, uint64_t lba, uint32_t blockCount);
    // fua: Force Unit Access — data must be on stable storage before GOOD.
    ScsiResult doWrite(uint64_t lunId, uint64_t lba, uint32_t blockCount,
                       const QByteArray &data, bool fua);
    // bytchk: BYTCHK field; 1 or 3 compare the Data-Out buffer with the medium.
    ScsiResult doVerify(uint64_t lunId, uint64_t lba, uint32_t blockCount,
                        uint8_t bytchk, const QByteArray &data);
    ScsiResult doWriteSame(uint64_t lunId, uint64_t lba, uint32_t blockCount, const QByteArray &data);

    // Mode pages for MODE SENSE. pc: 0 current, 1 changeable, 2 default.
    // Returns false for an unsupported page code.
    static bool buildModePages(uint8_t pageCode, uint8_t pc, QByteArray &out);

    ScsiResult makeCheckCondition(uint8_t senseKey, uint8_t asc, uint8_t ascq);
};

#endif // SCSIHANDLER_H
