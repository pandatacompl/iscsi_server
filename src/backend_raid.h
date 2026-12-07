#ifndef BACKEND_RAID_H
#define BACKEND_RAID_H

#include "ibackend.h"
#include "targetconfig.h"
#include "writebackcache.h"
#include <QList>
#include <QHash>
#include <QSharedPointer>
#include <QReadWriteLock>
#include <QMutex>
#include <QWaitCondition>
#include <QElapsedTimer>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <thread>
#include <vector>

// RAID backend implementing IBackend over a set of member IBackend instances.
//
// RAID 0 – Stripe across N disks; total = N × floor(minSize/stripe) × stripe.
//           No redundancy. Minimum 2 members.
//
// RAID 1 – Mirror to all N disks; total = floor(minSize/stripe) × stripe.
//           Reads served by the first healthy mirror. Minimum 2 members.
//
// RAID 5 – Distributed parity (4 layouts) across N disks;
//           total = (N-1) × floor(minSize/stripe) × stripe. Minimum 3 members.
//
//           Writes go to a write-back cache of whole stripe rows (several
//           dozen rows), so writes that arrive out of order — an initiator
//           keeps many in flight — still assemble into full rows and are
//           written without reading old data. A write is only a memcpy into
//           the cache; all disk I/O happens in flush threads:
//             * a row becomes full            → queued for flush at once
//             * the cache is full             → least recently used row queued
//             * a row is idle for kIdleFlushMs → queued (bounds RAM-only time)
//             * flush() (SYNCHRONIZE CACHE)   → every cached row queued, waited for
//           Flushing a partial row reads the missing sectors from the
//           members first, then writes the dirty stripes and the parity.
//           Each member has its own I/O queue and thread, and several rows
//           are flushed at once, so every disk has work queued.
//           A read takes the dirty sectors from the cache and the rest from
//           the members: all members at once (read queues, several threads
//           per member), stripes that follow each other on a member in one
//           call. A read inside one stripe is done inline.
//
// Redundancy (RAID 1 / 5): a member that fails (cannot be opened, or an I/O
// error) is marked failed and the array keeps running degraded — RAID 5 with
// one member missing (its data is rebuilt from parity on reads and flushes),
// RAID 1 while one mirror is healthy. A member opened in Rebuilding state (a
// replacement disk) is written like a healthy one but never read; a
// background thread rebuilds it from the others, then it becomes active.

class BackendRaid : public IBackend {
public:
    BackendRaid(RaidLevel level, uint32_t stripeSizeBytes,
                QList<QSharedPointer<IBackend>> members,
                Raid5Layout layout = Raid5Layout::LeftAsymmetric);
    ~BackendRaid() override;

    bool open(bool readOnly, bool takeOffline = true) override;
    void close() override;
    bool isOpen() const override { return m_open; }
    uint64_t size() const override { return m_totalSize; }
    uint32_t sectorSize() const override { return 512; }
    int64_t read(uint64_t offset, uint8_t *buffer, uint32_t length) override;
    int64_t write(uint64_t offset, const uint8_t *buffer, uint32_t length) override;
    bool flush() override;
    QString typeName() const override;
    QString path() const override { return QString(); }

    // Initial member health from the config (IBackend::MemberState per
    // member): Failed members are not opened, Rebuilding ones are rebuilt.
    // Call before open().
    void setInitialMemberStates(const std::vector<int> &states) { m_initialStates = states; }
    std::vector<int> memberStates() const override;
    int rebuildPercent() const override;
    int resyncPercent() const override;
    void setMemberFailedCallback(std::function<void(int member)> cb) override { m_failedCb = std::move(cb); }

    // Unclean-stop tracking (RAID 1 / 5), see raidstate.h. `isDirty` is asked
    // at open; `setDirty(true)` is called, and must have reached stable
    // storage when it returns, before the first write after open;
    // `setDirty(false)` after a clean close. Dirty at open means the previous
    // run ended with writes in flight: the array is resynchronised in the
    // background (RAID 5: parity recomputed from the data; RAID 1: the first
    // mirror copied to the others). Call before open().
    void setStateStore(std::function<bool()> isDirty, std::function<bool(bool)> setDirty) {
        m_stateIsDirty = std::move(isDirty);
        m_stateSet = std::move(setDirty);
    }

private:
    RaidLevel   m_level;
    uint32_t    m_stripeSize;
    Raid5Layout m_layout;
    QList<QSharedPointer<IBackend>> m_members;
    uint64_t    m_totalSize = 0;
    bool        m_open      = false;
    std::vector<uint64_t> m_memberStarts; // JBOD: cumulative byte start per member
    // I/O takes it shared; open/close take it exclusively.
    mutable QReadWriteLock m_lock;

    uint64_t calcSize() const;

    // RAID 0 / 1, writable: write-back cache in front of writeRaid0/1. Created
    // by open(), destroyed (after a drain) by close().
    std::unique_ptr<WriteBackCache> m_wb;
    static constexpr int      kWbThreads = 32;          // large runs are limited by the cache
    static constexpr uint32_t kWbMaxRun  = 4u << 20;   // joined into one array write

    // ── member health ───────────────────────────────────────────────────────
    std::vector<int> m_initialStates;
    std::function<void(int)> m_failedCb;
    // Member sizes, including members not opened because they are failed
    // (probed read-only at open): the array size never depends on which
    // members happen to be healthy.
    std::vector<uint64_t> m_memberSizes;
    uint64_t probeMemberSize(int i);
    std::atomic<int> m_state[32];                  // IBackend::MemberState, kMaxMembers
    bool readable(int i) const { return m_state[i].load() == MemberActive; }
    bool writable(int i) const { return m_state[i].load() != MemberFailed; }
    // Marks member i failed (logs once). Returns true if the array still has
    // its data (RAID 1: a healthy mirror left; RAID 5: at most one member
    // not readable).
    bool markFailed(int i, const char *why);
    bool usable() const;
    // RAID 5: the one member that cannot be read (failed or rebuilding), or
    // -1 if all are readable; -2 if more than one (data lost).
    int missingMember() const;

    // ── rebuild ─────────────────────────────────────────────────────────────
    std::thread           m_rebuildThread;
    std::atomic<bool>     m_rebuildStop{false};
    std::atomic<uint64_t> m_rebuildDone{0};
    std::atomic<uint64_t> m_rebuildTotal{0};
    // ── unclean-stop tracking and resync ────────────────────────────────────
    std::function<bool()>     m_stateIsDirty;
    std::function<bool(bool)> m_stateSet;
    QMutex                    m_dirtyMutex;              // serialises the state changes
    std::atomic<bool>         m_dirtyOnDisk{false};      // the flag is stored as dirty
    std::atomic<bool>         m_wrote{false};            // a write came in since open
    std::atomic<bool>         m_needResync{false};       // redundancy may disagree
    // RAID 5: row cache flushes must not trust the stored parity (no
    // read-modify-write) on rows the resync has not reached yet. Set at open
    // when a resync is due, cleared only once the resync finished.
    std::atomic<bool>         m_resyncActive{false};
    std::atomic<bool>         m_resyncRunning{false};    // the resync thread is running
    std::atomic<bool>         m_resyncStop{false};
    std::atomic<uint64_t>     m_resyncDone{0};           // bytes (RAID 1) / rows (RAID 5)
    std::atomic<uint64_t>     m_resyncTotal{0};
    std::atomic<uint64_t>     m_resyncRows{0};           // RAID 5: rows already consistent
    std::thread               m_resyncThread;
    void noteWrite();                  // before every write: flag dirty on disk first
    void finishConsistent();           // redundancy is consistent again
    bool flushMembersWritable();       // flush every writable member, fail those that cannot
    void startResync();
    void stopResync();
    void runResyncRaid1();
    void runResyncRaid5();
    bool stateTracked() const { return m_stateSet && (m_level == RaidLevel::Raid1 || m_level == RaidLevel::Raid5); }

    // RAID 1: writes take it shared, the rebuild takes it exclusively while
    // copying a chunk, so no write can slip in between its read and write.
    QReadWriteLock        m_mirrorLock;
    // RAID 1: overlapping writes are serialized by 1 MB region, so the
    // mirrors never end up with different versions of a block (A then B on
    // one member, B then A on the other).
    static constexpr int  kMirrorRangeLocks = 256;
    QMutex                m_mirrorRangeLocks[kMirrorRangeLocks];
    void startRebuild();
    void stopRebuild();
    void runRebuildRaid1(int target);
    void runRebuildRaid5(int target);

    // RAID 5: serializes a row's flush, its degraded (reconstructing) reads and
    // its rebuild, which all need data and parity on disk to agree.
    QMutex m_rowLocks[256];
    QMutex &rowLock(uint64_t row) { return m_rowLocks[row % 256]; }
    // Reads [intra, intra+len) of the missing data stripe `dataPos` of `row`
    // by XOR of the other members. Caller holds rowLock(row).
    bool reconstructRange(uint64_t row, int missing, uint32_t intra, uint32_t len,
                          uint8_t *out, uint8_t *scratch);

    // Returns {parityDisk, actualDisk} for RAID 5 given row, data-position, disk-count.
    struct DiskMap { int parityDisk; int actualDisk; };
    DiskMap raid5DiskMap(uint64_t row, int dataPos, int N) const;

    int64_t readRaid0(uint64_t offset, uint8_t *buf, uint32_t len);
    int64_t writeRaid0(uint64_t offset, const uint8_t *buf, uint32_t len);
    int64_t readRaid1(uint64_t offset, uint8_t *buf, uint32_t len);
    int64_t writeRaid1(uint64_t offset, const uint8_t *buf, uint32_t len);
    int64_t readRaid5(uint64_t offset, uint8_t *buf, uint32_t len);
    int64_t writeRaid5(uint64_t offset, const uint8_t *buf, uint32_t len);
    int64_t readJbod(uint64_t offset, uint8_t *buf, uint32_t len);
    int64_t writeJbod(uint64_t offset, const uint8_t *buf, uint32_t len);

    // RAID 0: the stripes of one request go to the member queues together, so
    // all members work on it at once (and a member's adjacent stripes are
    // merged into one write). A request inside one stripe is done inline.
    int64_t ioRaid0(bool write, uint64_t offset, uint8_t *buf, uint32_t len);

    // ── per-member I/O queues (RAID 5 flushes, RAID 0 requests) ─────────────
    // A batch is a set of member I/Os a caller waits for together.
    struct JobBatch {
        QMutex         mutex;
        QWaitCondition cond;
        int            pending = 0;
        bool           failed  = false;
        uint32_t       failedMask = 0;     // members whose job failed
        void reset(int n) { pending = n; failed = false; failedMask = 0; }
        void complete(bool ok, int disk);
        bool wait();                       // true if every job succeeded
    };
    struct DiskJob {
        bool      write;
        uint64_t  offset;
        uint8_t  *buf;
        uint32_t  length;
        JobBatch *batch;
        int       disk = -1;               // set by submit()
    };
    struct DiskQueue {
        IBackend           *backend = nullptr;
        QMutex              mutex;
        QWaitCondition      cond;
        std::deque<DiskJob> jobs;
        bool                stopping = false;
        bool                mergeWrites = true;   // false: no merge buffer (read queues)
        std::vector<std::thread> threads;
    };
    using DiskQueues = std::vector<std::unique_ptr<DiskQueue>>;
    DiskQueues m_diskQueues;
    // RAID 5 only: member reads of a request that spans several stripes. Apart
    // from m_diskQueues, so reads are not held up behind the flush writes of a
    // member's write queue threads, and several threads per member, so
    // concurrent commands still reach a member together.
    DiskQueues m_readQueues;
    // Several threads per member (RAID 5: kRaid5WriteThreads, RAID 0:
    // kRaid0QueueThreads), so concurrent commands still reach a member together.
    // Queue order is NOT preserved. RAID 5: every producer holds the row
    // lock(s) of its range until its batch completes, so jobs queued on one
    // member never overlap. RAID 0: jobs come from concurrent SCSI commands,
    // whose relative order is undefined anyway (ORDERED ones are serialized
    // by the session task set).
    void startDiskQueues(DiskQueues &queues, int threadsPerMember, bool mergeWrites);
    static void stopDiskQueues(DiskQueues &queues);
    static void submitTo(DiskQueues &queues, int disk, const DiskJob &job);
    void submit(int disk, const DiskJob &job) { submitTo(m_diskQueues, disk, job); }
    static void runDiskQueue(DiskQueue *q);

    // ── RAID 5: row cache ───────────────────────────────────────────────────
    enum class RowState { Free, Filling, Queued, Flushing, Failed };
    struct Row {
        uint64_t row = 0;
        uint8_t *data = nullptr;              // aligned, dataN × stripe
        std::vector<uint64_t> dirtyBits;      // one bit per 512-byte sector of the row
        std::vector<uint32_t> stripeDirty;    // dirty sectors per data stripe
        uint32_t dirtySectors = 0;
        RowState state = RowState::Free;
        qint64   lastTouch = 0;               // m_clock ms
        uint64_t incarnation = 0;             // bumped each time the slot is reused
    };
    std::vector<std::unique_ptr<Row>> m_rowPool;
    std::vector<Row *>                m_freeRows;
    QHash<uint64_t, Row *>            m_rowMap;      // row number -> cached row
    std::deque<Row *>                 m_flushQueue;
    QMutex          m_cacheMutex;
    QWaitCondition  m_workCond;     // flush threads: rows queued / stopping
    QWaitCondition  m_doneCond;     // writers and flush(): a row finished flushing
    bool            m_stopping = false;
    std::atomic<bool> m_flushFailed{false};
    std::vector<std::thread> m_flushThreads;
    QElapsedTimer   m_clock;
    int             m_dataN = 0;
    uint32_t        m_stripeSectors = 0;
    uint32_t        m_rowSectors = 0;

    bool   startRaid5();
    void   stopRaid5();
    Row   *acquireRowLocked(uint64_t row);
    void   queueRowLocked(Row *r);
    void   queueIdleRowsLocked(qint64 olderThanMs);
    void   runFlushThread();
    bool   flushRow(Row *r, uint8_t *temp, uint8_t *parity, JobBatch &batch);
    enum class FlushResult { Ok, Retry, Fatal };
    FlushResult flushRowNormal(Row *r, uint8_t *temp, uint8_t *parity, JobBatch &batch);
    FlushResult flushRowDegraded(Row *r, int missing, uint8_t *temp, uint8_t *parity,
                                 JobBatch &batch);
    // After a batch failed: marks the failed members; Retry if the array
    // still has its data, else Fatal.
    FlushResult failMembers(const JobBatch &batch);
    // Write every row cached at call time; false if a flush failed.
    bool   drainCache();

    static bool testBit(const std::vector<uint64_t> &bits, uint32_t i) {
        return (bits[i >> 6] >> (i & 63)) & 1;
    }

    static constexpr int    kMaxMembers   = 32;
    // A member sees one write at a time per queue thread; with 1 thread a HDD
    // member idles between 64-100 KB writes. Measured on 3 HDD VHDX members:
    // 1 thread 161 MB/s, 4 -> 170, 8 -> 200 (plateau; flush threads must be >= 2x).
    static constexpr int    kFlushThreads = 16;
    static constexpr int    kRaid5WriteThreads = 8;   // per member
    static constexpr int    kRaid0QueueThreads = 4;   // per member
    static constexpr int    kRaid5ReadThreads  = 4;   // per member
    static constexpr uint32_t kMaxMergedRead   = 1u << 20; // one member read
    static constexpr size_t kReadTempKeep = 1u << 20; // per-thread read buffer kept up to this
    static constexpr size_t kCacheBudget  = 64u << 20;   // bytes of row cache
    static constexpr qint64 kIdleFlushMs  = 100;
    static constexpr uint32_t kMaxMergedWrite = 1u << 20; // one member write
    static constexpr size_t ALIGN = 4096;
    static uint8_t *alignedAlloc(size_t size);
    static void     alignedFree(uint8_t *ptr);
};

#endif // BACKEND_RAID_H
