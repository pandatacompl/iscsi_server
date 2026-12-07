#include "backend_raid.h"
#include <QDebug>
#include <QVarLengthArray>
#include <algorithm>
#include <cstring>

#ifdef Q_OS_WIN
#include <malloc.h>
uint8_t *BackendRaid::alignedAlloc(size_t size)
{
    return static_cast<uint8_t *>(_aligned_malloc(size, ALIGN));
}
void BackendRaid::alignedFree(uint8_t *ptr) { if (ptr) _aligned_free(ptr); }
#else
#include <cstdlib>
uint8_t *BackendRaid::alignedAlloc(size_t size)
{
    void *p = nullptr;
    if (posix_memalign(&p, ALIGN, size) != 0) return nullptr;
    return static_cast<uint8_t *>(p);
}
void BackendRaid::alignedFree(uint8_t *ptr) { if (ptr) free(ptr); }
#endif

BackendRaid::BackendRaid(RaidLevel level, uint32_t stripeSizeBytes,
                         QList<QSharedPointer<IBackend>> members,
                         Raid5Layout layout)
    : m_level(level)
    , m_stripeSize(stripeSizeBytes)   // validated in open(); never silently changed
    , m_layout(layout)
    , m_members(std::move(members))
{
    for (auto &s : m_state) s = MemberActive;
}

BackendRaid::~BackendRaid()
{
    if (m_open) close();
}

bool BackendRaid::open(bool readOnly, bool takeOffline)
{
    if (m_members.isEmpty()) {
        qWarning() << "BackendRaid: no members configured";
        return false;
    }

    int minRequired = (m_level == RaidLevel::Raid5) ? 3
                    : (m_level == RaidLevel::Jbod)  ? 1 : 2;
    if (m_members.size() < minRequired) {
        qWarning() << "BackendRaid:" << typeName()
                   << "requires at least" << minRequired << "members, got" << m_members.size();
        return false;
    }
    if (m_members.size() > kMaxMembers) {
        qWarning() << "BackendRaid: at most" << kMaxMembers << "members supported, got"
                   << m_members.size();
        return false;
    }
    // Stripes must be whole sectors; RAID 5 members use direct I/O, which
    // needs 4 KB alignment on 4Kn / 512e disks.
    if (m_level != RaidLevel::Raid1 && m_level != RaidLevel::Jbod) {
        uint32_t align = (m_level == RaidLevel::Raid5) ? 4096 : 512;
        if (m_stripeSize == 0 || m_stripeSize % align != 0) {
            qWarning() << "BackendRaid:" << typeName() << "stripe size" << m_stripeSize
                       << "must be a multiple of" << align << "bytes";
            return false;
        }
    }

    m_readOnly = readOnly;
    const bool redundant = (m_level == RaidLevel::Raid1 || m_level == RaidLevel::Raid5);

    for (int i = 0; i < m_members.size(); ++i) {
        int st = (redundant && i < (int)m_initialStates.size()) ? m_initialStates[i] : MemberActive;
        if (st == MemberRebuilding && readOnly) st = MemberFailed;   // cannot rebuild read-only
        m_state[i] = st;
    }
    auto closeOpened = [this]() {
        for (auto &m : m_members)
            if (m->isOpen()) m->close();
    };

    for (int i = 0; i < m_members.size(); ++i) {
        // RAID 5 only: members write with FILE_FLAG_NO_BUFFERING (no NTFS
        // cache-manager lock, no cache cliff). All RAID 5 member writes come
        // from 4096-aligned row buffers at stripe-aligned offsets.
        // RAID 0/1 pass caller buffers that are not 4096-aligned, so they
        // must not use direct I/O.
        if (m_level == RaidLevel::Raid5)
            m_members[i]->setDirectIO(true);
        // No write-through on members of any level. On a disk or VHDX handle
        // it only adds FUA to every write (those handles are never cached),
        // so each stripe waited for the platter. Durability comes from
        // flush(), which SYNCHRONIZE CACHE and FUA writes call (WCE=1 is
        // reported).
        m_members[i]->setWriteThrough(false);

        if (m_state[i] == MemberFailed) {
            qWarning() << "BackendRaid:" << typeName() << "member" << i << m_members[i]->path()
                       << "is marked failed and is not used";
            continue;
        }
        if (!m_members[i]->open(readOnly, takeOffline)) {
            qWarning() << "BackendRaid: failed to open member" << i << m_members[i]->path();
            if (redundant) {
                m_state[i] = MemberFailed;   // run degraded if the others suffice
                if (m_failedCb) m_failedCb(i);
                continue;
            }
            closeOpened();
            return false;
        }
    }

    // The array reports 512-byte sectors and addresses members in 512-byte
    // units (RAID 5 with direct I/O). A member with 4096-byte logical sectors
    // (4Kn) would fail those I/Os, and a redundant array would then mark a
    // healthy disk failed. Refuse such a configuration up front.
    for (int i = 0; i < m_members.size(); ++i) {
        if (m_members[i]->isOpen() && m_members[i]->sectorSize() != 512) {
            qWarning() << "BackendRaid: member" << i << m_members[i]->path() << "has"
                       << m_members[i]->sectorSize() << "byte sectors; RAID members must have "
                          "512-byte logical sectors (512n / 512e)";
            closeOpened();
            return false;
        }
    }

    // Sizes of all members, also those not opened (failed): the array size
    // must not grow because its smallest member is currently failed.
    m_memberSizes.assign(m_members.size(), 0);
    for (int i = 0; i < m_members.size(); ++i)
        m_memberSizes[i] = probeMemberSize(i);
    if (redundant) {
        // A replacement smaller than the array cannot be rebuilt (the rebuild
        // would write past its end): keep it out instead of shrinking the array.
        uint64_t baseline = UINT64_MAX;
        for (int i = 0; i < m_members.size(); ++i)
            if (m_state[i] != MemberRebuilding && m_memberSizes[i] > 0)
                baseline = std::min(baseline, m_memberSizes[i]);
        const uint64_t unit = (m_level == RaidLevel::Raid5) ? m_stripeSize : 512;
        for (int i = 0; i < m_members.size(); ++i) {
            if (m_state[i] == MemberRebuilding && baseline != UINT64_MAX
                    && m_memberSizes[i] / unit < baseline / unit) {
                qWarning() << "BackendRaid: replacement member" << i << m_members[i]->path()
                           << "(" << m_memberSizes[i] << "bytes) is smaller than the array members ("
                           << baseline << "bytes)";
                m_members[i]->close();
                m_memberSizes[i] = 0;   // not part of the array geometry
                markFailed(i, "replacement is too small");
            }
        }
    }
    if (!usable()) {
        qWarning() << "BackendRaid:" << typeName() << "has too few healthy members to run";
        closeOpened();
        return false;
    }

    // Precompute JBOD member start offsets (before calcSize which sums them)
    if (m_level == RaidLevel::Jbod) {
        m_memberStarts.clear();
        uint64_t start = 0;
        for (const auto &m : m_members) {
            m_memberStarts.push_back(start);
            start += m->size();
        }
    }

    m_totalSize = calcSize();
    if (m_totalSize == 0) {
        qWarning() << "BackendRaid: calculated array size is 0 (members too small for stripe size?)";
        closeOpened();
        return false;
    }

    if (m_level == RaidLevel::Raid5 && !startRaid5()) {
        closeOpened();
        return false;
    }
    if (m_level == RaidLevel::Raid0)
        startDiskQueues(m_diskQueues, kRaid0QueueThreads, true);
    if (!readOnly && (m_level == RaidLevel::Raid0 || m_level == RaidLevel::Raid1)) {
        // The workers do not take m_lock: close() drains them while holding it.
        m_wb.reset(new WriteBackCache(
            [this](uint64_t off, const uint8_t *data, uint32_t len) {
                const int64_t r = m_level == RaidLevel::Raid0 ? writeRaid0(off, data, len)
                                                              : writeRaid1(off, data, len);
                if (r != (int64_t)len)
                    qWarning() << "BackendRaid:" << typeName() << "cached write failed at"
                               << off << "length" << len;
                return r == (int64_t)len;
            },
            kWbThreads, kCacheBudget, kWbMaxRun));
    }

    for (int i = 0; i < m_members.size(); ++i)
        if (m_state[i] != MemberActive)
            qWarning() << "BackendRaid:" << typeName() << "member" << i
                       << (m_state[i] == MemberFailed ? "failed: array is degraded"
                                                       : "will be rebuilt");

    // Was the array stopped uncleanly last time? Then data and parity (or the
    // mirrors) may disagree. Only a healthy writable array is resynchronised:
    // with a member missing there is nothing to compare against, and a
    // rebuild recomputes the missing member anyway (which also ends the
    // doubt, see finishConsistent()).
    m_wrote = false;
    m_needResync = false;
    m_resyncActive = false;
    m_resyncStop = false;
    m_resyncRows = 0;
    m_resyncDone = 0;
    m_resyncTotal = 0;
    m_dirtyOnDisk = false;
    if (stateTracked() && !readOnly && m_stateIsDirty && m_stateIsDirty()) {
        m_dirtyOnDisk = true;
        m_needResync = true;
        bool healthy = true;
        for (int i = 0; i < m_members.size(); ++i)
            if (m_state[i] != MemberActive) healthy = false;
        if (healthy) {
            m_resyncActive = true;   // from the first flush on: no read-modify-write
            qWarning() << "BackendRaid:" << typeName()
                       << "was not closed cleanly: redundancy will be resynchronised";
        } else {
            qWarning() << "BackendRaid:" << typeName()
                       << "was not closed cleanly, but a member is missing: "
                          "resync is postponed until the array is healthy";
        }
    }
    m_open = true;
    startRebuild();
    startResync();
    qDebug() << "BackendRaid:" << typeName() << "opened,"
             << m_members.size() << "members, total" << m_totalSize << "bytes";
    return true;
}

void BackendRaid::close()
{
    stopRebuild();              // takes m_lock itself, so before the write lock
    stopResync();               // likewise
    QWriteLocker wl(&m_lock);   // no I/O in progress from here on
    if (!m_open) return;

    bool clean = true;          // everything acknowledged is on the members
    if (m_level == RaidLevel::Raid5) {
        if (!drainCache()) {
            qWarning() << "BackendRaid: some cached RAID 5 rows could not be written on close";
            clean = false;
        }
        stopRaid5();
    }
    if (m_wb) {
        if (!m_wb->drain()) {
            qWarning() << "BackendRaid: some cached writes could not be written";
            clean = false;
        }
        m_wb.reset();
    }
    if (m_level == RaidLevel::Raid0)
        stopDiskQueues(m_diskQueues);
    m_open = false;

    // A clean close clears the unclean-stop flag: the members' caches are
    // flushed first, and a resync that did not finish keeps it.
    if (stateTracked() && !m_readOnly) {
        for (int i = 0; i < m_members.size(); ++i)
            if (m_members[i]->isOpen() && writable(i) && !m_members[i]->flush())
                clean = false;
        QMutexLocker dl(&m_dirtyMutex);
        if (clean && !m_needResync && m_dirtyOnDisk) {
            if (m_stateSet(false))
                m_dirtyOnDisk = false;
            else
                qWarning() << "BackendRaid: could not record the clean close; "
                              "the array will be resynchronised at the next start";
        }
    }

    for (auto &m : m_members) {
        if (m->isOpen())
            m->close();
    }
}

bool BackendRaid::flush()
{
    // Shared lock: SYNCHRONIZE CACHE only has to cover writes issued before
    // it; new writes may continue meanwhile.
    bool ok = true;
    // Held through the member flushes too, so close() cannot close member
    // handles in the middle of a FlushFileBuffers.
    QReadLocker rl(&m_lock);
    if (!m_open) return false;
    if (m_level == RaidLevel::Raid5 && !drainCache())
        ok = false;   // a row could not be written: report it, data is not durable
    if (m_wb && !m_wb->drain())
        ok = false;

    // Commit member caches (FlushFileBuffers / disk cache flush). On a
    // redundant array a member that cannot flush is dropped, not fatal.
    for (int i = 0; i < m_members.size(); ++i) {
        if (!m_members[i]->isOpen() || !writable(i)) continue;
        if (!m_members[i]->flush()) {
            const bool redundant = (m_level == RaidLevel::Raid1 || m_level == RaidLevel::Raid5);
            if (!redundant || !markFailed(i, "flush failed"))
                ok = false;
        }
    }
    return ok;
}

uint64_t BackendRaid::calcSize() const
{
    if (m_members.isEmpty()) return 0;

    // Every member counts, failed ones too (sizes probed at open): otherwise
    // a failed smallest member would make the array grow, exposing rows whose
    // parity was never written and losing them again when it comes back.
    // A failed member whose size cannot be determined (missing) is skipped.
    uint64_t minSize = UINT64_MAX;
    for (int i = 0; i < m_members.size(); ++i) {
        const uint64_t s = (i < (int)m_memberSizes.size()) ? m_memberSizes[i]
                                                           : m_members[i]->size();
        if (s > 0 || m_state[i] != MemberFailed)
            minSize = std::min(minSize, s);
    }
    if (minSize == UINT64_MAX) return 0;

    if (m_level == RaidLevel::Jbod) {
        uint64_t total = 0;
        for (const auto &m : m_members) total += m->size();
        return total;
    }

    if (m_stripeSize == 0) return 0;   // rejected in open() for striped levels
    uint64_t rows = minSize / m_stripeSize;
    if (rows == 0) return 0;

    int N = m_members.size();
    switch (m_level) {
    case RaidLevel::Raid0: return rows * (uint64_t)m_stripeSize * N;
    case RaidLevel::Raid1: return rows * (uint64_t)m_stripeSize;
    case RaidLevel::Raid5: return rows * (uint64_t)m_stripeSize * (N - 1);
    case RaidLevel::Jbod:  break; // handled above
    }
    return 0;
}

BackendRaid::DiskMap BackendRaid::raid5DiskMap(uint64_t row, int dataPos, int N) const
{
    int parityDisk, actualDisk;
    switch (m_layout) {
    case Raid5Layout::LeftAsymmetric:
        parityDisk = N - 1 - (int)(row % N);
        actualDisk = (dataPos < parityDisk) ? dataPos : dataPos + 1;
        break;
    case Raid5Layout::LeftSymmetric:
        // Linux md ALGORITHM_LEFT_SYMMETRIC: data continues after the parity disk
        parityDisk = N - 1 - (int)(row % N);
        actualDisk = (parityDisk + 1 + dataPos) % N;
        break;
    case Raid5Layout::RightAsymmetric:
        parityDisk = (int)(row % N);
        actualDisk = (dataPos < parityDisk) ? dataPos : dataPos + 1;
        break;
    case Raid5Layout::RightSymmetric:
        parityDisk = (int)(row % N);
        actualDisk = (parityDisk + 1 + dataPos) % N;
        break;
    default:
        parityDisk = N - 1 - (int)(row % N);
        actualDisk = (dataPos < parityDisk) ? dataPos : dataPos + 1;
        break;
    }
    return {parityDisk, actualDisk};
}

QString BackendRaid::typeName() const
{
    switch (m_level) {
    case RaidLevel::Raid0: return QStringLiteral("RAID-0");
    case RaidLevel::Raid1: return QStringLiteral("RAID-1");
    case RaidLevel::Raid5: return QStringLiteral("RAID-5");
    case RaidLevel::Jbod:  return QStringLiteral("JBOD");
    }
    return QStringLiteral("RAID");
}

int64_t BackendRaid::read(uint64_t offset, uint8_t *buffer, uint32_t length)
{
    if (length == 0) return 0;

    QReadLocker rl(&m_lock);
    if (!m_open) return -1;
    if (offset > m_totalSize || length > m_totalSize - offset) {
        qWarning() << "BackendRaid::read out of bounds: offset" << offset
                   << "len" << length << "totalSize" << m_totalSize;
        return -1;
    }
    if (m_wb && !m_wb->waitRange(offset, length))
        return -1;

    switch (m_level) {
    case RaidLevel::Raid0: return readRaid0(offset, buffer, length);
    case RaidLevel::Raid1: return readRaid1(offset, buffer, length);
    case RaidLevel::Raid5: return readRaid5(offset, buffer, length);
    case RaidLevel::Jbod:  return readJbod(offset, buffer, length);
    }
    return -1;
}

int64_t BackendRaid::write(uint64_t offset, const uint8_t *buffer, uint32_t length)
{
    if (length == 0) return 0;

    QReadLocker rl(&m_lock);
    if (!m_open || m_readOnly) return -1;
    if (offset > m_totalSize || length > m_totalSize - offset) {
        qWarning() << "BackendRaid::write out of bounds";
        return -1;
    }
    noteWrite();
    if (m_wb)
        return m_wb->write(offset, buffer, length) ? (int64_t)length : -1;

    switch (m_level) {
    case RaidLevel::Raid0: return writeRaid0(offset, buffer, length);
    case RaidLevel::Raid1: return writeRaid1(offset, buffer, length);
    case RaidLevel::Raid5: return writeRaid5(offset, buffer, length);
    case RaidLevel::Jbod:  return writeJbod(offset, buffer, length);
    }
    return -1;
}

// ─────────────────────────────────────────────
// RAID 0  (striping)
// ─────────────────────────────────────────────

int64_t BackendRaid::readRaid0(uint64_t offset, uint8_t *buf, uint32_t len)
{
    return ioRaid0(false, offset, buf, len);
}

int64_t BackendRaid::writeRaid0(uint64_t offset, const uint8_t *buf, uint32_t len)
{
    // Jobs only read from the buffer when writing.
    return ioRaid0(true, offset, const_cast<uint8_t *>(buf), len);
}

int64_t BackendRaid::ioRaid0(bool write, uint64_t offset, uint8_t *buf, uint32_t len)
{
    const int      N = m_members.size();
    const uint32_t S = m_stripeSize;

    // Inside one stripe: one member, no reason to hand it to a queue thread.
    const uint64_t firstStripe = offset / S;
    if (firstStripe == (offset + len - 1) / S || m_diskQueues.empty()) {
        uint32_t pos = 0;
        while (pos < len) {
            const uint64_t absOff   = offset + pos;
            const uint64_t stripeNo = absOff / S;
            const uint32_t intra    = (uint32_t)(absOff % S);
            const int      disk     = (int)(stripeNo % N);
            const uint64_t diskOff  = (stripeNo / N) * S + intra;
            const uint32_t chunk    = std::min(S - intra, len - pos);
            const int64_t r = write ? m_members[disk]->write(diskOff, buf + pos, chunk)
                                    : m_members[disk]->read(diskOff, buf + pos, chunk);
            if (r != (int64_t)chunk) return -1;
            pos += chunk;
        }
        return (int64_t)len;
    }

    // Every stripe piece becomes a job on its member's queue; all members run
    // at once. A member's pieces are contiguous on it (consecutive rows), so
    // its queue merges the writes into one.
    JobBatch batch;
    batch.reset((int)((offset + len - 1) / S - firstStripe + 1));
    // A member's pieces are queued in one step. Queued one by one, an idle
    // thread took each before its neighbour arrived, nothing merged, and the
    // member got stripe-sized writes.
    const uint64_t lastStripe = (offset + len - 1) / S;
    for (int d = 0; d < N; ++d) {
        // First stripe of the request on member d; then every N-th one.
        uint64_t stripeNo = firstStripe + (uint64_t)((d + N - (int)(firstStripe % N)) % N);
        if (stripeNo > lastStripe) continue;
        DiskQueue *q = m_diskQueues[d].get();
        QMutexLocker l(&q->mutex);
        for (; stripeNo <= lastStripe; stripeNo += N) {
            const uint64_t absOff  = std::max(offset, stripeNo * S);
            const uint32_t intra   = (uint32_t)(absOff % S);
            const uint32_t pos     = (uint32_t)(absOff - offset);
            const uint64_t diskOff = (stripeNo / N) * S + intra;
            const uint32_t chunk   = std::min(S - intra, len - pos);
            q->jobs.push_back({write, diskOff, buf + pos, chunk, &batch, d});
        }
        q->cond.wakeOne();
    }
    return batch.wait() ? (int64_t)len : -1;
}

// ─────────────────────────────────────────────
// RAID 1  (mirroring)
// ─────────────────────────────────────────────

int64_t BackendRaid::readRaid1(uint64_t offset, uint8_t *buf, uint32_t len)
{
    // First healthy mirror; a mirror that fails a read is dropped and the
    // next one serves it — that is the point of a mirror. A rebuilding
    // mirror is never read.
    for (int i = 0; i < m_members.size(); ++i) {
        if (!readable(i)) continue;
        if (m_members[i]->read(offset, buf, len) == (int64_t)len)
            return (int64_t)len;
        if (!markFailed(i, "read error")) break;
    }
    return -1;
}

int64_t BackendRaid::writeRaid1(uint64_t offset, const uint8_t *buf, uint32_t len)
{
    // Every healthy or rebuilding mirror takes the write; one that fails is
    // dropped (it would serve stale data later). The write succeeds while a
    // healthy mirror has it.
    QReadLocker ml(&m_mirrorLock);

    // Serialize overlapping writes: each member must see them in the same
    // order. Locks are taken in ascending index order (no deadlock); a write
    // that spans many regions simply takes several.
    bool lockIdx[kMirrorRangeLocks] = {};
    const uint64_t firstRegion = offset >> 20;
    const uint64_t lastRegion  = (offset + len - 1) >> 20;
    for (uint64_t r = firstRegion; r <= lastRegion && r - firstRegion < kMirrorRangeLocks; ++r)
        lockIdx[r % kMirrorRangeLocks] = true;
    for (int k = 0; k < kMirrorRangeLocks; ++k)
        if (lockIdx[k]) m_mirrorRangeLocks[k].lock();

    bool anyHealthy = false;
    for (int i = 0; i < m_members.size(); ++i) {
        if (!writable(i)) continue;
        if (m_members[i]->write(offset, buf, len) == (int64_t)len) {
            if (readable(i)) anyHealthy = true;
        } else {
            markFailed(i, "write error");
        }
    }
    for (int k = kMirrorRangeLocks - 1; k >= 0; --k)
        if (lockIdx[k]) m_mirrorRangeLocks[k].unlock();
    return anyHealthy ? (int64_t)len : -1;
}
// ─────────────────────────────────────────────
// JBOD  (concatenation)
// ─────────────────────────────────────────────

// Find the member index whose range covers absOff using the precomputed start table.
static int jbodFindMember(const std::vector<uint64_t> &starts, uint64_t absOff)
{
    int lo = 0, hi = (int)starts.size() - 1;
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        if (starts[mid] <= absOff) lo = mid; else hi = mid - 1;
    }
    return lo;
}

int64_t BackendRaid::readJbod(uint64_t offset, uint8_t *buf, uint32_t len)
{
    uint32_t pos = 0;
    while (pos < len) {
        uint64_t absOff = offset + pos;
        int disk = jbodFindMember(m_memberStarts, absOff);
        uint64_t memberOff  = absOff - m_memberStarts[disk];
        uint64_t memberSize = m_members[disk]->size();
        uint32_t chunk = (uint32_t)std::min((uint64_t)(len - pos), memberSize - memberOff);
        if (chunk == 0) return -1;   // zero-size member: cannot make progress
        if (m_members[disk]->read(memberOff, buf + pos, chunk) != (int64_t)chunk) return -1;
        pos += chunk;
    }
    return (int64_t)len;
}

int64_t BackendRaid::writeJbod(uint64_t offset, const uint8_t *buf, uint32_t len)
{
    uint32_t pos = 0;
    while (pos < len) {
        uint64_t absOff = offset + pos;
        int disk = jbodFindMember(m_memberStarts, absOff);
        uint64_t memberOff  = absOff - m_memberStarts[disk];
        uint64_t memberSize = m_members[disk]->size();
        uint32_t chunk = (uint32_t)std::min((uint64_t)(len - pos), memberSize - memberOff);
        if (chunk == 0) return -1;   // zero-size member: cannot make progress
        if (m_members[disk]->write(memberOff, buf + pos, chunk) != (int64_t)chunk) return -1;
        pos += chunk;
    }
    return (int64_t)len;
}

// ═════════════════════════════════════════════════════════════════════════════
// RAID 5
//
// Logical stripe S maps to: row = S / (N-1), dataPos = S % (N-1),
// member offset = row × stripeSize (+ offset inside the stripe).
//
// Correctness rules the code below relies on:
//  1. One cache entry per row at most. A row in Flushing state is not
//     written to; writers wait until its flush finishes.
//  2. A row leaves the cache only after its flush succeeded. So a sector that
//     is not dirty in the cache is current on disk (for every write already
//     acknowledged) — reads use this to combine cache and disk.
//  3. During a flush, the flush thread writes only the clean sectors of the
//     row buffer (merging disk data in); readers copy only dirty sectors.
// ═════════════════════════════════════════════════════════════════════════════

// ── per-member I/O queues ────────────────────────────────────────────────────

void BackendRaid::JobBatch::complete(bool ok, int disk)
{
    QMutexLocker l(&mutex);
    if (!ok) {
        failed = true;
        if (disk >= 0) failedMask |= 1u << disk;
    }
    if (--pending == 0)
        cond.wakeAll();
}

bool BackendRaid::JobBatch::wait()
{
    QMutexLocker l(&mutex);
    while (pending > 0)
        cond.wait(&mutex);
    return !failed;
}

void BackendRaid::submitTo(DiskQueues &queues, int disk, const DiskJob &job)
{
    DiskQueue *q = queues[disk].get();
    QMutexLocker l(&q->mutex);
    q->jobs.push_back(job);
    q->jobs.back().disk = disk;
    q->cond.wakeOne();
}

// Neighbouring rows are flushed by different threads at the same time, so a
// disk often has writes waiting that continue each other. They are copied into
// one buffer and written with one call (up to kMaxMergedWrite).
void BackendRaid::runDiskQueue(DiskQueue *q)
{
    uint8_t *merge = nullptr;   // allocated on the first merge; stays null if that fails: no merging
    bool mergeTried = false;
    std::vector<DiskJob> run;
    for (;;) {
        run.clear();
        uint32_t total = 0;
        {
            QMutexLocker l(&q->mutex);
            while (q->jobs.empty() && !q->stopping)
                q->cond.wait(&q->mutex);
            if (q->jobs.empty())
                break;   // stopping and drained
            run.push_back(q->jobs.front());
            q->jobs.pop_front();
            total = run.front().length;
            // Queued jobs belong to different rows and never overlap, so a
            // later one may be taken ahead of the others.
            for (auto it = q->jobs.begin(); q->mergeWrites && run.front().write
                                            && it != q->jobs.end();) {
                if (it->write && it->offset == run.front().offset + total
                    && total + it->length <= kMaxMergedWrite) {
                    if (!merge) {
                        if (mergeTried)
                            break;   // allocation failed earlier: no merging
                        mergeTried = true;
                        merge = alignedAlloc(kMaxMergedWrite);
                        if (!merge)
                            break;
                    }
                    total += it->length;
                    run.push_back(*it);
                    q->jobs.erase(it);
                    it = q->jobs.begin();
                } else {
                    ++it;
                }
            }
            if (!q->jobs.empty())
                q->cond.wakeOne();   // several jobs may have arrived with one wake-up
        }
        const DiskJob &first = run.front();
        uint8_t *buf = first.buf;
        if (run.size() > 1) {
            uint32_t pos = 0;
            for (const DiskJob &j : run) {
                memcpy(merge + pos, j.buf, j.length);
                pos += j.length;
            }
            buf = merge;
        }
        int64_t r = first.write ? q->backend->write(first.offset, buf, total)
                                : q->backend->read(first.offset, buf, total);
        for (const DiskJob &j : run)
            j.batch->complete(r == (int64_t)total, j.disk);
    }
    alignedFree(merge);
}

void BackendRaid::startDiskQueues(DiskQueues &queues, int threadsPerMember, bool mergeWrites)
{
    queues.clear();
    for (int i = 0; i < m_members.size(); ++i) {
        std::unique_ptr<DiskQueue> q(new DiskQueue);
        q->backend = m_members[i].get();
        q->mergeWrites = mergeWrites;
        for (int t = 0; t < threadsPerMember; ++t)
            q->threads.emplace_back(&BackendRaid::runDiskQueue, q.get());
        queues.push_back(std::move(q));
    }
}

void BackendRaid::stopDiskQueues(DiskQueues &queues)
{
    for (auto &q : queues) {
        {
            QMutexLocker l(&q->mutex);
            q->stopping = true;
            q->cond.wakeAll();
        }
        for (auto &t : q->threads)
            if (t.joinable()) t.join();
    }
    queues.clear();
}

// ── start / stop ─────────────────────────────────────────────────────────────

bool BackendRaid::startRaid5()
{
    const int N = m_members.size();
    m_dataN         = N - 1;
    m_stripeSectors = m_stripeSize / 512;
    m_rowSectors    = (uint32_t)m_dataN * m_stripeSectors;
    const size_t rowBytes = (size_t)m_dataN * m_stripeSize;

    // Cache size: ~64 MB of rows, at least 8 rows, at most 1024. The cap must
    // not cut the budget for small rows (3 × 64 KB stripes: 128 KB rows, 512
    // of them): writes that arrive further apart than the cache holds are
    // flushed as partial rows, by reconstruct or read-modify-write.
    size_t rows = std::max<size_t>(8, std::min<size_t>(1024, kCacheBudget / rowBytes));

    m_rowPool.clear();
    m_freeRows.clear();
    m_rowMap.clear();
    m_flushQueue.clear();
    for (size_t i = 0; i < rows; ++i) {
        std::unique_ptr<Row> r(new Row);
        r->data = alignedAlloc(rowBytes);
        if (!r->data) {
            qWarning() << "BackendRaid: cannot allocate RAID 5 row cache";
            for (auto &p : m_rowPool) alignedFree(p->data);
            m_rowPool.clear();
            m_freeRows.clear();
            return false;
        }
        r->dirtyBits.assign((m_rowSectors + 63) / 64, 0);
        r->stripeDirty.assign(m_dataN, 0);
        m_freeRows.push_back(r.get());
        m_rowPool.push_back(std::move(r));
    }

    m_stopping = false;
    m_flushFailed = false;
    m_clock.start();

    startDiskQueues(m_diskQueues, kRaid5WriteThreads, true);
    startDiskQueues(m_readQueues, kRaid5ReadThreads, false);

    m_flushThreads.clear();
    const int flushThreads = (int)std::min<size_t>(kFlushThreads, rows);
    for (int i = 0; i < flushThreads; ++i)
        m_flushThreads.emplace_back(&BackendRaid::runFlushThread, this);

    qDebug() << "BackendRaid: RAID 5 row cache" << rows << "rows x" << rowBytes / 1024 << "KB";
    return true;
}

void BackendRaid::stopRaid5()
{
    {
        QMutexLocker l(&m_cacheMutex);
        m_stopping = true;
        m_workCond.wakeAll();
        m_doneCond.wakeAll();
    }
    for (auto &t : m_flushThreads)
        if (t.joinable()) t.join();
    m_flushThreads.clear();

    stopDiskQueues(m_diskQueues);
    stopDiskQueues(m_readQueues);

    for (auto &r : m_rowPool) alignedFree(r->data);
    m_rowPool.clear();
    m_freeRows.clear();
    m_rowMap.clear();
    m_flushQueue.clear();
}

// ── cache management (all *Locked functions: caller holds m_cacheMutex) ──────

void BackendRaid::queueRowLocked(Row *r)
{
    if (r->state != RowState::Filling) return;
    r->state = RowState::Queued;
    m_flushQueue.push_back(r);
    m_workCond.wakeOne();
}

void BackendRaid::queueIdleRowsLocked(qint64 olderThanMs)
{
    const qint64 now = m_clock.elapsed();
    for (Row *r : m_rowMap)
        if (r->state == RowState::Filling && now - r->lastTouch >= olderThanMs)
            queueRowLocked(r);
}

BackendRaid::Row *BackendRaid::acquireRowLocked(uint64_t row)
{
    for (;;) {
        if (m_flushFailed || m_stopping)
            return nullptr;

        auto it = m_rowMap.constFind(row);
        if (it != m_rowMap.constEnd()) {
            Row *r = it.value();
            // A queued row has not been picked up by a flush thread yet (that
            // happens under this mutex), so it can still take writes.
            if (r->state == RowState::Filling || r->state == RowState::Queued)
                return r;
            if (r->state == RowState::Failed)
                return nullptr;
            m_doneCond.wait(&m_cacheMutex);   // Flushing: wait for it to finish
            continue;
        }

        if (!m_freeRows.empty()) {
            Row *r = m_freeRows.back();
            m_freeRows.pop_back();
            r->row = row;
            r->state = RowState::Filling;
            r->lastTouch = m_clock.elapsed();
            m_rowMap.insert(row, r);
            return r;
        }

        // Cache full: queue the least recently used row still filling, then
        // wait for any flush to free a slot.
        Row *lru = nullptr;
        for (Row *r : m_rowMap)
            if (r->state == RowState::Filling && (!lru || r->lastTouch < lru->lastTouch))
                lru = r;
        if (lru)
            queueRowLocked(lru);
        m_doneCond.wait(&m_cacheMutex);
    }
}

// ── flush threads ────────────────────────────────────────────────────────────

void BackendRaid::runFlushThread()
{
    const size_t rowBytes = (size_t)m_dataN * m_stripeSize;
    uint8_t *temp   = alignedAlloc(rowBytes);
    uint8_t *parity = alignedAlloc(m_stripeSize);
    JobBatch batch;

    QMutexLocker l(&m_cacheMutex);
    for (;;) {
        while (m_flushQueue.empty() && !m_stopping) {
            // On timeout, push out rows nobody has touched for a while, so
            // data does not sit in RAM indefinitely between SYNCHRONIZE CACHEs.
            if (!m_workCond.wait(&m_cacheMutex, (unsigned long)kIdleFlushMs))
                queueIdleRowsLocked(kIdleFlushMs);
        }
        if (m_flushQueue.empty())
            break;   // stopping, nothing left

        Row *r = m_flushQueue.front();
        m_flushQueue.pop_front();
        r->state = RowState::Flushing;

        l.unlock();
        bool ok = (temp && parity) && flushRow(r, temp, parity, batch);
        l.relock();

        if (ok) {
            m_rowMap.remove(r->row);
            std::fill(r->dirtyBits.begin(), r->dirtyBits.end(), 0);
            std::fill(r->stripeDirty.begin(), r->stripeDirty.end(), 0);
            r->dirtySectors = 0;
            r->state = RowState::Free;
            ++r->incarnation;
            m_freeRows.push_back(r);
        } else {
            // Keep the data readable from the cache; further writes and
            // SYNCHRONIZE CACHE report the failure.
            qWarning() << "BackendRaid: RAID 5 flush of row" << r->row << "failed";
            r->state = RowState::Failed;
            m_flushFailed = true;
        }
        m_doneCond.wakeAll();
    }
    l.unlock();

    alignedFree(temp);
    alignedFree(parity);
}

BackendRaid::FlushResult BackendRaid::flushRowNormal(Row *r, uint8_t *temp, uint8_t *parity,
                                                      JobBatch &batch)
{
    const int      N = m_members.size();
    const uint32_t S = m_stripeSize;
    const uint64_t rowOff = r->row * S;
    const int parityDisk = raid5DiskMap(r->row, 0, N).parityDisk;

    // Parity of sector k depends only on sector k of each stripe, so the
    // flush can work on the part of the stripes that was written: the span
    // [a, b) covering every dirty sector of every stripe, rounded to 4 KB
    // for direct I/O. A random 4 KB write then moves 4 KB per disk, not a
    // whole stripe.
    uint32_t lo = m_stripeSectors, hi = 0;
    int dirtyStripes = 0;
    for (int dp = 0; dp < m_dataN; ++dp) {
        if (r->stripeDirty[dp] == 0) continue;
        ++dirtyStripes;
        const uint32_t base = (uint32_t)dp * m_stripeSectors;
        uint32_t s = 0;
        while (s < m_stripeSectors && !testBit(r->dirtyBits, base + s)) ++s;
        lo = std::min(lo, s);
        uint32_t e = m_stripeSectors;
        while (e > 0 && !testBit(r->dirtyBits, base + e - 1)) --e;
        hi = std::max(hi, e);
    }
    if (dirtyStripes == 0) return FlushResult::Ok;
    const uint32_t a = (lo * 512) / 4096 * 4096;
    const uint32_t b = std::min<uint32_t>(S, ((hi * 512) + 4095) / 4096 * 4096);
    const uint32_t spanLen = b - a;
    const uint32_t spanSectors = spanLen / 512;

    // Dirty sectors of a stripe inside the span (all of them lie inside it).
    auto fullInSpan = [&](int dp) { return r->stripeDirty[dp] == spanSectors; };

    // Choose the cheaper way to get the new parity:
    //  reconstruct — read every data stripe not fully written in the span,
    //                parity = XOR of all data;
    //  read-modify-write — read the old data of the written stripes and the
    //                old parity, parity ^= old ^ new.
    int reconstructReads = 0;
    for (int dp = 0; dp < m_dataN; ++dp)
        if (!fullInSpan(dp)) ++reconstructReads;
    // Until the resync has been over this row, its stored parity cannot be
    // trusted (unclean stop): read-modify-write would carry the error on.
    const bool parityTrusted = !m_resyncActive.load() || r->row < m_resyncRows.load();
    const bool rmw = parityTrusted && (dirtyStripes + 1) < reconstructReads;

    // 1. Reads (parallel across members).
    int reads = rmw ? dirtyStripes + 1 : reconstructReads;
    if (reads > 0) {
        batch.reset(reads);
        for (int dp = 0; dp < m_dataN; ++dp) {
            bool need = rmw ? (r->stripeDirty[dp] > 0) : !fullInSpan(dp);
            if (need)
                submit(raid5DiskMap(r->row, dp, N).actualDisk,
                       {false, rowOff + a, temp + (size_t)dp * S + a, spanLen, &batch});
        }
        if (rmw)
            submit(parityDisk, {false, rowOff + a, parity + a, spanLen, &batch});
        if (!batch.wait())
            return failMembers(batch);   // nothing written yet: retry degraded
    }

    // 2. Fill the clean sectors of each stripe that was read, so the row
    //    buffer holds the complete new data over the span.
    for (int dp = 0; dp < m_dataN; ++dp) {
        bool wasRead = rmw ? (r->stripeDirty[dp] > 0) : !fullInSpan(dp);
        if (!wasRead) continue;
        uint8_t       *dst = r->data + (size_t)dp * S;
        const uint8_t *src = temp + (size_t)dp * S;
        if (r->stripeDirty[dp] == 0) {
            memcpy(dst + a, src + a, spanLen);
            continue;
        }
        const uint32_t base = (uint32_t)dp * m_stripeSectors;
        for (uint32_t s = a / 512; s < b / 512; ++s)
            if (!testBit(r->dirtyBits, base + s))
                memcpy(dst + (size_t)s * 512, src + (size_t)s * 512, 512);
    }

    // 3. Parity over the span.
    uint64_t *p64 = reinterpret_cast<uint64_t *>(parity + a);
    const uint32_t words = spanLen / 8;
    if (rmw) {
        // parity_new = parity_old ^ data_old ^ data_new, for written stripes
        for (int dp = 0; dp < m_dataN; ++dp) {
            if (r->stripeDirty[dp] == 0) continue;
            const uint64_t *o64 = reinterpret_cast<const uint64_t *>(temp + (size_t)dp * S + a);
            const uint64_t *n64 = reinterpret_cast<const uint64_t *>(r->data + (size_t)dp * S + a);
            for (uint32_t i = 0; i < words; ++i) p64[i] ^= o64[i] ^ n64[i];
        }
    } else {
        memset(parity + a, 0, spanLen);
        for (int dp = 0; dp < m_dataN; ++dp) {
            const uint64_t *s64 = reinterpret_cast<const uint64_t *>(r->data + (size_t)dp * S + a);
            for (uint32_t i = 0; i < words; ++i) p64[i] ^= s64[i];
        }
    }

    // 4. Write the written stripes' span plus the parity span, all at once.
    batch.reset(dirtyStripes + 1);
    for (int dp = 0; dp < m_dataN; ++dp) {
        if (r->stripeDirty[dp] > 0)
            submit(raid5DiskMap(r->row, dp, N).actualDisk,
                   {true, rowOff + a, r->data + (size_t)dp * S + a, spanLen, &batch});
    }
    submit(parityDisk, {true, rowOff + a, parity + a, spanLen, &batch});
    if (batch.wait())
        return FlushResult::Ok;
    // The parity covers every stripe written, so a single member that failed
    // the write is simply reconstructed from it from now on.
    return failMembers(batch) == FlushResult::Retry ? FlushResult::Ok : FlushResult::Fatal;
}

bool BackendRaid::flushRow(Row *r, uint8_t *temp, uint8_t *parity, JobBatch &batch)
{
    // Data and parity of the row on disk must agree for degraded reads and the
    // rebuild; they take this lock too.
    QMutexLocker rl(&rowLock(r->row));
    for (int attempt = 0; attempt <= kMaxMembers; ++attempt) {
        const int missing = missingMember();
        if (missing == -2) return false;
        FlushResult res = (missing < 0) ? flushRowNormal(r, temp, parity, batch)
                                        : flushRowDegraded(r, missing, temp, parity, batch);
        if (res == FlushResult::Ok) return true;
        if (res == FlushResult::Fatal) return false;
        // Retry: a member failed a read; go again without it.
    }
    return false;
}

BackendRaid::FlushResult BackendRaid::failMembers(const JobBatch &batch)
{
    for (int i = 0; i < m_members.size(); ++i)
        if (batch.failedMask & (1u << i))
            markFailed(i, "I/O error");
    return missingMember() == -2 ? FlushResult::Fatal : FlushResult::Retry;
}

// Flush with one member missing (failed, or rebuilding and not yet readable).
// Reads the old contents of every readable member over the span, recovers
// the missing stripe from the parity, merges the dirty sectors, recomputes
// the parity and writes everything that has a writable member.
BackendRaid::FlushResult BackendRaid::flushRowDegraded(Row *r, int missing, uint8_t *temp,
                                                        uint8_t *parity, JobBatch &batch)
{
    const int      N = m_members.size();
    const uint32_t S = m_stripeSize;
    const uint64_t rowOff = r->row * S;
    const int parityDisk = raid5DiskMap(r->row, 0, N).parityDisk;

    uint32_t lo = m_stripeSectors, hi = 0;
    int dirtyStripes = 0;
    for (int dp = 0; dp < m_dataN; ++dp) {
        if (r->stripeDirty[dp] == 0) continue;
        ++dirtyStripes;
        const uint32_t base = (uint32_t)dp * m_stripeSectors;
        uint32_t s = 0;
        while (s < m_stripeSectors && !testBit(r->dirtyBits, base + s)) ++s;
        lo = std::min(lo, s);
        uint32_t e = m_stripeSectors;
        while (e > 0 && !testBit(r->dirtyBits, base + e - 1)) --e;
        hi = std::max(hi, e);
    }
    if (dirtyStripes == 0) return FlushResult::Ok;
    const uint32_t a = (lo * 512) / 4096 * 4096;
    const uint32_t b = std::min<uint32_t>(S, ((hi * 512) + 4095) / 4096 * 4096);
    const uint32_t spanLen = b - a;
    const uint32_t words = spanLen / 8;

    int missingDp = -1;
    for (int dp = 0; dp < m_dataN; ++dp)
        if (raid5DiskMap(r->row, dp, N).actualDisk == missing) missingDp = dp;

    // 1. Old contents of every readable member over the span.
    batch.reset(N - 1);
    for (int dp = 0; dp < m_dataN; ++dp) {
        const int disk = raid5DiskMap(r->row, dp, N).actualDisk;
        if (disk != missing)
            submit(disk, {false, rowOff + a, temp + (size_t)dp * S + a, spanLen, &batch});
    }
    if (parityDisk != missing)
        submit(parityDisk, {false, rowOff + a, parity + a, spanLen, &batch});
    if (!batch.wait())
        return failMembers(batch);

    // 2. The missing data stripe = parity XOR the other data stripes.
    if (missingDp >= 0) {
        uint64_t *m64 = reinterpret_cast<uint64_t *>(temp + (size_t)missingDp * S + a);
        memcpy(m64, parity + a, spanLen);
        for (int dp = 0; dp < m_dataN; ++dp) {
            if (dp == missingDp) continue;
            const uint64_t *s64 = reinterpret_cast<const uint64_t *>(temp + (size_t)dp * S + a);
            for (uint32_t i = 0; i < words; ++i) m64[i] ^= s64[i];
        }
    }

    // 3. Complete new data over the span: dirty sectors from the cache, the
    //    rest from the old contents.
    for (int dp = 0; dp < m_dataN; ++dp) {
        uint8_t       *dst = r->data + (size_t)dp * S;
        const uint8_t *src = temp + (size_t)dp * S;
        if (r->stripeDirty[dp] == 0) {
            memcpy(dst + a, src + a, spanLen);
            continue;
        }
        const uint32_t base = (uint32_t)dp * m_stripeSectors;
        for (uint32_t s = a / 512; s < b / 512; ++s)
            if (!testBit(r->dirtyBits, base + s))
                memcpy(dst + (size_t)s * 512, src + (size_t)s * 512, 512);
    }

    // 4. New parity.
    uint64_t *p64 = reinterpret_cast<uint64_t *>(parity + a);
    memset(parity + a, 0, spanLen);
    for (int dp = 0; dp < m_dataN; ++dp) {
        const uint64_t *s64 = reinterpret_cast<const uint64_t *>(r->data + (size_t)dp * S + a);
        for (uint32_t i = 0; i < words; ++i) p64[i] ^= s64[i];
    }

    // 5. Write the dirty stripes and the parity wherever there is a member to
    //    take them (a rebuilding member is written, a failed one is not).
    //    writable() is decided once per disk: a member may turn Failed at any
    //    moment (rebuild or a reader on another row), and counting and
    //    submitting against two separate checks would leave the batch
    //    waiting for a job that was never submitted.
    QVarLengthArray<int, 16> writeDisk(m_dataN);
    int writes = 0;
    for (int dp = 0; dp < m_dataN; ++dp) {
        const int disk = raid5DiskMap(r->row, dp, N).actualDisk;
        writeDisk[dp] = (r->stripeDirty[dp] > 0 && writable(disk)) ? disk : -1;
        if (writeDisk[dp] >= 0) ++writes;
    }
    const bool writeParity = writable(parityDisk);
    if (writeParity) ++writes;
    if (writes == 0) return FlushResult::Ok;
    batch.reset(writes);
    for (int dp = 0; dp < m_dataN; ++dp) {
        if (writeDisk[dp] >= 0)
            submit(writeDisk[dp], {true, rowOff + a, r->data + (size_t)dp * S + a, spanLen, &batch});
    }
    if (writeParity)
        submit(parityDisk, {true, rowOff + a, parity + a, spanLen, &batch});
    if (batch.wait())
        return FlushResult::Ok;
    return failMembers(batch) == FlushResult::Retry ? FlushResult::Ok : FlushResult::Fatal;
}

bool BackendRaid::drainCache()
{
    QMutexLocker l(&m_cacheMutex);

    // Every row cached now must reach the disks. Rows written after this
    // point are not waited for (incarnation tells a reused slot apart).
    std::vector<std::pair<Row *, uint64_t>> pending;
    for (Row *r : m_rowMap) {
        if (r->state == RowState::Filling)
            queueRowLocked(r);
        if (r->state == RowState::Queued || r->state == RowState::Flushing)
            pending.emplace_back(r, r->incarnation);
    }
    for (auto &p : pending) {
        while (p.first->incarnation == p.second
               && (p.first->state == RowState::Queued || p.first->state == RowState::Flushing)
               && !m_stopping)
            m_doneCond.wait(&m_cacheMutex);
    }
    return !m_flushFailed;
}

// ── RAID 5 write: only a copy into the row cache ─────────────────────────────

int64_t BackendRaid::writeRaid5(uint64_t offset, const uint8_t *buf, uint32_t len)
{
    if ((offset | len) & 511) return -1;   // sector granularity (LunManager guarantees it)

    const uint32_t S = m_stripeSize;
    QMutexLocker l(&m_cacheMutex);
    uint32_t pos = 0;
    while (pos < len) {
        uint64_t absOff   = offset + pos;
        uint64_t stripeNo = absOff / S;
        uint32_t intra    = (uint32_t)(absOff % S);
        uint64_t row      = stripeNo / m_dataN;
        int      dataPos  = (int)(stripeNo % m_dataN);
        uint32_t chunk    = std::min(S - intra, len - pos);

        Row *r = acquireRowLocked(row);
        if (!r) return -1;

        const size_t byteInRow = (size_t)dataPos * S + intra;
        memcpy(r->data + byteInRow, buf + pos, chunk);

        const uint32_t first = (uint32_t)(byteInRow / 512);
        const uint32_t count = chunk / 512;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t b = first + i;
            uint64_t &w = r->dirtyBits[b >> 6];
            const uint64_t m = 1ULL << (b & 63);
            if (!(w & m)) {
                w |= m;
                ++r->stripeDirty[dataPos];
                ++r->dirtySectors;
            }
        }
        r->lastTouch = m_clock.elapsed();
        if (r->dirtySectors == m_rowSectors)
            queueRowLocked(r);   // full row: written without any reads

        pos += chunk;
    }
    return (int64_t)len;
}

// ── RAID 5 read: cache first, disk for the rest ──────────────────────────────

int64_t BackendRaid::readRaid5(uint64_t offset, uint8_t *buf, uint32_t len)
{
    if ((offset | len) & 511) return -1;

    const int      N = m_members.size();
    const uint32_t S = m_stripeSize;

    // One piece per stripe the request touches.
    struct Piece {
        uint64_t row;
        int      disk;
        uint32_t intra;      // offset inside the stripe
        uint32_t len;
        uint32_t pos;        // offset in buf
        uint32_t cached;     // sectors taken from the cache
        size_t   tmpOff;     // its member data in the temp buffer (if queued)
        bool     queued;     // part of a member read job
    };
    QVarLengthArray<Piece, 32> pieces;
    // One bit per sector of the request: taken from the cache.
    QVarLengthArray<uint64_t, 64> cachedMask((int)((len / 512 + 63) / 64));
    std::fill(cachedMask.begin(), cachedMask.end(), 0);

    // 1. Copy the sectors that are dirty in the cache (newest data). Done for
    //    the whole request before any member read: a sector that is not dirty
    //    now is current on disk for every write acknowledged so far (rule 2),
    //    and reading it later can only return the same or newer data.
    {
        QMutexLocker l(&m_cacheMutex);
        uint32_t pos = 0;
        while (pos < len) {
            const uint64_t absOff   = offset + pos;
            const uint64_t stripeNo = absOff / S;
            const uint32_t intra    = (uint32_t)(absOff % S);
            const uint64_t row      = stripeNo / m_dataN;
            const int      dataPos  = (int)(stripeNo % m_dataN);
            const uint32_t chunk    = std::min(S - intra, len - pos);
            const uint32_t count    = chunk / 512;
            const size_t   byteInRow = (size_t)dataPos * S + intra;
            const uint32_t firstBit  = (uint32_t)(byteInRow / 512);
            const uint32_t firstSec  = pos / 512;

            Piece p{row, raid5DiskMap(row, dataPos, N).actualDisk, intra, chunk, pos, 0, 0, false};
            auto it = m_rowMap.constFind(row);
            if (it != m_rowMap.constEnd()) {
                const Row *r = it.value();
                for (uint32_t i = 0; i < count; ++i) {
                    if (testBit(r->dirtyBits, firstBit + i)) {
                        memcpy(buf + pos + (size_t)i * 512,
                               r->data + byteInRow + (size_t)i * 512, 512);
                        cachedMask[(firstSec + i) >> 6] |= 1ULL << ((firstSec + i) & 63);
                        ++p.cached;
                    }
                }
            }
            pieces.append(p);
            pos += chunk;
        }
    }

    // 2. Everything else is current on disk. Member reads are planned per
    //    member: pieces that follow each other on a member (consecutive rows)
    //    become one read. Each read starts 4 KB-aligned in the temp buffer:
    //    members may use direct I/O, which rejects unaligned buffers.
    //    readable() is sampled once per member, so planning and the later
    //    "was it read?" test agree.
    struct ReadJob { int disk; uint64_t off; uint32_t len; size_t tmpOff; };
    QVarLengthArray<ReadJob, 32> jobs;
    uint32_t readableMask = 0;
    for (int d = 0; d < N; ++d)
        if (readable(d)) readableMask |= 1u << d;
    size_t tmpSize = 0;
    for (int d = 0; d < N; ++d) {
        if (!(readableMask & (1u << d))) continue;
        for (Piece &p : pieces) {
            if (p.disk != d || p.cached == p.len / 512) continue;
            const uint64_t off = p.row * S + p.intra;
            if (!jobs.isEmpty() && jobs.last().disk == d
                    && jobs.last().off + jobs.last().len == off
                    && jobs.last().len + p.len <= kMaxMergedRead) {
                p.tmpOff = jobs.last().tmpOff + jobs.last().len;
                jobs.last().len += p.len;
            } else {
                p.tmpOff = (tmpSize + ALIGN - 1) / ALIGN * ALIGN;
                jobs.append({d, off, p.len, p.tmpOff});
            }
            tmpSize = p.tmpOff + p.len;
            p.queued = true;
        }
    }

    struct TempBuf {
        uint8_t *p = nullptr;
        size_t   size = 0;
        ~TempBuf() { alignedFree(p); }
        bool reserve(size_t n) {
            if (size >= n) return true;
            alignedFree(p);
            p = alignedAlloc(n);
            size = p ? n : 0;
            return p != nullptr;
        }
    };
    // Small reads reuse a per-thread buffer; a large one is freed on return.
    thread_local TempBuf keep;
    TempBuf big;
    uint8_t *tmp = nullptr;
    if (tmpSize > 0) {
        TempBuf &t = (tmpSize <= kReadTempKeep) ? keep : big;
        if (!t.reserve(tmpSize)) return -1;
        tmp = t.p;
    }

    // 3. Read: one job inline, several through the members' read queues so
    //    all members work at once.
    uint32_t failedMask = 0;
    if (jobs.size() == 1) {
        const ReadJob &j = jobs[0];
        if (m_members[j.disk]->read(j.off, tmp + j.tmpOff, j.len) != (int64_t)j.len)
            failedMask |= 1u << j.disk;
    } else if (jobs.size() > 1) {
        JobBatch batch;
        batch.reset(jobs.size());
        for (const ReadJob &j : jobs)
            submitTo(m_readQueues, j.disk, {false, j.off, tmp + j.tmpOff, j.len, &batch});
        batch.wait();
        failedMask = batch.failedMask;
    }
    for (int d = 0; d < N; ++d)
        if ((failedMask & (1u << d)) && !markFailed(d, "read error"))
            return -1;

    // 4. Assemble. A piece on a member that cannot be read (failed,
    //    rebuilding, or it just failed the read) is rebuilt from the others.
    TempBuf rec, scratch;
    for (const Piece &p : pieces) {
        const uint32_t count = p.len / 512;
        if (p.cached == count) continue;
        const uint8_t *src;
        if (p.queued && !(failedMask & (1u << p.disk))) {
            src = tmp + p.tmpOff;
        } else {
            if (!rec.reserve(S) || !scratch.reserve(S)) return -1;
            QMutexLocker rl(&rowLock(p.row));
            if (!reconstructRange(p.row, p.disk, p.intra, p.len, rec.p, scratch.p))
                return -1;
            src = rec.p;
        }
        if (p.cached == 0) {
            memcpy(buf + p.pos, src, p.len);
        } else {
            const uint32_t firstSec = p.pos / 512;
            for (uint32_t i = 0; i < count; ++i)
                if (!((cachedMask[(firstSec + i) >> 6] >> ((firstSec + i) & 63)) & 1))
                    memcpy(buf + p.pos + (size_t)i * 512, src + (size_t)i * 512, 512);
        }
    }
    return (int64_t)len;
}

// ── member health ────────────────────────────────────────────────────────────

int BackendRaid::missingMember() const
{
    int missing = -1;
    for (int i = 0; i < m_members.size(); ++i) {
        if (readable(i)) continue;
        if (missing != -1) return -2;
        missing = i;
    }
    return missing;
}

bool BackendRaid::usable() const
{
    switch (m_level) {
    case RaidLevel::Raid1:
        for (int i = 0; i < m_members.size(); ++i)
            if (readable(i)) return true;
        return false;
    case RaidLevel::Raid5:
        return missingMember() != -2;
    default:
        for (int i = 0; i < m_members.size(); ++i)
            if (!readable(i)) return false;
        return true;
    }
}

bool BackendRaid::markFailed(int i, const char *why)
{
    const int prev = m_state[i].exchange(MemberFailed);
    const bool ok = usable();
    if (prev != MemberFailed) {
        qWarning().noquote() << QString("BackendRaid: %1 member %2 (%3) failed: %4 — %5")
            .arg(typeName()).arg(i).arg(m_members[i]->path(), QString::fromLatin1(why),
                 ok ? QStringLiteral("array continues degraded")
                    : QStringLiteral("too many members lost, array stops"));
        // Persist at once: the member holds stale data from now on and must
        // not be used as Active on the next start.
        if (m_failedCb)
            m_failedCb(i);
    }
    return ok;
}

uint64_t BackendRaid::probeMemberSize(int i)
{
    IBackend *m = m_members[i].data();
    if (m->isOpen())
        return m->size();
    if (m->size() > 0)            // e.g. a slice with an explicit length
        return m->size();
    // Failed and not opened: open read-only, without touching the disk's
    // online state, only to learn its size.
    uint64_t s = 0;
    if (m->open(true, false)) {
        s = m->size();
        m->close();
    }
    if (s == 0)
        qWarning() << "BackendRaid: size of failed member" << i << m->path()
                   << "is unknown; the array size is taken from the other members";
    return s;
}

std::vector<int> BackendRaid::memberStates() const
{
    std::vector<int> s;
    for (int i = 0; i < m_members.size(); ++i)
        s.push_back(m_state[i].load());
    return s;
}

int BackendRaid::rebuildPercent() const
{
    bool rebuilding = false;
    for (int i = 0; i < m_members.size(); ++i)
        if (m_state[i].load() == MemberRebuilding) rebuilding = true;
    const uint64_t total = m_rebuildTotal.load();
    if (!rebuilding || !m_open) return -1;
    if (total == 0) return 0;
    return (int)(m_rebuildDone.load() * 100 / total);
}

bool BackendRaid::reconstructRange(uint64_t row, int missing, uint32_t intra, uint32_t len,
                                   uint8_t *out, uint8_t *scratch)
{
    const int N = m_members.size();
    const uint64_t off = row * m_stripeSize + intra;
    const uint32_t words = len / 8;
    uint64_t *o64 = reinterpret_cast<uint64_t *>(out);
    const uint64_t *s64 = reinterpret_cast<const uint64_t *>(scratch);
    memset(out, 0, len);
    for (int d = 0; d < N; ++d) {
        if (d == missing) continue;
        if (!readable(d)) return false;               // a second member is missing
        if (m_members[d]->read(off, scratch, len) != (int64_t)len) {
            markFailed(d, "read error");
            return false;
        }
        for (uint32_t i = 0; i < words; ++i) o64[i] ^= s64[i];
    }
    return true;
}

// ── rebuild ──────────────────────────────────────────────────────────────────

void BackendRaid::startRebuild()
{
    m_rebuildStop = false;
    m_rebuildDone = 0;
    m_rebuildTotal = 0;
    if (m_readOnly) return;
    int target = -1;
    for (int i = 0; i < m_members.size() && target < 0; ++i)
        if (m_state[i] == MemberRebuilding) target = i;
    if (target < 0) return;
    if (m_level == RaidLevel::Raid1)
        m_rebuildThread = std::thread(&BackendRaid::runRebuildRaid1, this, target);
    else if (m_level == RaidLevel::Raid5)
        m_rebuildThread = std::thread(&BackendRaid::runRebuildRaid5, this, target);
}

void BackendRaid::stopRebuild()
{
    m_rebuildStop = true;
    if (m_rebuildThread.joinable())
        m_rebuildThread.join();
}

void BackendRaid::runRebuildRaid1(int target)
{
    const uint32_t kChunk = 1u << 20;
    std::vector<uint8_t> buf(kChunk);

    while (target >= 0 && !m_rebuildStop) {
        qWarning() << "BackendRaid: RAID-1 rebuild of member" << target << "started";
        m_rebuildTotal = m_totalSize;
        m_rebuildDone = 0;
        bool ok = true;
        // The mirrors other than the target that could serve as source. If
        // there is exactly one and it served every chunk, the target is an
        // exact copy of the only trusted mirror and the resync debt is paid.
        int activeAtStart = 0;
        for (int i = 0; i < m_members.size(); ++i)
            if (i != target && m_state[i] == MemberActive) ++activeAtStart;
        int sourceUsed = -1;
        bool singleSource = true;
        for (uint64_t off = 0; off < m_totalSize && !m_rebuildStop; ) {
            QReadLocker rl(&m_lock);
            if (!m_open || m_state[target] != MemberRebuilding) { ok = false; break; }
            const uint32_t n = (uint32_t)std::min<uint64_t>(kChunk, m_totalSize - off);
            // No write may land between this read and write of the chunk.
            QWriteLocker ml(&m_mirrorLock);
            bool haveData = false;
            for (int i = 0; i < m_members.size() && !haveData; ++i) {
                if (!readable(i)) continue;
                if (m_members[i]->read(off, buf.data(), n) == (int64_t)n) {
                    haveData = true;
                    if (sourceUsed < 0) sourceUsed = i;
                    else if (sourceUsed != i) singleSource = false;
                } else {
                    markFailed(i, "read error during rebuild");
                }
            }
            if (!haveData) { ok = false; break; }
            if (m_members[target]->write(off, buf.data(), n) != (int64_t)n) {
                markFailed(target, "write error during rebuild");
                ok = false;
                break;
            }
            off += n;
            m_rebuildDone = off;
        }
        if (m_rebuildStop) return;
        if (ok && m_members[target]->flush()) {
            int expected = MemberRebuilding;
            if (m_state[target].compare_exchange_strong(expected, MemberActive)) {
                qWarning() << "BackendRaid: RAID-1 rebuild of member" << target << "complete";
                // Only the target was compared-by-copy with one source. With
                // two or more other Active mirrors an unclean stop may have left
                // them different from each other: keep the resync owed.
                // The source must also still be healthy, and no chunk may have
                // come from another mirror after a source switch.
                const bool onlySource = activeAtStart <= 1 && singleSource && sourceUsed >= 0
                                        && m_state[sourceUsed] == MemberActive;
                if (onlySource)
                    finishConsistent();   // every mirror was copied from the only healthy one
                else
                    qWarning() << "BackendRaid: RAID-1 rebuild done, but several other mirrors "
                                  "were never compared: resync stays owed";
            }
        } else if (m_state[target] == MemberRebuilding) {
            markFailed(target, "rebuild failed");
        }
        target = -1;
        for (int i = 0; i < m_members.size() && target < 0; ++i)
            if (m_state[i] == MemberRebuilding) target = i;
    }
}

void BackendRaid::runRebuildRaid5(int target)
{
    const int      N = m_members.size();
    const uint32_t S = m_stripeSize;
    const uint64_t rows = m_totalSize / ((uint64_t)S * m_dataN);
    // Several rows per step (1 MB per member, at most 16 rows: their row
    // locks are then distinct slots).
    const uint32_t group = std::max<uint32_t>(1, std::min<uint32_t>(16, (1u << 20) / S));
    uint8_t *bufs = alignedAlloc((size_t)N * group * S);
    uint8_t *acc  = alignedAlloc((size_t)group * S);
    JobBatch batch;
    bool ok = bufs && acc;

    qWarning() << "BackendRaid: RAID-5 rebuild of member" << target << "started," << rows << "rows";
    m_rebuildTotal = rows;
    m_rebuildDone = 0;
    uint64_t row = 0;
    while (ok && row < rows && !m_rebuildStop) {
        QReadLocker rl(&m_lock);
        if (!m_open || m_state[target] != MemberRebuilding) { ok = false; break; }
        const uint32_t g = (uint32_t)std::min<uint64_t>(group, rows - row);
        const uint32_t len = g * S;

        std::vector<std::unique_ptr<QMutexLocker>> locks;
        for (uint32_t k = 0; k < g; ++k)
            locks.emplace_back(new QMutexLocker(&rowLock(row + k)));

        // The target's stripes (data or parity) = XOR of the other members.
        for (int d = 0; d < N; ++d)
            if (d != target && !readable(d)) ok = false;   // second member missing
        if (!ok) break;
        batch.reset(N - 1);
        for (int d = 0; d < N; ++d)
            if (d != target)
                submit(d, {false, row * S, bufs + (size_t)d * group * S, len, &batch});
        if (!batch.wait()) { failMembers(batch); ok = false; break; }

        memset(acc, 0, len);
        uint64_t *a64 = reinterpret_cast<uint64_t *>(acc);
        for (int d = 0; d < N; ++d) {
            if (d == target) continue;
            const uint64_t *s64 = reinterpret_cast<const uint64_t *>(bufs + (size_t)d * group * S);
            for (uint32_t i = 0; i < len / 8; ++i) a64[i] ^= s64[i];
        }
        batch.reset(1);
        submit(target, {true, row * S, acc, len, &batch});
        if (!batch.wait()) { markFailed(target, "write error during rebuild"); ok = false; break; }

        row += g;
        m_rebuildDone = row;
    }
    alignedFree(bufs);
    alignedFree(acc);
    if (m_rebuildStop) return;

    if (ok && row >= rows && m_members[target]->flush()) {
        int expected = MemberRebuilding;
        if (m_state[target].compare_exchange_strong(expected, MemberActive)) {
            qWarning() << "BackendRaid: RAID-5 rebuild of member" << target << "complete";
            // The member was recomputed from the others on every row, so
            // data and parity agree again (also after an unclean stop).
            finishConsistent();
        }
    } else if (m_state[target] == MemberRebuilding) {
        markFailed(target, "rebuild failed");
    }
}

// ── unclean-stop tracking and resync ─────────────────────────────────────────

// Every write passes here first. The first one after open stores the "dirty"
// flag (synchronously) before it goes anywhere: a crash later on then leaves
// the flag set, and the next open resynchronises. Later writes only read an
// atomic. m_wrote is set before m_dirtyOnDisk is looked at; finishConsistent()
// does the opposite, under m_dirtyMutex: it first drops m_dirtyOnDisk, then
// looks at m_wrote. Either it sees the write (and keeps the flag), or the
// write sees the flag as cleared, waits for the mutex and stores it again.
void BackendRaid::noteWrite()
{
    if (!stateTracked())
        return;
    m_wrote.store(true);
    if (m_dirtyOnDisk.load())
        return;
    QMutexLocker l(&m_dirtyMutex);
    if (m_dirtyOnDisk.load())
        return;
    if (!m_stateSet(true))
        qWarning() << "BackendRaid: could not store the unclean-stop flag; a crash "
                      "now would leave parity / mirrors unverified at the next start";
    m_dirtyOnDisk = true;   // do not retry on every write either way
}

// Data and redundancy agree again (resync finished, or a rebuild recomputed a
// member). The flag is cleared right away only if nothing was written since
// open; otherwise it stays until the clean close.
void BackendRaid::finishConsistent()
{
    QMutexLocker l(&m_dirtyMutex);
    m_needResync = false;
    if (!m_dirtyOnDisk.load() || !m_stateSet)
        return;
    // Drop the in-memory flag first so a concurrent noteWrite() cannot skip
    // storing it while the (slow) clean state is being written.
    m_dirtyOnDisk = false;
    if (m_wrote.load() || !m_stateSet(false))
        m_dirtyOnDisk = true;   // written since open, or could not clear: keep it
}

// Resync wrote through the members without flushing: make those writes
// durable before the flag may be cleared. A member that cannot flush is failed.
bool BackendRaid::flushMembersWritable()
{
    QReadLocker rl(&m_lock);
    if (!m_open) return false;
    bool ok = true;
    for (int i = 0; i < m_members.size(); ++i) {
        if (!m_members[i]->isOpen() || !writable(i)) continue;
        if (!m_members[i]->flush()) {
            markFailed(i, "flush failed after resync");
            ok = false;
        }
    }
    return ok;
}

int BackendRaid::resyncPercent() const
{
    if (!m_resyncRunning.load() || !m_open) return -1;
    const uint64_t total = m_resyncTotal.load();
    if (total == 0) return 0;
    return (int)(m_resyncDone.load() * 100 / total);
}

void BackendRaid::startResync()
{
    if (!m_resyncActive || m_readOnly) return;
    m_resyncRunning = true;
    if (m_level == RaidLevel::Raid1)
        m_resyncThread = std::thread(&BackendRaid::runResyncRaid1, this);
    else
        m_resyncThread = std::thread(&BackendRaid::runResyncRaid5, this);
}

void BackendRaid::stopResync()
{
    m_resyncStop = true;
    if (m_resyncThread.joinable())
        m_resyncThread.join();
}

// RAID 1: the first mirror is the reference (reads are served from it), the
// others are made equal to it. A 1 MB chunk is compared and fixed with no
// write to that region in between (its range lock; other regions stay writable).
void BackendRaid::runResyncRaid1()
{
    const uint32_t kChunk = 1u << 20;
    std::vector<uint8_t> ref(kChunk), other(kChunk);
    m_resyncTotal = m_totalSize;
    m_resyncDone = 0;
    qWarning() << "BackendRaid: RAID-1 resync started";

    bool ok = true;
    uint64_t fixedChunks = 0;
    for (uint64_t off = 0; off < m_totalSize && !m_resyncStop; ) {
        QReadLocker rl(&m_lock);
        if (!m_open) { ok = false; break; }
        const uint32_t n = (uint32_t)std::min<uint64_t>(kChunk, m_totalSize - off);
        // Same order as writeRaid1: shared m_mirrorLock, then the region's
        // range lock (off is 1 MB aligned, so one region). Writes elsewhere go on.
        QReadLocker ml(&m_mirrorLock);
        QMutexLocker rangeLock(&m_mirrorRangeLocks[(off >> 20) % kMirrorRangeLocks]);

        int first = -1;
        for (int i = 0; i < m_members.size() && first < 0; ++i)
            if (readable(i)) first = i;
        if (first < 0) { ok = false; break; }
        if (m_members[first]->read(off, ref.data(), n) != (int64_t)n) {
            markFailed(first, "read error during resync");
            ok = false;
            break;
        }
        bool fixed = false;
        for (int i = first + 1; i < m_members.size(); ++i) {
            if (!readable(i)) continue;
            if (m_members[i]->read(off, other.data(), n) != (int64_t)n) {
                markFailed(i, "read error during resync");
                ok = false;
                break;
            }
            if (memcmp(ref.data(), other.data(), n) == 0) continue;
            if (m_members[i]->write(off, ref.data(), n) != (int64_t)n) {
                markFailed(i, "write error during resync");
                ok = false;
                break;
            }
            fixed = true;
        }
        if (!ok) break;
        if (fixed) ++fixedChunks;
        off += n;
        m_resyncDone = off;
    }

    m_resyncRunning = false;
    if (m_resyncStop) return;   // closing: the flag stays set
    if (ok) {
        if (!flushMembersWritable()) {
            qWarning() << "BackendRaid: RAID-1 resync aborted: member flush failed";
            return;
        }
        qWarning() << "BackendRaid: RAID-1 resync complete," << fixedChunks << "MB corrected";
        m_resyncActive = false;
        finishConsistent();
    } else {
        qWarning() << "BackendRaid: RAID-1 resync aborted";
    }
}

// RAID 5: the parity of every row is recomputed from the data stripes and
// rewritten where it differs. (A torn write leaves data and parity of a row
// from different versions; the data on disk is taken as it is.) Rows are
// locked like in a flush, so a cache flush never runs in the middle.
void BackendRaid::runResyncRaid5()
{
    const int      N = m_members.size();
    const uint32_t S = m_stripeSize;
    const uint64_t rows = m_totalSize / ((uint64_t)S * m_dataN);
    const uint32_t group = std::max<uint32_t>(1, std::min<uint32_t>(16, (1u << 20) / S));
    uint8_t *bufs = alignedAlloc((size_t)N * group * S);
    uint8_t *acc  = alignedAlloc((size_t)group * S);
    JobBatch batch;
    bool ok = bufs && acc;

    qWarning() << "BackendRaid: RAID-5 resync started," << rows << "rows";
    m_resyncTotal = rows;
    m_resyncDone = 0;
    m_resyncRows = 0;
    uint64_t row = 0, fixedRows = 0;
    while (ok && row < rows && !m_resyncStop) {
        QReadLocker rl(&m_lock);
        if (!m_open) { ok = false; break; }
        const uint32_t g = (uint32_t)std::min<uint64_t>(group, rows - row);
        const uint32_t len = g * S;

        std::vector<std::unique_ptr<QMutexLocker>> locks;
        for (uint32_t k = 0; k < g; ++k)
            locks.emplace_back(new QMutexLocker(&rowLock(row + k)));

        for (int d = 0; d < N; ++d)
            if (!readable(d)) ok = false;   // a member was lost meanwhile
        if (!ok) break;

        batch.reset(N);
        for (int d = 0; d < N; ++d)
            submitTo(m_readQueues, d, {false, row * S, bufs + (size_t)d * group * S, len, &batch});
        if (!batch.wait()) { failMembers(batch); ok = false; break; }

        struct Fix { int disk; uint32_t k; };
        QVarLengthArray<Fix, 16> fixes;
        for (uint32_t k = 0; k < g; ++k) {
            const int pd = raid5DiskMap(row + k, 0, N).parityDisk;
            uint64_t *a64 = reinterpret_cast<uint64_t *>(acc + (size_t)k * S);
            memset(a64, 0, S);
            for (int d = 0; d < N; ++d) {
                if (d == pd) continue;
                const uint64_t *s64 = reinterpret_cast<const uint64_t *>(
                    bufs + (size_t)d * group * S + (size_t)k * S);
                for (uint32_t i = 0; i < S / 8; ++i) a64[i] ^= s64[i];
            }
            if (memcmp(acc + (size_t)k * S, bufs + (size_t)pd * group * S + (size_t)k * S, S) != 0)
                fixes.append({pd, k});
        }
        if (!fixes.isEmpty()) {
            batch.reset(fixes.size());
            for (const Fix &f : fixes)
                submit(f.disk, {true, (row + f.k) * S, acc + (size_t)f.k * S, S, &batch});
            if (!batch.wait()) { failMembers(batch); ok = false; break; }
            fixedRows += fixes.size();
        }
        row += g;
        m_resyncRows = row;   // flushes may use read-modify-write below this row
        m_resyncDone = row;
    }
    alignedFree(bufs);
    alignedFree(acc);

    m_resyncRunning = false;
    if (m_resyncStop) return;   // closing: the flag stays set
    if (ok && row >= rows) {
        if (!flushMembersWritable()) {
            qWarning() << "BackendRaid: RAID-5 resync aborted: member flush failed";
            return;
        }
        qWarning() << "BackendRaid: RAID-5 resync complete," << fixedRows << "rows corrected";
        m_resyncActive = false;
        finishConsistent();
    } else {
        // m_resyncActive stays set: rows beyond the reached one keep being
        // flushed by reconstruct, never by read-modify-write.
        qWarning() << "BackendRaid: RAID-5 resync aborted at row" << row;
    }
}