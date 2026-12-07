#ifndef ISCSIPDU_H
#define ISCSIPDU_H

#include <QByteArray>
#include <QString>
#include <QMap>
#include <cstdint>

// ─── iSCSI Opcodes ───
namespace iSCSIOp {
    // Initiator opcodes
    constexpr uint8_t NOP_OUT          = 0x00;
    constexpr uint8_t SCSI_CMD         = 0x01;
    constexpr uint8_t TASK_MGMT_REQ    = 0x02;
    constexpr uint8_t LOGIN_REQ        = 0x03;
    constexpr uint8_t TEXT_REQ         = 0x04;
    constexpr uint8_t DATA_OUT         = 0x05;
    constexpr uint8_t LOGOUT_REQ       = 0x06;

    // Target opcodes
    constexpr uint8_t NOP_IN           = 0x20;
    constexpr uint8_t SCSI_RESP        = 0x21;
    constexpr uint8_t TASK_MGMT_RESP   = 0x22;
    constexpr uint8_t LOGIN_RESP       = 0x23;
    constexpr uint8_t TEXT_RESP        = 0x24;
    constexpr uint8_t DATA_IN          = 0x25;
    constexpr uint8_t LOGOUT_RESP      = 0x26;
    constexpr uint8_t R2T              = 0x31;
    constexpr uint8_t REJECT           = 0x3F;
}

// ─── iSCSI Login Stages ───
namespace LoginStage {
    constexpr uint8_t SECURITY_NEGOTIATION   = 0;
    constexpr uint8_t LOGIN_OPERATIONAL      = 1;
    constexpr uint8_t FULL_FEATURE_PHASE     = 3;
}

// ─── SCSI Status ───
namespace ScsiStatus {
    constexpr uint8_t GOOD              = 0x00;
    constexpr uint8_t CHECK_CONDITION   = 0x02;
    constexpr uint8_t BUSY              = 0x08;
    constexpr uint8_t RESERVATION_CONFLICT = 0x18;
}

// ─── Sense Keys ───
namespace SenseKey {
    constexpr uint8_t NO_SENSE          = 0x00;
    constexpr uint8_t NOT_READY         = 0x02;
    constexpr uint8_t MEDIUM_ERROR      = 0x03;
    constexpr uint8_t ILLEGAL_REQUEST   = 0x05;
    constexpr uint8_t UNIT_ATTENTION    = 0x06;
    constexpr uint8_t DATA_PROTECT      = 0x07;
    constexpr uint8_t ABORTED_COMMAND   = 0x0B;
    constexpr uint8_t MISCOMPARE        = 0x0E;
}

// ─── SCSI Opcodes ───
namespace ScsiOp {
    constexpr uint8_t TEST_UNIT_READY   = 0x00;
    constexpr uint8_t INQUIRY           = 0x12;
    constexpr uint8_t MODE_SENSE_6      = 0x1A;
    constexpr uint8_t READ_CAPACITY_10  = 0x25;
    constexpr uint8_t READ_10           = 0x28;
    constexpr uint8_t WRITE_10          = 0x2A;
    constexpr uint8_t MODE_SENSE_10     = 0x5A;
    constexpr uint8_t READ_16           = 0x88;
    constexpr uint8_t WRITE_16          = 0x8A;
    constexpr uint8_t SYNCHRONIZE_CACHE_10 = 0x35;
    constexpr uint8_t VERIFY_10            = 0x2F;
    constexpr uint8_t WRITE_SAME_10        = 0x41;
    constexpr uint8_t SERVICE_ACTION_16    = 0x9E;
    constexpr uint8_t SYNCHRONIZE_CACHE_16 = 0x91;
    constexpr uint8_t VERIFY_16            = 0x8F;
    constexpr uint8_t WRITE_SAME_16        = 0x93;
    constexpr uint8_t REQUEST_SENSE         = 0x03;
    constexpr uint8_t MODE_SELECT_6        = 0x15;
    constexpr uint8_t RESERVE_6            = 0x16;
    constexpr uint8_t RELEASE_6            = 0x17;
    constexpr uint8_t RESERVE_10           = 0x56;
    constexpr uint8_t RELEASE_10           = 0x57;
    constexpr uint8_t START_STOP_UNIT      = 0x1B;
    constexpr uint8_t MODE_SELECT_10       = 0x55;
    constexpr uint8_t PERSISTENT_RESERVE_IN  = 0x5E;
    constexpr uint8_t PERSISTENT_RESERVE_OUT = 0x5F;
    constexpr uint8_t REPORT_LUNS          = 0xA0;

    // Service actions for SERVICE_ACTION_16
    constexpr uint8_t READ_CAPACITY_16  = 0x10;
}

// ─── Basic Header Segment (BHS) - 48 bytes ───
#pragma pack(push, 1)
struct iSCSI_BHS {
    uint8_t  opcode;          // byte 0: opcode + immediate bit
    uint8_t  flags;           // byte 1: opcode-specific flags
    uint8_t  rsvd1[2];       // bytes 2-3: reserved / opcode-specific
    uint8_t  ahs_length;     // byte 4: total AHS length (x4)
    uint8_t  data_segment_length[3]; // bytes 5-7: data segment length
    uint8_t  lun[8];         // bytes 8-15: LUN
    uint32_t init_task_tag;  // bytes 16-19: Initiator Task Tag
    uint32_t ttt;            // bytes 20-23: Target Transfer Tag (or opcode-specific)
    uint32_t cmd_sn;         // bytes 24-27: CmdSN (or opcode-specific)
    uint32_t exp_stat_sn;    // bytes 28-31: ExpStatSN (or opcode-specific)
    uint8_t  opcode_specific[16]; // bytes 32-47
};
#pragma pack(pop)

static_assert(sizeof(iSCSI_BHS) == 48, "BHS must be 48 bytes");

// ─── Parsed PDU ───
class iSCSIPDU {
public:
    iSCSI_BHS bhs;
    QByteArray ahs;
    QByteArray dataSegment;

    iSCSIPDU();

    // Parsing
    static bool needsMoreData(const QByteArray &buffer);
    static int totalPduLength(const QByteArray &buffer);
    static iSCSIPDU parse(const QByteArray &buffer);

    // Building
    QByteArray serialize() const;

    // Helpers
    uint8_t opcode() const { return bhs.opcode & 0x3F; }
    bool isImmediate() const { return (bhs.opcode & 0x40) != 0; }
    uint32_t dataLength() const;
    void setDataLength(uint32_t len);
    uint64_t lunFromBhs() const;

    // Key-value parsing for Login/Text
    static QMap<QString, QString> parseKvData(const QByteArray &data);
    static QByteArray serializeKvData(const QMap<QString, QString> &kvp);

    // Factory methods for common responses
    static iSCSIPDU buildLoginResponse(const iSCSIPDU &request, uint8_t csg, uint8_t nsg,
                                        bool transit, uint16_t tsih, uint32_t statSN);
    static iSCSIPDU buildTextResponse(const iSCSIPDU &request, uint32_t statSN, uint32_t expCmdSN);
    // residualUnderflow: bytes of the expected transfer that were not
    // transferred (sets the U bit); 0 = no residual.
    static iSCSIPDU buildScsiResponse(const iSCSIPDU &request, uint8_t scsiStatus,
                                       uint32_t statSN, const QByteArray &senseData,
                                       uint32_t expCmdSN, uint32_t residualUnderflow = 0);
    // residualOverflow: bytes the command produced beyond expectedTransferLen
    // that were not sent (sets the O bit on the status-carrying PDU).
    static iSCSIPDU buildDataIn(const iSCSIPDU &request, const QByteArray &data,
                                 uint32_t statSN, uint32_t dataSN, uint32_t bufferOffset,
                                 bool finalPdu, bool hasStatus, uint8_t scsiStatus,
                                 uint32_t expCmdSN, uint32_t expectedTransferLen = 0,
                                 uint32_t residualOverflow = 0);
    static iSCSIPDU buildR2T(const iSCSIPDU &request, uint32_t statSN, uint32_t r2tSN,
                              uint32_t desiredOffset, uint32_t desiredLength, uint32_t ttt,
                              uint32_t expCmdSN = 0);
    static iSCSIPDU buildTaskMgmtResponse(const iSCSIPDU &request, uint8_t response,
                                           uint32_t statSN, uint32_t expCmdSN);
    static iSCSIPDU buildNopIn(uint32_t initTaskTag, uint32_t ttt, uint32_t statSN,
                                uint32_t expCmdSN);
    static iSCSIPDU buildLogoutResponse(const iSCSIPDU &request, uint32_t statSN,
                                         uint32_t expCmdSN);
    static iSCSIPDU buildReject(const iSCSIPDU &request, uint8_t reason, uint32_t statSN,
                                uint32_t expCmdSN);

    // Sense data builder
    static QByteArray buildSenseData(uint8_t senseKey, uint8_t asc, uint8_t ascq);

private:
    static uint32_t pad4(uint32_t len) { return (len + 3) & ~3u; }
};

// Network byte order helpers
inline uint16_t readBE16(const uint8_t *p) {
    return (uint16_t(p[0]) << 8) | p[1];
}
inline uint32_t readBE32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | p[3];
}
inline uint64_t readBE64(const uint8_t *p) {
    return (uint64_t(readBE32(p)) << 32) | readBE32(p + 4);
}
inline void writeBE16(uint8_t *p, uint16_t v) {
    p[0] = (v >> 8) & 0xFF; p[1] = v & 0xFF;
}
inline void writeBE32(uint8_t *p, uint32_t v) {
    p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF; p[3] = v & 0xFF;
}
inline void writeBE64(uint8_t *p, uint64_t v) {
    writeBE32(p, (uint32_t)(v >> 32));
    writeBE32(p + 4, (uint32_t)(v & 0xFFFFFFFF));
}

#endif // ISCSIPDU_H
