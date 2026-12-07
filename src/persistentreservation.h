#ifndef PERSISTENTRESERVATION_H
#define PERSISTENTRESERVATION_H

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QPair>
#include <QString>
#include <cstdint>

// SCSI reservations of one logical unit, shared by every session of the
// target (SPC-4 §5.13 persistent reservations, plus SPC-2 RESERVE/RELEASE).
//
// An I_T nexus is identified by the iSCSI initiator port name
// "<InitiatorName>,i,0x<ISID>"; there is a single target port. Registrations
// and the persistent reservation survive the loss of a nexus (a session
// closing) but not a restart of the server (APTPL is not supported). The
// SPC-2 reservation is dropped when its holder's session ends or on LUN reset.
//
// All methods are thread-safe: commands of all sessions call them from the
// worker pool.
class PersistentReservations {
public:
    // How a command may be affected by a reservation (SPC-4 table 51).
    enum class Access {
        Info,    // READ CAPACITY, PR IN/OUT: allowed under any PR (not under SPC-2)
        Read,    // READ, VERIFY, MODE SENSE, TEST UNIT READY: blocked by exclusive-access types
        Write,   // WRITE, WRITE SAME, SYNCHRONIZE CACHE, MODE SELECT, START STOP
    };

    struct Result {
        uint8_t status = 0;      // ScsiStatus
        uint8_t senseKey = 0;
        uint8_t asc = 0;
        uint8_t ascq = 0;
        QByteArray data;         // PR IN parameter data
    };

    // True if `nexus` may run a command of this access class now.
    bool allowed(const QString &nexus, Access access) const;

    // PERSISTENT RESERVE IN / OUT. `transportId` is the nexus' iSCSI
    // TransportID (reported by READ FULL STATUS).
    Result in(const QString &nexus, uint8_t serviceAction, uint32_t allocLen) const;
    Result out(const QString &nexus, const QByteArray &transportId, uint8_t serviceAction,
               uint8_t scope, uint8_t type, const QByteArray &params);

    // SPC-2 RESERVE(6/10) / RELEASE(6/10).
    Result reserve(const QString &nexus);
    Result release(const QString &nexus);

    // The session of `nexus` ended: its SPC-2 reservation is released.
    void nexusLost(const QString &nexus);
    // LUN RESET / target reset: releases the SPC-2 reservation (SPC-2 §5.5.1).
    void reset();

    // Pending UNIT ATTENTION caused by another nexus' PR OUT (preempted,
    // released, cleared). Returns false if none.
    bool takeUnitAttention(const QString &nexus, uint8_t &asc, uint8_t &ascq);

    // iSCSI TransportID (format 01b) for an initiator port name.
    static QByteArray makeTransportId(const QString &initiatorPortName);

private:
    struct Registration {
        uint64_t key = 0;
        QByteArray transportId;
    };
    struct Reservation {
        bool active = false;
        QString holder;          // for all-registrants types: the nexus that reserved
        uint8_t type = 0;
    };

    mutable QMutex m_mutex;
    uint32_t m_generation = 0;
    QHash<QString, Registration> m_regs;
    QList<QString> m_regOrder;           // registration order for READ KEYS / FULL STATUS
    Reservation m_res;
    QString m_legacyHolder;              // SPC-2 reservation holder (empty = none)
    QHash<QString, QList<QPair<uint8_t, uint8_t>>> m_pendingUa;

    static bool isAllRegistrants(uint8_t type) { return type == 7 || type == 8; }
    static bool isRegistrantsOnly(uint8_t type) { return type == 5 || type == 6; }
    static bool validType(uint8_t type) {
        return type == 1 || type == 3 || type == 5 || type == 6 || type == 7 || type == 8;
    }
    bool isHolderLocked(const QString &nexus) const;
    void unregisterLocked(const QString &nexus);
    void queueUaLocked(const QString &nexus, uint8_t asc, uint8_t ascq);
};

#endif // PERSISTENTRESERVATION_H
