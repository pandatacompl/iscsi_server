#include "iscsipdu.h"
#include <cstring>
#include <QtEndian>

iSCSIPDU::iSCSIPDU()
{
    memset(&bhs, 0, sizeof(bhs));
}

uint32_t iSCSIPDU::dataLength() const
{
    return (uint32_t(bhs.data_segment_length[0]) << 16) |
           (uint32_t(bhs.data_segment_length[1]) << 8) |
           bhs.data_segment_length[2];
}

void iSCSIPDU::setDataLength(uint32_t len)
{
    bhs.data_segment_length[0] = (len >> 16) & 0xFF;
    bhs.data_segment_length[1] = (len >> 8) & 0xFF;
    bhs.data_segment_length[2] = len & 0xFF;
}

uint64_t iSCSIPDU::lunFromBhs() const
{
    // SAM single-level LUN in bytes 0-1. The top two bits of byte 0 are the
    // address method (00 peripheral, 01 flat space for LUN >= 256); strip
    // them so the same LUN maps to the same ID either way. Must mirror the
    // encoding in ScsiHandler::handleReportLuns.
    return (uint64_t(bhs.lun[0] & 0x3F) << 8) | bhs.lun[1];
}

bool iSCSIPDU::needsMoreData(const QByteArray &buffer)
{
    if (buffer.size() < 48)
        return true;
    return buffer.size() < totalPduLength(buffer);
}

int iSCSIPDU::totalPduLength(const QByteArray &buffer)
{
    if (buffer.size() < 48)
        return 48;
    const uint8_t *p = reinterpret_cast<const uint8_t*>(buffer.constData());
    uint32_t ahsLen = p[4] * 4;
    uint32_t dataLen = (uint32_t(p[5]) << 16) | (uint32_t(p[6]) << 8) | p[7];
    return 48 + ahsLen + pad4(dataLen);
}

iSCSIPDU iSCSIPDU::parse(const QByteArray &buffer)
{
    iSCSIPDU pdu;
    if (buffer.size() < 48)
        return pdu;

    memcpy(&pdu.bhs, buffer.constData(), 48);

    uint32_t ahsLen = pdu.bhs.ahs_length * 4;
    uint32_t dataLen = pdu.dataLength();

    int offset = 48;
    if (ahsLen > 0 && buffer.size() >= (int)(offset + ahsLen)) {
        pdu.ahs = buffer.mid(offset, ahsLen);
        offset += ahsLen;
    }
    if (dataLen > 0 && buffer.size() >= (int)(offset + dataLen)) {
        pdu.dataSegment = buffer.mid(offset, dataLen);
    }

    return pdu;
}

QByteArray iSCSIPDU::serialize() const
{
    QByteArray result;
    uint32_t dataLen = dataLength();
    uint32_t ahsLen = bhs.ahs_length * 4;
    uint32_t totalLen = 48 + ahsLen + pad4(dataLen);
    result.resize(totalLen);
    result.fill(0);

    memcpy(result.data(), &bhs, 48);

    int offset = 48;
    if (!ahs.isEmpty()) {
        memcpy(result.data() + offset, ahs.constData(), qMin((int)ahsLen, ahs.size()));
        offset += ahsLen;
    }
    if (!dataSegment.isEmpty()) {
        memcpy(result.data() + offset, dataSegment.constData(),
               qMin((int)dataLen, dataSegment.size()));
    }

    return result;
}

// ─── Key-Value Parsing (Login/Text PDU data) ───
QMap<QString, QString> iSCSIPDU::parseKvData(const QByteArray &data)
{
    QMap<QString, QString> result;
    int start = 0;
    for (int i = 0; i < data.size(); ++i) {
        if (data[i] == '\0') {
            QString entry = QString::fromUtf8(data.mid(start, i - start));
            int eq = entry.indexOf('=');
            if (eq > 0) {
                result[entry.left(eq)] = entry.mid(eq + 1);
            }
            start = i + 1;
        }
    }
    return result;
}

QByteArray iSCSIPDU::serializeKvData(const QMap<QString, QString> &kvp)
{
    QByteArray result;
    for (auto it = kvp.cbegin(); it != kvp.cend(); ++it) {
        QByteArray entry = (it.key() + "=" + it.value()).toUtf8();
        result.append(entry);
        result.append('\0');
    }
    return result;
}

// ─── Factory: Login Response ───
// ─── Factory: Login Response ───
// RFC 3720 Section 10.13 - Login Response
// Byte layout:
//   0: Opcode (0x23)
//   1: Flags [T|C|rsvd(2)|CSG(2)|NSG(2)]
//   2: Version-max (0x00)
//   3: Version-min (0x00)
//   4: TotalAHSLength
//   5-7: DataSegmentLength
//   8-13: ISID (copy from request)
//   14-15: TSIH
//   16-19: Initiator Task Tag (copy from request)
//   20-23: Reserved (0)
//   24-27: StatSN
//   28-31: ExpCmdSN
//   32-35: MaxCmdSN
//   36: Status-Class
//   37: Status-Detail
//   38-47: Reserved
iSCSIPDU iSCSIPDU::buildLoginResponse(const iSCSIPDU &request, uint8_t csg, uint8_t nsg,
                                       bool transit, uint16_t tsih, uint32_t statSN)
{
    iSCSIPDU resp;
    // Zero out entire BHS
    memset(&resp.bhs, 0, sizeof(resp.bhs));

    // Byte 0: opcode
    resp.bhs.opcode = iSCSIOp::LOGIN_RESP;

    // Byte 1: Flags - T(7), C(6), rsvd(5:4), CSG(3:2), NSG(1:0)
    resp.bhs.flags = 0;
    if (transit) resp.bhs.flags |= 0x80;
    resp.bhs.flags |= (csg & 0x03) << 2;
    resp.bhs.flags |= (nsg & 0x03);

    // Bytes 2-3: Version-max, Version-min
    resp.bhs.rsvd1[0] = 0x00;
    resp.bhs.rsvd1[1] = 0x00;

    // Bytes 8-13: ISID (copy from request)
    memcpy(resp.bhs.lun, request.bhs.lun, 6);

    // Bytes 14-15: TSIH
    resp.bhs.lun[6] = (tsih >> 8) & 0xFF;
    resp.bhs.lun[7] = tsih & 0xFF;

    // Bytes 16-19: Initiator Task Tag (echo back)
    resp.bhs.init_task_tag = request.bhs.init_task_tag;

    // Bytes 20-23: Reserved = 0 (ttt field in struct)
    resp.bhs.ttt = 0;

    // Bytes 24-27: StatSN
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);

    // Bytes 28-31: ExpCmdSN
    // Login is an immediate command — CmdSN does NOT advance.
    // ExpCmdSN = the CmdSN we expect for the FIRST non-immediate command.
    // During login, this stays equal to initiator's CmdSN (not +1).
    uint32_t cmdSN = qFromBigEndian(request.bhs.cmd_sn);
    uint32_t expCmdSN = cmdSN;
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);

    // Bytes 32-35: MaxCmdSN = ExpCmdSN + window
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    // Bytes 36-37: Status-Class=0 (success), Status-Detail=0
    resp.bhs.opcode_specific[4] = 0x00;
    resp.bhs.opcode_specific[5] = 0x00;

    return resp;
}

// ─── Factory: Text Response ───
iSCSIPDU iSCSIPDU::buildTextResponse(const iSCSIPDU &request, uint32_t statSN, uint32_t expCmdSN)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::TEXT_RESP;
    resp.bhs.flags = 0x80; // Final bit
    resp.bhs.init_task_tag = request.bhs.init_task_tag;
    resp.bhs.ttt = 0xFFFFFFFF; // No continuation
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);

    // RFC 3720 §10.14.3: ExpCmdSN = next expected CmdSN from session state.
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    return resp;
}

// ─── Factory: SCSI Response ───
iSCSIPDU iSCSIPDU::buildScsiResponse(const iSCSIPDU &request, uint8_t scsiStatus,
                                      uint32_t statSN, const QByteArray &senseData,
                                      uint32_t expCmdSN, uint32_t residualUnderflow)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::SCSI_RESP;
    resp.bhs.flags = 0x80; // Final bit
    if (residualUnderflow > 0) {
        resp.bhs.flags |= 0x02;                                   // U bit
        writeBE32(resp.bhs.opcode_specific + 12, residualUnderflow); // Residual Count
    }

    // Response byte (byte 2): 0 = command completed at target
    resp.bhs.rsvd1[0] = 0x00;
    // Status byte (byte 3)
    resp.bhs.rsvd1[1] = scsiStatus;

    resp.bhs.init_task_tag = request.bhs.init_task_tag;

    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);

    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    if (!senseData.isEmpty()) {
        // Sense data is prepended with 2-byte length
        QByteArray senseWithLen;
        uint16_t sLen = senseData.size();
        senseWithLen.append((char)((sLen >> 8) & 0xFF));
        senseWithLen.append((char)(sLen & 0xFF));
        senseWithLen.append(senseData);
        resp.dataSegment = senseWithLen;
        resp.setDataLength(senseWithLen.size());
    }

    return resp;
}

// ─── Factory: Data-In ───
iSCSIPDU iSCSIPDU::buildDataIn(const iSCSIPDU &request, const QByteArray &data,
                                uint32_t statSN, uint32_t dataSN, uint32_t bufferOffset,
                                bool finalPdu, bool hasStatus, uint8_t scsiStatus,
                                uint32_t expCmdSN, uint32_t expectedTransferLen,
                                uint32_t residualOverflow)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::DATA_IN;

    uint8_t flags = 0;
    if (finalPdu) flags |= 0x80;      // F bit
    if (hasStatus) flags |= 0x01;      // S bit (status included)

    // Residual on the status-carrying PDU: overflow when the command produced
    // more than the initiator's buffer (the excess was not sent), underflow
    // when it produced less.
    uint32_t residualCount = 0;
    if (hasStatus && residualOverflow > 0) {
        residualCount = residualOverflow;
        flags |= 0x04;  // O bit
    } else if (hasStatus && expectedTransferLen > 0
               && (uint64_t)bufferOffset + (uint64_t)data.size() < expectedTransferLen) {
        residualCount = expectedTransferLen - (bufferOffset + data.size());
        flags |= 0x02;  // U bit
    }

    resp.bhs.flags = flags;

    if (hasStatus) {
        resp.bhs.rsvd1[1] = scsiStatus; // Status in byte 3
    }

    resp.bhs.init_task_tag = request.bhs.init_task_tag;
    resp.bhs.ttt = qToBigEndian((uint32_t)0xFFFFFFFF);

    // StatSN (only meaningful if S bit set)
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);

    // ExpCmdSN and MaxCmdSN from session state
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    // DataSN at offset 36 (opcode_specific[4..7])
    writeBE32(resp.bhs.opcode_specific + 4, dataSN);

    // Buffer Offset at offset 40 (opcode_specific[8..11])
    writeBE32(resp.bhs.opcode_specific + 8, bufferOffset);

    // Residual Count at offset 44 (opcode_specific[12..15])
    writeBE32(resp.bhs.opcode_specific + 12, residualCount);

    resp.dataSegment = data;
    resp.setDataLength(data.size());

    return resp;
}

// ─── Factory: R2T ───
iSCSIPDU iSCSIPDU::buildR2T(const iSCSIPDU &request, uint32_t statSN, uint32_t r2tSN,
                              uint32_t desiredOffset, uint32_t desiredLength, uint32_t ttt,
                              uint32_t expCmdSN)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::R2T;
    resp.bhs.flags = 0x80;

    memcpy(resp.bhs.lun, request.bhs.lun, 8);
    resp.bhs.init_task_tag = request.bhs.init_task_tag;
    resp.bhs.ttt = qToBigEndian(ttt);

    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);

    // ExpCmdSN and MaxCmdSN from current session state
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    // R2TSN at offset 36
    writeBE32(resp.bhs.opcode_specific + 4, r2tSN);

    // Buffer Offset at offset 40
    writeBE32(resp.bhs.opcode_specific + 8, desiredOffset);

    // Desired Data Transfer Length at offset 44
    writeBE32(resp.bhs.opcode_specific + 12, desiredLength);

    return resp;
}

// ─── Factory: Task Management Response ───
iSCSIPDU iSCSIPDU::buildTaskMgmtResponse(const iSCSIPDU &request, uint8_t response,
                                           uint32_t statSN, uint32_t expCmdSN)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::TASK_MGMT_RESP;
    resp.bhs.flags = 0x80; // Final bit
    resp.bhs.rsvd1[0] = response; // Response code at byte 2
    resp.bhs.init_task_tag = request.bhs.init_task_tag;

    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    return resp;
}

// ─── Factory: NOP-In ───
iSCSIPDU iSCSIPDU::buildNopIn(uint32_t initTaskTag, uint32_t ttt,
                                uint32_t statSN, uint32_t expCmdSN)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::NOP_IN;
    resp.bhs.flags = 0x80;
    resp.bhs.init_task_tag = initTaskTag;
    resp.bhs.ttt = qToBigEndian(ttt);
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);
    return resp;
}

// ─── Factory: Logout Response ───
iSCSIPDU iSCSIPDU::buildLogoutResponse(const iSCSIPDU &request, uint32_t statSN,
                                        uint32_t expCmdSN)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::LOGOUT_RESP;
    resp.bhs.flags = 0x80;
    resp.bhs.rsvd1[0] = 0x00; // Response: connection closed successfully
    resp.bhs.init_task_tag = request.bhs.init_task_tag;

    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);

    // From session state: Logout is often immediate, so its own CmdSN + 1
    // would overstate ExpCmdSN.
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    // Time2Wait = 0
    writeBE16(resp.bhs.opcode_specific + 4, 0);
    // Time2Retain = 0
    writeBE16(resp.bhs.opcode_specific + 6, 0);

    return resp;
}

// ─── Factory: Reject ───
iSCSIPDU iSCSIPDU::buildReject(const iSCSIPDU &request, uint8_t reason, uint32_t statSN,
                                uint32_t expCmdSN)
{
    iSCSIPDU resp;
    resp.bhs.opcode = iSCSIOp::REJECT;
    resp.bhs.flags = 0x80;
    resp.bhs.rsvd1[0] = reason;
    resp.bhs.init_task_tag = 0xFFFFFFFF;

    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.cmd_sn), statSN);
    // RFC 3720 §10.17: ExpCmdSN and MaxCmdSN like every other response; a
    // zero MaxCmdSN would close the initiator's command window.
    writeBE32(reinterpret_cast<uint8_t*>(&resp.bhs.exp_stat_sn), expCmdSN);
    writeBE32(resp.bhs.opcode_specific, expCmdSN + 32);

    // Include first 48 bytes of rejected PDU as data
    QByteArray bhsData(reinterpret_cast<const char*>(&request.bhs), 48);
    resp.dataSegment = bhsData;
    resp.setDataLength(48);

    return resp;
}

// ─── Sense Data Builder ───
QByteArray iSCSIPDU::buildSenseData(uint8_t senseKey, uint8_t asc, uint8_t ascq)
{
    // Fixed format sense data (18 bytes)
    QByteArray sense(18, '\0');
    uint8_t *s = reinterpret_cast<uint8_t*>(sense.data());
    s[0] = 0x70;              // Response code: current errors, fixed format
    s[2] = senseKey & 0x0F;   // Sense key
    s[7] = 10;                // Additional sense length
    s[12] = asc;              // ASC
    s[13] = ascq;             // ASCQ
    return sense;
}
