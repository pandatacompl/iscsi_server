#include "persistentreservation.h"

#include <QMutexLocker>

namespace {

constexpr uint8_t kGood = 0x00;
constexpr uint8_t kCheckCondition = 0x02;
constexpr uint8_t kReservationConflict = 0x18;
constexpr uint8_t kIllegalRequest = 0x05;

// PERSISTENT RESERVE OUT service actions.
enum : uint8_t {
    SaRegister = 0x00, SaReserve = 0x01, SaRelease = 0x02, SaClear = 0x03,
    SaPreempt = 0x04, SaPreemptAbort = 0x05, SaRegisterIgnore = 0x06, SaRegisterMove = 0x07,
};
// PERSISTENT RESERVE IN service actions.
enum : uint8_t { SaReadKeys = 0x00, SaReadReservation = 0x01, SaReportCaps = 0x02, SaReadFull = 0x03 };

// UNIT ATTENTION codes (ASC 2Ah).
constexpr uint8_t kAscPr = 0x2A;
constexpr uint8_t kAscqReservationsPreempted = 0x03;
constexpr uint8_t kAscqReservationsReleased = 0x04;
constexpr uint8_t kAscqRegistrationsPreempted = 0x05;

PersistentReservations::Result good() { return {}; }

PersistentReservations::Result conflict()
{
    PersistentReservations::Result r;
    r.status = kReservationConflict;
    return r;
}

PersistentReservations::Result illegal(uint8_t asc, uint8_t ascq)
{
    PersistentReservations::Result r;
    r.status = kCheckCondition;
    r.senseKey = kIllegalRequest;
    r.asc = asc;
    r.ascq = ascq;
    return r;
}

void put32(QByteArray &b, int off, uint32_t v)
{
    for (int i = 0; i < 4; ++i) b[off + i] = (char)(v >> (24 - 8 * i));
}
void put64(QByteArray &b, int off, uint64_t v)
{
    for (int i = 0; i < 8; ++i) b[off + i] = (char)(v >> (56 - 8 * i));
}
uint64_t get64(const QByteArray &b, int off)
{
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | (uint8_t)b[off + i];
    return v;
}

} // namespace

QByteArray PersistentReservations::makeTransportId(const QString &initiatorPortName)
{
    // SPC-4 §7.6.4.6: format code 01b (name with ISID), protocol 5 (iSCSI).
    QByteArray name = initiatorPortName.toUtf8();
    name.append('\0');
    while (name.size() % 4) name.append('\0');
    if (name.size() < 20) name.append(QByteArray(20 - name.size(), '\0'));
    QByteArray id(4, '\0');
    id[0] = (char)0x45;
    id[2] = (char)(name.size() >> 8);
    id[3] = (char)(name.size() & 0xFF);
    return id + name;
}

bool PersistentReservations::isHolderLocked(const QString &nexus) const
{
    if (!m_res.active) return false;
    if (isAllRegistrants(m_res.type)) return m_regs.contains(nexus);
    return m_res.holder == nexus;
}

void PersistentReservations::queueUaLocked(const QString &nexus, uint8_t asc, uint8_t ascq)
{
    auto &q = m_pendingUa[nexus];
    if (!q.contains(qMakePair(asc, ascq)))
        q.append(qMakePair(asc, ascq));
}

void PersistentReservations::unregisterLocked(const QString &nexus)
{
    m_regs.remove(nexus);
    m_regOrder.removeAll(nexus);
    if (!m_res.active) return;
    if (isAllRegistrants(m_res.type)) {
        // The reservation lasts while any registrant remains (SPC-4 §5.13.10.2).
        if (m_regs.isEmpty()) m_res = Reservation();
    } else if (m_res.holder == nexus) {
        const uint8_t type = m_res.type;
        m_res = Reservation();
        // Releasing a registrants-only reservation tells the other registrants.
        if (isRegistrantsOnly(type))
            for (const QString &n : m_regOrder)
                queueUaLocked(n, kAscPr, kAscqReservationsReleased);
    }
}

bool PersistentReservations::allowed(const QString &nexus, Access access) const
{
    QMutexLocker lock(&m_mutex);

    // SPC-2 reservation: the holder only (INQUIRY, REPORT LUNS, REQUEST SENSE
    // and RELEASE never get here).
    if (!m_legacyHolder.isEmpty() && m_legacyHolder != nexus)
        return false;

    if (!m_res.active || access == Access::Info) return true;
    if (isHolderLocked(nexus)) return true;
    // Registrants of a registrants-only reservation have the holder's access.
    if (isRegistrantsOnly(m_res.type) && m_regs.contains(nexus)) return true;

    const bool exclusiveAccess = (m_res.type == 3 || m_res.type == 6 || m_res.type == 8);
    if (access == Access::Read) return !exclusiveAccess;
    return false;   // Write
}

PersistentReservations::Result PersistentReservations::in(const QString &nexus,
                                                          uint8_t serviceAction,
                                                          uint32_t allocLen) const
{
    QMutexLocker lock(&m_mutex);
    Result r;

    switch (serviceAction) {
    case SaReadKeys: {
        QByteArray d(8, '\0');
        put32(d, 0, m_generation);
        for (const QString &n : m_regOrder) {
            QByteArray k(8, '\0');
            put64(k, 0, m_regs.value(n).key);
            d.append(k);
        }
        put32(d, 4, (uint32_t)(d.size() - 8));
        r.data = d;
        break;
    }
    case SaReadReservation: {
        QByteArray d(8, '\0');
        put32(d, 0, m_generation);
        if (m_res.active) {
            QByteArray desc(16, '\0');
            // All-registrants reservations report key 0 (SPC-4 §6.15.3.3).
            uint64_t key = isAllRegistrants(m_res.type) ? 0 : m_regs.value(m_res.holder).key;
            put64(desc, 0, key);
            desc[13] = (char)(m_res.type & 0x0F);   // scope 0 = logical unit
            d.append(desc);
        }
        put32(d, 4, (uint32_t)(d.size() - 8));
        r.data = d;
        break;
    }
    case SaReportCaps: {
        QByteArray d(8, '\0');
        d[1] = 8;
        d[2] = 0x04;              // ATP_C: ALL_TG_PT accepted (there is one target port)
        d[3] = (char)0x80;        // TMV: the type mask below is valid
        d[4] = (char)(0x80 | 0x40 | 0x20 | 0x08 | 0x02);  // WR_EX_AR EX_AC_RO WR_EX_RO EX_AC WR_EX
        d[5] = 0x01;              // EX_AC_AR
        r.data = d;
        break;
    }
    case SaReadFull: {
        QByteArray d(8, '\0');
        put32(d, 0, m_generation);
        for (const QString &n : m_regOrder) {
            const Registration &reg = m_regs[n];
            QByteArray desc(24, '\0');
            put64(desc, 0, reg.key);
            const bool holder = isHolderLocked(n);
            desc[12] = (char)(holder ? 0x01 : 0x00);
            if (holder) desc[13] = (char)(m_res.type & 0x0F);
            desc[19] = 1;          // relative target port identifier
            put32(desc, 20, (uint32_t)reg.transportId.size());
            d.append(desc).append(reg.transportId);
        }
        put32(d, 4, (uint32_t)(d.size() - 8));
        r.data = d;
        break;
    }
    default:
        return illegal(0x24, 0x00);
    }
    Q_UNUSED(nexus)
    if (r.data.size() > (int)allocLen) r.data.truncate((int)allocLen);
    return r;
}

PersistentReservations::Result PersistentReservations::out(const QString &nexus,
                                                           const QByteArray &transportId,
                                                           uint8_t serviceAction, uint8_t scope,
                                                           uint8_t type, const QByteArray &params)
{
    QMutexLocker lock(&m_mutex);

    if (!m_legacyHolder.isEmpty() && m_legacyHolder != nexus)
        return conflict();
    if (serviceAction == SaRegisterMove)
        return illegal(0x24, 0x00);                  // not supported
    if (serviceAction > SaRegisterMove)
        return illegal(0x24, 0x00);
    if (params.size() != 24)
        return illegal(0x1A, 0x00);                  // PARAMETER LIST LENGTH ERROR

    const uint64_t resKey = get64(params, 0);
    const uint64_t saKey = get64(params, 8);
    const uint8_t flags = (uint8_t)params[20];
    const bool specIPt = flags & 0x08;
    const bool aptpl = flags & 0x01;

    auto regIt = m_regs.find(nexus);
    const bool registered = regIt != m_regs.end();

    switch (serviceAction) {
    case SaRegister:
    case SaRegisterIgnore: {
        if (specIPt || aptpl)
            return illegal(0x26, 0x00);              // INVALID FIELD IN PARAMETER LIST
        if (!registered) {
            if (serviceAction == SaRegister && resKey != 0) return conflict();
            if (saKey == 0) return good();
            Registration reg;
            reg.key = saKey;
            reg.transportId = transportId;
            m_regs.insert(nexus, reg);
            m_regOrder.append(nexus);
            ++m_generation;
            return good();
        }
        if (serviceAction == SaRegister && resKey != regIt->key) return conflict();
        if (saKey == 0)
            unregisterLocked(nexus);
        else
            regIt->key = saKey;
        ++m_generation;
        return good();
    }

    case SaReserve: {
        if (!registered || resKey != regIt->key) return conflict();
        if (scope != 0 || !validType(type)) return illegal(0x24, 0x00);
        if (!m_res.active) {
            m_res.active = true;
            m_res.holder = nexus;
            m_res.type = type;
            return good();
        }
        if (isHolderLocked(nexus) && m_res.type == type) return good();
        return conflict();
    }

    case SaRelease: {
        if (!registered || resKey != regIt->key) return conflict();
        if (!m_res.active || !isHolderLocked(nexus)) return good();
        if (scope != 0 || type != m_res.type)
            return illegal(0x26, 0x04);              // INVALID RELEASE OF PERSISTENT RESERVATION
        const uint8_t oldType = m_res.type;
        m_res = Reservation();
        if (isRegistrantsOnly(oldType) || isAllRegistrants(oldType))
            for (const QString &n : m_regOrder)
                if (n != nexus) queueUaLocked(n, kAscPr, kAscqReservationsReleased);
        return good();
    }

    case SaClear: {
        if (!registered || resKey != regIt->key) return conflict();
        for (const QString &n : m_regOrder)
            if (n != nexus) queueUaLocked(n, kAscPr, kAscqReservationsPreempted);
        m_regs.clear();
        m_regOrder.clear();
        m_res = Reservation();
        ++m_generation;
        return good();
    }

    case SaPreempt:
    case SaPreemptAbort: {
        if (!registered || resKey != regIt->key) return conflict();

        // Removes every other registration holding `key`; true if any did.
        auto removeKey = [&](uint64_t key) {
            bool any = false;
            const QList<QString> order = m_regOrder;
            for (const QString &n : order) {
                if (n != nexus && m_regs.value(n).key == key) {
                    m_regs.remove(n);
                    m_regOrder.removeAll(n);
                    queueUaLocked(n, kAscPr, kAscqRegistrationsPreempted);
                    any = true;
                }
            }
            return any;
        };

        if (m_res.active && isAllRegistrants(m_res.type)) {
            if (saKey == 0) {
                // Preempt the whole all-registrants reservation.
                if (scope != 0 || !validType(type)) return illegal(0x24, 0x00);
                const QList<QString> order = m_regOrder;
                for (const QString &n : order) {
                    if (n == nexus) continue;
                    m_regs.remove(n);
                    m_regOrder.removeAll(n);
                    queueUaLocked(n, kAscPr, kAscqRegistrationsPreempted);
                }
                m_res.active = true;
                m_res.holder = nexus;
                m_res.type = type;
            } else if (!removeKey(saKey)) {
                return conflict();
            }
        } else if (m_res.active && m_regs.value(m_res.holder).key == saKey) {
            // Preempt the holder: its registrations go, the reservation moves.
            if (scope != 0 || !validType(type)) return illegal(0x24, 0x00);
            const QString oldHolder = m_res.holder;
            removeKey(saKey);
            m_res.active = true;
            m_res.holder = nexus;
            m_res.type = type;
            if (oldHolder == nexus) {
                // Changing the type of one's own reservation: the others are told.
                for (const QString &n : m_regOrder)
                    if (n != nexus) queueUaLocked(n, kAscPr, kAscqReservationsReleased);
            }
        } else {
            // No reservation, or the key is not the holder's: only registrations.
            if (saKey == 0) return illegal(0x26, 0x00);
            if (!removeKey(saKey)) return conflict();
        }
        ++m_generation;
        // PREEMPT AND ABORT also aborts the preempted nexuses' tasks; running
        // commands here always complete, so their responses are the only
        // difference and are left to the initiator's own timeouts.
        return good();
    }
    }
    return illegal(0x24, 0x00);
}

PersistentReservations::Result PersistentReservations::reserve(const QString &nexus)
{
    QMutexLocker lock(&m_mutex);
    // CRH=0: an SPC-2 RESERVE conflicts with any persistent reservation, and
    // with registrations too (SPC-4 §5.13.3).
    if (m_res.active || !m_regs.isEmpty()) return conflict();
    if (!m_legacyHolder.isEmpty() && m_legacyHolder != nexus) return conflict();
    m_legacyHolder = nexus;
    return good();
}

PersistentReservations::Result PersistentReservations::release(const QString &nexus)
{
    QMutexLocker lock(&m_mutex);
    if (m_res.active) return conflict();
    // Releasing someone else's (or no) reservation is a no-op.
    if (m_legacyHolder == nexus) m_legacyHolder.clear();
    return good();
}

void PersistentReservations::nexusLost(const QString &nexus)
{
    QMutexLocker lock(&m_mutex);
    if (m_legacyHolder == nexus) m_legacyHolder.clear();
    m_pendingUa.remove(nexus);
}

void PersistentReservations::reset()
{
    QMutexLocker lock(&m_mutex);
    m_legacyHolder.clear();
}

bool PersistentReservations::takeUnitAttention(const QString &nexus, uint8_t &asc, uint8_t &ascq)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_pendingUa.find(nexus);
    if (it == m_pendingUa.end() || it->isEmpty()) return false;
    auto ua = it->takeFirst();
    if (it->isEmpty()) m_pendingUa.erase(it);
    asc = ua.first;
    ascq = ua.second;
    return true;
}
