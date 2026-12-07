#ifndef LUNMANAGER_H
#define LUNMANAGER_H

#include "targetconfig.h"
#include "ibackend.h"
#include "persistentreservation.h"
#include <QMap>
#include <QSharedPointer>
#include <QMutex>
#include <QSet>
#include <QHash>
#include <set>
#include <functional>

// Per-LUN runtime state
struct LunRuntime {
    LunConfig config;      // resolved (lengthBytes filled in)
    LunConfig requested;   // as configured; hot-reload diffs against this
    QSharedPointer<IBackend> backend;
    int activeClients = 0; // Number of sessions using this LUN

    // Bumped on every hot-reload change; sessions report the change once as
    // UNIT ATTENTION with this ASC/ASCQ.
    uint64_t generation = 0;
    uint8_t  uaAsc = 0;
    uint8_t  uaAscq = 0;
};

class LunManager {
public:
    LunManager();
    ~LunManager();

    // Configure LUNs for a target. Opens backends.
    bool configureLuns(const QList<LunConfig> &luns, QString &errorMsg);

    // Hot-reload: diff against current state.
    // New LUNs are opened, removed LUNs are closed,
    // LUNs with changed path/type/offset/length are re-opened,
    // flag-only changes (readOnly) are applied in-place.
    bool applyConfig(const QList<LunConfig> &newLuns, QString &errorMsg);

    // Close all backends
    void closeAll();

    // Does the LUN exist?
    bool hasLun(uint64_t lunId) const;

    // The LUN's backend, or null if the LUN does not exist. The returned
    // reference keeps the backend alive even if a hot-reload removes or
    // replaces the LUN meanwhile; never hand out pointers into m_luns.
    QSharedPointer<IBackend> backend(uint64_t lunId) const;

    // Read from / write to a LUN (handles offset mapping). `sectorSize` is the
    // sector size the caller sized `buffer` with (blockCount * sectorSize
    // bytes, usually from lunSectorSize()). A hot-reload may swap in a backend
    // with another sector size between that call and this one; the I/O is
    // then refused with kLunNotReady instead of overrunning the buffer.
    int64_t readLun(uint64_t lunId, uint64_t lba, uint32_t blockCount, uint32_t sectorSize,
                    uint8_t *buffer);
    int64_t writeLun(uint64_t lunId, uint64_t lba, uint32_t blockCount, uint32_t sectorSize,
                     const uint8_t *buffer, bool fua = false);
    // fua: the backend that took the write is flushed before it is released
    // (not whatever backend is installed by then); a failed flush returns -1.

    // Get the exposed size of a LUN in bytes
    uint64_t lunSizeBytes(uint64_t lunId) const;

    // Get the exposed size in logical sectors
    uint64_t lunSizeSectors(uint64_t lunId) const;

    // Get the logical sector size in bytes
    uint32_t lunSectorSize(uint64_t lunId) const;

    // Is the LUN read-only?
    bool isLunReadOnly(uint64_t lunId) const;

    // Get the configured serial number string for a LUN (may be empty)
    QString lunSerialNumber(uint64_t lunId) const;

    // Track client connections
    void addClient(uint64_t lunId);
    void removeClient(uint64_t lunId);
    int clientCount(uint64_t lunId) const;

    // List of configured LUN IDs
    QList<uint64_t> lunIds() const;

    // Changes for UNIT ATTENTION reporting.
    uint64_t lunSetGeneration() const;   // bumped when LUNs are added or removed
    bool lunChange(uint64_t lunId, uint64_t &generation, uint8_t &asc, uint8_t &ascq) const;

    // Reservation state of a LUN, shared by all sessions of the target. Kept
    // across hot-reloads that replace the backend; dropped when the LUN is
    // removed. Null if the LUN does not exist.
    QSharedPointer<PersistentReservations> reservations(uint64_t lunId);

    // Called (from any thread) when a RAID member of a LUN fails. Set before
    // configureLuns(); the handler must only post the event on.
    using MemberFailedHandler = std::function<void(uint64_t lunId, int member)>;
    void setMemberFailedHandler(MemberFailedHandler h) { m_memberFailedHandler = std::move(h); }

    // Commands executing on a LUN, from every session of the target. A LUN
    // reset waits until all commands registered up to its barrier finished,
    // so no aborted write can reach the disk after the reset response.
    uint64_t beginCommand(uint64_t lunId);               // returns a token
    void endCommand(uint64_t lunId, uint64_t token);
    uint64_t commandBarrier() const;                     // last token handed out
    bool commandsDrained(uint64_t lunId, uint64_t barrier) const;

    // LUN reset epoch: bumped by a LOGICAL UNIT RESET (or target reset).
    // Sessions drop tasks that arrived in an older epoch and have not
    // started; other nexuses report UNIT ATTENTION 29/03.
    uint64_t lunReset(uint64_t lunId);                   // returns the new epoch
    uint64_t resetEpoch(uint64_t lunId) const;

private:
    QMap<uint64_t, LunRuntime> m_luns;
    QMap<uint64_t, QSharedPointer<PersistentReservations>> m_reservations;
    mutable QMutex m_mutex;

    // Command tracking: its own lock, it is touched for every command.
    mutable QMutex m_cmdMutex;
    uint64_t m_nextCmdToken = 1;
    QHash<uint64_t, std::set<uint64_t>> m_activeCmds;    // lunId -> running tokens
    QHash<uint64_t, uint64_t> m_resetEpochs;             // lunId -> epoch
    MemberFailedHandler m_memberFailedHandler;
    uint64_t m_lunSetGen = 0;
    uint64_t m_genCounter = 0;   // source of per-LUN generation values

    QSharedPointer<IBackend> createBackend(const LunConfig &config);

    static QStringList sourcePaths(const LunConfig &cfg);
    static bool sharesSource(const LunConfig &a, const LunConfig &b);
    // Replace a LUN whose new config uses the same source: close old, then open new.
    bool reopenSequential(const LunConfig &cfg, QString &errorMsg);
};

// readLun/writeLun return this while a LUN's backend is being reopened.
constexpr int64_t kLunNotReady = -2;

#endif // LUNMANAGER_H
