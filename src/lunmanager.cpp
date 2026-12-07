#include "lunmanager.h"
#include "backend_physical.h"
#include "backend_file.h"
#include "backend_vhdx.h"
#include "backend_raid.h"
#include "raidstate.h"
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QHash>
#include <QMutex>
#include <QThread>
#include <QWaitCondition>
#include <QWeakPointer>
#include <memory>

// Thin wrapper that exposes a slice [offsetBytes, offsetBytes+lengthBytes) of
// an inner backend. Used to apply per-member offset/length for RAID members.
class BackendSlice : public IBackend {
public:
    BackendSlice(QSharedPointer<IBackend> inner, uint64_t offsetBytes, uint64_t lengthBytes)
        : m_inner(std::move(inner)), m_offset(offsetBytes), m_length(lengthBytes) {}

    bool open(bool readOnly, bool takeOffline = true) override {
        if (!m_inner->open(readOnly, takeOffline))
            return false;
        // The window must lie inside the member, or RAID would read and
        // write past its end.
        uint64_t innerSize = m_inner->size();
        const uint32_t ss = m_inner->sectorSize();
        if (ss > 0 && (m_offset % ss != 0 || m_length % ss != 0)) {
            qWarning() << "BackendSlice: offset" << m_offset << "/ length" << m_length
                       << "not aligned to the" << ss << "byte sectors of" << m_inner->path();
            m_inner->close();
            return false;
        }
        if (m_offset >= innerSize || m_length > innerSize - m_offset) {
            qWarning() << "BackendSlice: offset" << m_offset << "+ length" << m_length
                       << "exceeds member size" << innerSize << "for" << m_inner->path();
            m_inner->close();
            return false;
        }
        return true;
    }
    void close() override { m_inner->close(); }
    bool isOpen() const override { return m_inner->isOpen(); }
    uint64_t size() const override {
        if (m_length > 0) return m_length;
        uint64_t s = m_inner->size();
        return s > m_offset ? s - m_offset : 0;
    }
    uint32_t sectorSize() const override { return m_inner->sectorSize(); }
    int64_t read(uint64_t offset, uint8_t *buf, uint32_t len) override {
        return m_inner->read(m_offset + offset, buf, len);
    }
    int64_t write(uint64_t offset, const uint8_t *buf, uint32_t len) override {
        return m_inner->write(m_offset + offset, buf, len);
    }
    bool flush() override { return m_inner->flush(); }
    QString typeName() const override { return m_inner->typeName(); }
    QString path() const override { return m_inner->path(); }
    void setDirectIO(bool enabled) override { m_inner->setDirectIO(enabled); }
    void setWriteThrough(bool enabled) override { m_inner->setWriteThrough(enabled); }

private:
    QSharedPointer<IBackend> m_inner;
    uint64_t m_offset;
    uint64_t m_length;
};

// Offset and length must be whole sectors of the source: on a 4Kn disk a
// 512-aligned window would make every I/O fail.
static bool sectorAligned(const LunConfig &cfg, uint64_t lengthBytes, const IBackend &b,
                          QString &errorMsg)
{
    const uint32_t ss = b.sectorSize();
    if (ss == 0 || (cfg.offsetBytes % ss == 0 && lengthBytes % ss == 0))
        return true;
    errorMsg = QString("LUN %1: Offset and length must be multiples of the source's "
                       "%2-byte sector size").arg(cfg.lunId).arg(ss);
    return false;
}

LunManager::LunManager() {}

LunManager::~LunManager()
{
    closeAll();
}

namespace {
// Tells reopenSequential() when an old backend is really gone. QWeakPointer
// reports null as soon as the strong count hits 0, before the deleter (and so
// the backend's close()) has run, so it cannot be used to wait for the close.
struct DeleteSignal {
    bool done = false;   // guarded by deleteMutex()
};
QMutex &deleteMutex() { static QMutex m; return m; }
QWaitCondition &deleteCond() { static QWaitCondition c; return c; }
QHash<const IBackend *, QSharedPointer<DeleteSignal>> &liveBackends()
{
    static QHash<const IBackend *, QSharedPointer<DeleteSignal>> h;
    return h;
}

// Owns `raw` with a deleter that runs the destructor (which closes the
// backend) and then signals the waiter.
QSharedPointer<IBackend> trackedBackend(IBackend *raw)
{
    auto sig = QSharedPointer<DeleteSignal>::create();
    {
        QMutexLocker l(&deleteMutex());
        liveBackends().insert(raw, sig);
    }
    return QSharedPointer<IBackend>(raw, [sig](IBackend *p) {
        {
            // Unregister first: the address may be reused right after delete.
            QMutexLocker l(&deleteMutex());
            liveBackends().remove(p);
        }
        delete p;
        {
            QMutexLocker l(&deleteMutex());
            sig->done = true;
        }
        deleteCond().wakeAll();
    });
}

QSharedPointer<DeleteSignal> deleteSignalOf(const IBackend *p)
{
    QMutexLocker l(&deleteMutex());
    return liveBackends().value(p);
}
}

QSharedPointer<IBackend> LunManager::createBackend(const LunConfig &config)
{
    switch (config.sourceType) {
    case LunSourceType::PhysicalDisk:
        return trackedBackend(new BackendPhysical(config.path));
    case LunSourceType::FileImage:
        return trackedBackend(new BackendFile(config.path));
    case LunSourceType::VhdxVhd:
        return trackedBackend(new BackendVhdx(config.path));
    case LunSourceType::Raid: {
        QList<QSharedPointer<IBackend>> members;
        for (const auto &mc : config.raidConfig.members) {
            QSharedPointer<IBackend> mb;
            switch (mc.sourceType) {
            case LunSourceType::PhysicalDisk: mb.reset(new BackendPhysical(mc.path)); break;
            case LunSourceType::FileImage:    mb.reset(new BackendFile(mc.path));     break;
            case LunSourceType::VhdxVhd:      mb.reset(new BackendVhdx(mc.path));    break;
            default: break;
            }
            if (mb && (mc.offsetBytes > 0 || mc.lengthBytes > 0))
                mb = QSharedPointer<IBackend>(new BackendSlice(mb, mc.offsetBytes, mc.lengthBytes));
            if (mb) members.append(mb);
        }
        auto *raid = new BackendRaid(config.raidConfig.level, config.raidConfig.stripeSize,
                                     members, config.raidConfig.layout);
        std::vector<int> states;
        for (const auto &mc : config.raidConfig.members)
            states.push_back(mc.rebuild ? IBackend::MemberRebuilding
                           : mc.failed  ? IBackend::MemberFailed
                                        : IBackend::MemberActive);
        raid->setInitialMemberStates(states);
        if (config.raidConfig.level == RaidLevel::Raid1 || config.raidConfig.level == RaidLevel::Raid5) {
            // Unclean-stop flag, keyed by what the array is made of (not by
            // target or LUN id, which can be renamed).
            QStringList parts;
            parts << QString("L%1 S%2 Y%3").arg((int)config.raidConfig.level)
                         .arg(config.raidConfig.stripeSize).arg((int)config.raidConfig.layout);
            for (const auto &mc : config.raidConfig.members)
                parts << QString("%1@%2+%3").arg(mc.path.toLower()).arg(mc.offsetBytes).arg(mc.lengthBytes);
            const QString key = parts.join('|');
            raid->setStateStore([key]() { return RaidState::isDirty(key); },
                                [key](bool dirty) { return RaidState::setDirty(key, dirty); });
        }
        if (m_memberFailedHandler) {
            // A copy of the handler: the backend may outlive this manager
            // (in-flight I/O holds a reference).
            MemberFailedHandler h = m_memberFailedHandler;
            const uint64_t lunId = config.lunId;
            raid->setMemberFailedCallback([h, lunId](int member) { h(lunId, member); });
        }
        return trackedBackend(raid);
    }
    }
    return nullptr;
}

bool LunManager::configureLuns(const QList<LunConfig> &luns, QString &errorMsg)
{
    QMutexLocker lock(&m_mutex);

    QSet<uint64_t> seenIds;
    for (const auto &cfg : luns) {
        if (seenIds.contains(cfg.lunId)) {
            errorMsg = QString("LUN %1: duplicate LUN ID").arg(cfg.lunId);
            return false;
        }
        seenIds.insert(cfg.lunId);

        // Validate alignment
        if (cfg.offsetBytes % 512 != 0) {
            errorMsg = QString("LUN %1: Offset must be 512-byte aligned").arg(cfg.lunId);
            return false;
        }
        if (cfg.lengthBytes % 512 != 0 && cfg.lengthBytes != 0) {
            errorMsg = QString("LUN %1: Length must be 512-byte aligned").arg(cfg.lunId);
            return false;
        }

        auto backend = createBackend(cfg);
        if (!backend) {
            errorMsg = QString("LUN %1: Failed to create backend").arg(cfg.lunId);
            return false;
        }

        if (!backend->open(cfg.readOnly, cfg.takeOffline)) {
            if (cfg.sourceType == LunSourceType::Raid)
                errorMsg = QString("LUN %1: Failed to open RAID array").arg(cfg.lunId);
            else
                errorMsg = QString("LUN %1: Failed to open '%2'").arg(cfg.lunId).arg(cfg.path);
            return false;
        }

        // Validate offset + length <= source size
        uint64_t srcSize = backend->size();
        if (cfg.offsetBytes >= srcSize) {
            errorMsg = QString("LUN %1: Offset(%2) >= Source size(%3)")
                       .arg(cfg.lunId).arg(cfg.offsetBytes).arg(srcSize);
            backend->close();
            return false;
        }
        uint64_t effLength = cfg.lengthBytes;
        if (effLength == 0) {
            effLength = srcSize - cfg.offsetBytes;
        }

        if (effLength > srcSize - cfg.offsetBytes) {   // overflow-safe offset+length > size
            errorMsg = QString("LUN %1: Offset(%2) + Length(%3) > Source size(%4)")
                       .arg(cfg.lunId).arg(cfg.offsetBytes).arg(effLength).arg(srcSize);
            backend->close();
            return false;
        }
        if (!sectorAligned(cfg, effLength, *backend, errorMsg)) {
            backend->close();
            return false;
        }

        LunRuntime rt;
        rt.config = cfg;
        rt.requested = cfg;
        if (rt.config.lengthBytes == 0)
            rt.config.lengthBytes = effLength;
        rt.backend = backend;
        rt.activeClients = 0;
        rt.generation = ++m_genCounter;

        m_luns[cfg.lunId] = rt;
    }

    return true;
}

void LunManager::closeAll()
{
    // Take the runtimes out under the lock; flush/close (slow on RAID 5)
    // run outside it so the mutex never covers backend I/O.
    QMap<uint64_t, LunRuntime> luns;
    {
        QMutexLocker lock(&m_mutex);
        luns.swap(m_luns);
        m_reservations.clear();
    }
    for (auto &rt : luns) {
        if (rt.backend && rt.backend->isOpen()) {
            if (!rt.backend->flush()) qWarning() << "LUN" << rt.config.lunId << "flush on close failed";
            rt.backend->close();
        }
    }
}

bool LunManager::hasLun(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    return m_luns.contains(lunId);
}

QSharedPointer<IBackend> LunManager::backend(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return {};
    return it.value().backend;
}

// Byte range of [lba, lba + blockCount) within a LUN, or false if it falls
// outside the LUN or does not fit a single backend call. Overflow-safe:
// lba near 2^64 used to wrap `lba * ss` and pass the bounds check.
static bool lunByteRange(const LunRuntime &rt, uint64_t lba, uint32_t blockCount,
                         uint64_t &byteOffset, uint32_t &byteLength)
{
    uint32_t ss = rt.backend->sectorSize();
    if (ss == 0) return false;
    uint64_t lunSectors = rt.config.lengthBytes / ss;
    if (lba > lunSectors || blockCount > lunSectors - lba)
        return false;
    uint64_t bytes = (uint64_t)blockCount * ss;
    if (bytes > UINT32_MAX)
        return false;
    byteOffset = rt.config.offsetBytes + lba * ss;
    byteLength = (uint32_t)bytes;
    return true;
}

// The caller sized its buffer with `callerSs`; a backend swapped in since
// (hot-reload) may have another sector size. NOT READY makes the initiator
// retry, and it then sees the capacity-changed UNIT ATTENTION.
static bool sectorSizeMatches(const LunRuntime &rt, uint64_t lunId, uint32_t callerSs)
{
    if (rt.backend->sectorSize() == callerSs) return true;
    qWarning() << "LUN" << lunId << "sector size changed during the command:"
               << callerSs << "->" << rt.backend->sectorSize();
    return false;
}

int64_t LunManager::readLun(uint64_t lunId, uint64_t lba, uint32_t blockCount, uint32_t sectorSize,
                            uint8_t *buffer)
{
    // Copy the shared pointer while holding the lock so the backend stays alive
    // even if applyConfig() replaces or removes this LUN during the I/O call.
    QSharedPointer<IBackend> backend;
    uint64_t byteOffset = 0;
    uint32_t byteLength = 0;

    {
        QMutexLocker lock(&m_mutex);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) return -1;

        auto &rt = it.value();
        if (!rt.backend) return kLunNotReady;   // being reopened by hot-reload
        if (!sectorSizeMatches(rt, lunId, sectorSize)) return kLunNotReady;
        if (!lunByteRange(rt, lba, blockCount, byteOffset, byteLength)) {
            qWarning() << "LUN" << lunId << "read out of bounds: LBA" << lba
                        << "blocks" << blockCount;
            return -1;
        }
        backend = rt.backend;
    }

    // A short read (e.g. past the end of an image file) is an error: the
    // initiator would otherwise get GOOD with part of the buffer missing.
    int64_t n = backend->read(byteOffset, buffer, byteLength);
    if (n >= 0 && n != (int64_t)byteLength) {
        qWarning() << "LUN" << lunId << "short read:" << n << "of" << byteLength << "bytes";
        return -1;
    }
    return n;
}

int64_t LunManager::writeLun(uint64_t lunId, uint64_t lba, uint32_t blockCount, uint32_t sectorSize,
                             const uint8_t *buffer, bool fua)
{
    QSharedPointer<IBackend> backend;
    uint64_t byteOffset = 0;
    uint32_t byteLength = 0;

    {
        QMutexLocker lock(&m_mutex);
        auto it = m_luns.find(lunId);
        if (it == m_luns.end()) return -1;

        auto &rt = it.value();
        if (rt.config.readOnly) return -1;
        if (!rt.backend) return kLunNotReady;   // being reopened by hot-reload
        if (!sectorSizeMatches(rt, lunId, sectorSize)) return kLunNotReady;

        if (!lunByteRange(rt, lba, blockCount, byteOffset, byteLength)) {
            qWarning() << "LUN" << lunId << "write out of bounds: LBA" << lba
                        << "blocks" << blockCount;
            return -1;
        }
        backend = rt.backend;
    }

    int64_t n = backend->write(byteOffset, buffer, byteLength);
    if (n >= 0 && n != (int64_t)byteLength) {
        qWarning() << "LUN" << lunId << "short write:" << n << "of" << byteLength << "bytes";
        return -1;
    }
    if (n >= 0 && fua && !backend->flush()) {
        qWarning() << "LUN" << lunId << "FUA flush failed";
        return -1;
    }
    return n;
}

uint64_t LunManager::lunSizeBytes(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return 0;
    return it.value().config.lengthBytes;
}

uint64_t LunManager::lunSizeSectors(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return 0;
    uint32_t ss = it.value().backend ? it.value().backend->sectorSize() : 512;
    return ss ? it.value().config.lengthBytes / ss : 0;
}

uint32_t LunManager::lunSectorSize(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end() || !it.value().backend) return 512;
    return it.value().backend->sectorSize();
}

bool LunManager::isLunReadOnly(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return true;
    return it.value().config.readOnly;
}

QString LunManager::lunSerialNumber(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return QString();
    return it.value().config.serialNumber;
}

void LunManager::addClient(uint64_t lunId)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it != m_luns.end())
        it.value().activeClients++;
}

void LunManager::removeClient(uint64_t lunId)
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it != m_luns.end() && it.value().activeClients > 0)
        it.value().activeClients--;
}

int LunManager::clientCount(uint64_t lunId) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return 0;
    return it.value().activeClients;
}

bool LunManager::applyConfig(const QList<LunConfig> &newLuns, QString &errorMsg)
{
    // Build set of desired LUN IDs.
    QSet<uint64_t> newIds;
    for (const auto &cfg : newLuns)
        newIds.insert(cfg.lunId);

    // First pass: for each new LUN decide what action is needed and
    // open backends outside the lock (open() can block on disk).
    struct Prepared { LunConfig config; LunConfig requested; QSharedPointer<IBackend> backend; };
    QList<Prepared> toReplace;
    // Flag-only changes, applied in the second pass so that a failure later
    // in this pass leaves the running config untouched.
    QList<LunConfig> inPlace;
    // Replacements that reuse the old LUN's source (see sharesSource).
    QList<LunConfig> sequential;

    for (const auto &cfg : newLuns) {
        if (newIds.size() != newLuns.size()) {
            errorMsg = QString("Duplicate LUN IDs in configuration");
            return false;
        }
        if (cfg.offsetBytes % 512 != 0) {
            errorMsg = QString("LUN %1: Offset must be 512-byte aligned").arg(cfg.lunId);
            return false;
        }
        if (cfg.lengthBytes != 0 && cfg.lengthBytes % 512 != 0) {
            errorMsg = QString("LUN %1: Length must be 512-byte aligned").arg(cfg.lunId);
            return false;
        }

        bool needOpen = true;
        {
            QMutexLocker lock(&m_mutex);
            auto it = m_luns.find(cfg.lunId);
            if (it != m_luns.end()) {
                // Compare against the config as requested (lengthBytes 0 =
                // "to end"), not the resolved one, or every auto-length LUN
                // would be reopened on any unrelated edit.
                const LunConfig &cur = it->requested;
                bool structuralMatch;
                if (cfg.sourceType == LunSourceType::Raid) {
                    // RAID: compare full array config (level, stripe, layout, members).
                    structuralMatch = cur.sourceType == LunSourceType::Raid
                        && cur.raidConfig == cfg.raidConfig;
                    // A member newly marked for rebuild needs the array
                    // reopened (rebuild starts at open). Clearing the flag, or
                    // marking a member failed, is bookkeeping only.
                    for (int m = 0; structuralMatch && m < cfg.raidConfig.members.size(); ++m)
                        if (cfg.raidConfig.members[m].rebuild && !cur.raidConfig.members[m].rebuild)
                            structuralMatch = false;
                } else {
                    structuralMatch =
                        cur.path == cfg.path &&
                        cur.sourceType == cfg.sourceType &&
                        cur.offsetBytes == cfg.offsetBytes &&
                        cur.lengthBytes == cfg.lengthBytes;
                }
                // The backend was opened with these: read-only -> writable
                // needs write access, and takeOffline acts at open time.
                if (cur.readOnly && !cfg.readOnly)
                    structuralMatch = false;
                if (cur.takeOffline != cfg.takeOffline)
                    structuralMatch = false;
                if (structuralMatch) {
                    inPlace.append(cfg);
                    needOpen = false;
                }
            }
        }
        if (!needOpen)
            continue;

        // Same source as the LUN it replaces: the old backend must be fully
        // closed first (a VHDX cannot be attached twice, and the old
        // backend's close would put a physical disk back online under the
        // new one). Those are reopened one at a time in the second pass.
        {
            QMutexLocker lock(&m_mutex);
            auto it = m_luns.find(cfg.lunId);
            if (it != m_luns.end() && sharesSource(it->requested, cfg)) {
                sequential.append(cfg);
                continue;
            }
        }

        auto backend = createBackend(cfg);
        if (!backend) {
            errorMsg = QString("LUN %1: Failed to create backend").arg(cfg.lunId);
            return false;
        }
        if (!backend->open(cfg.readOnly, cfg.takeOffline)) {
            if (cfg.sourceType == LunSourceType::Raid)
                errorMsg = QString("LUN %1: Failed to open RAID array").arg(cfg.lunId);
            else
                errorMsg = QString("LUN %1: Failed to open '%2'").arg(cfg.lunId).arg(cfg.path);
            return false;
        }

        LunConfig cfgResolved = cfg;
        uint64_t srcSize = backend->size();
        if (cfgResolved.offsetBytes >= srcSize) {
            errorMsg = QString("LUN %1: Offset(%2) >= Source size(%3)")
                       .arg(cfg.lunId).arg(cfg.offsetBytes).arg(srcSize);
            backend->close();
            return false;
        }
        if (cfgResolved.lengthBytes == 0)
            cfgResolved.lengthBytes = srcSize - cfgResolved.offsetBytes;

        if (cfgResolved.lengthBytes > srcSize - cfgResolved.offsetBytes) {   // overflow-safe
            errorMsg = QString("LUN %1: Offset(%2) + Length(%3) > Source size(%4)")
                       .arg(cfg.lunId).arg(cfg.offsetBytes)
                       .arg(cfgResolved.lengthBytes).arg(srcSize);
            backend->close();
            return false;
        }
        if (!sectorAligned(cfg, cfgResolved.lengthBytes, *backend, errorMsg)) {
            backend->close();
            return false;
        }

        toReplace.append({cfgResolved, cfg, backend});
    }

    // Drain the backends that are about to go away OUTSIDE the lock (a RAID 5
    // cache can take seconds); the flush under the lock below then only has
    // what was written in the meantime. That final flush has to stay before
    // the swap: FUA / SYNCHRONIZE CACHE on the new backend must not return GOOD
    // while the old one still holds earlier acknowledged writes.
    {
        QList<QSharedPointer<IBackend>> draining;
        {
            QMutexLocker pre(&m_mutex);
            for (auto it = m_luns.begin(); it != m_luns.end(); ++it) {
                bool goes = !newIds.contains(it.key());
                for (const auto &e : toReplace)
                    if (e.config.lunId == it.key()) goes = true;
                if (goes && it->backend && it->backend->isOpen())
                    draining.append(it->backend);
            }
        }
        for (const auto &b : draining)
            b->flush();
    }

    // Second pass: apply all structural changes under the lock.
    QMutexLocker lock(&m_mutex);

    // Old backends are flushed but NOT closed here: worker threads may be in
    // the middle of I/O through their own QSharedPointer copy. Closing the
    // handle under them could let Windows reuse the handle value for another
    // file and send their writes there. Each backend closes itself in its
    // destructor once the last reference (map or in-flight I/O) is dropped.

    // Remove LUNs that are no longer in the new config.
    bool lunSetChanged = false;
    for (auto it = m_luns.begin(); it != m_luns.end(); ) {
        if (!newIds.contains(it.key())) {
            if (it->backend && it->backend->isOpen() && !it->backend->flush())
                qWarning() << "LUN" << it.key() << "hot-reload: flush of the old backend failed";
            m_reservations.remove(it.key());
            it = m_luns.erase(it);
            lunSetChanged = true;
        } else {
            ++it;
        }
    }

    // Flag-only changes.
    for (const auto &cfg : inPlace) {
        auto it = m_luns.find(cfg.lunId);
        if (it == m_luns.end()) continue;
        bool roChanged = it->config.readOnly != cfg.readOnly;
        bool serialChanged = it->config.serialNumber != cfg.serialNumber;
        it->config.readOnly = cfg.readOnly;
        it->config.serialNumber = cfg.serialNumber;
        it->requested = cfg;
        if (roChanged) {
            it->generation = ++m_genCounter;
            it->uaAsc = 0x2A; it->uaAscq = 0x01;   // MODE PARAMETERS CHANGED (WP bit)
        } else if (serialChanged) {
            it->generation = ++m_genCounter;
            it->uaAsc = 0x3F; it->uaAscq = 0x03;   // INQUIRY DATA HAS CHANGED
        }
    }

    // Add or replace LUNs whose backend changed.
    for (auto &e : toReplace) {
        auto it = m_luns.find(e.config.lunId);
        bool existed = (it != m_luns.end());
        int clients = existed ? it->activeClients : 0;
        bool sizeChanged = existed && it->config.lengthBytes != e.config.lengthBytes;
        if (existed && it->backend && it->backend->isOpen() && !it->backend->flush())
            qWarning() << "LUN" << e.config.lunId << "hot-reload: flush of the old backend failed";
        LunRuntime rt;
        rt.config = e.config;
        rt.requested = e.requested;
        rt.backend = e.backend;
        rt.activeClients = clients;
        rt.generation = ++m_genCounter;
        if (sizeChanged) {
            rt.uaAsc = 0x2A; rt.uaAscq = 0x09;     // CAPACITY DATA HAS CHANGED
        } else {
            rt.uaAsc = 0x3F; rt.uaAscq = 0x03;     // INQUIRY DATA HAS CHANGED (new device)
        }
        m_luns[e.config.lunId] = std::move(rt);
        if (!existed)
            lunSetChanged = true;
    }

    if (lunSetChanged)
        ++m_lunSetGen;
    lock.unlock();

    // Sequential reopen of LUNs whose new config reuses the old source.
    for (const auto &cfg : sequential) {
        if (!reopenSequential(cfg, errorMsg))
            return false;
    }
    return true;
}

QStringList LunManager::sourcePaths(const LunConfig &cfg)
{
    // Same normalisation as MainWindow::findOverlap: QFileDialog returns
    // "C:/x.img", configs may hold "C:\x.img".
    auto norm = [](const QString &p) {
        return p.isEmpty() ? p : QDir::toNativeSeparators(QDir::cleanPath(p)).toLower();
    };
    QStringList paths;
    if (cfg.sourceType == LunSourceType::Raid) {
        for (const auto &m : cfg.raidConfig.members)
            paths << norm(m.path);
    } else {
        paths << norm(cfg.path);
    }
    return paths;
}

bool LunManager::sharesSource(const LunConfig &a, const LunConfig &b)
{
    const QStringList pa = sourcePaths(a);
    for (const QString &p : sourcePaths(b))
        if (!p.isEmpty() && pa.contains(p))
            return true;
    return false;
}

namespace {
// Keeps the physical disks of a LUN that are held offline offline while this
// object lives (BackendPhysical::retainOfflineHold), across the close of the
// old backend and the open of the new one.
struct OfflineHolds {
    QStringList paths;
    explicit OfflineHolds(const LunConfig &cfg)
    {
        auto take = [this](LunSourceType type, const QString &path) {
            if (type == LunSourceType::PhysicalDisk && !paths.contains(path, Qt::CaseInsensitive)
                && BackendPhysical::retainOfflineHold(path))
                paths << path;
        };
        if (cfg.sourceType == LunSourceType::Raid) {
            for (const auto &m : cfg.raidConfig.members)
                take(m.sourceType, m.path);
        } else {
            take(cfg.sourceType, cfg.path);
        }
    }
    ~OfflineHolds()
    {
        for (const QString &p : paths)
            BackendPhysical::releaseOfflineHold(p);
    }
    OfflineHolds(const OfflineHolds &) = delete;
    OfflineHolds &operator=(const OfflineHolds &) = delete;
};
}

bool LunManager::reopenSequential(const LunConfig &cfg, QString &errorMsg)
{
    // 1. Detach the old backend. The LUN entry stays, with no backend:
    //    commands meanwhile get NOT READY "becoming ready" and are retried
    //    by the initiator instead of seeing the LUN disappear.
    //    Its disks stay offline until the new backend has taken them over
    //    (or this returns): closing the old backend would otherwise bring
    //    them online, and Windows could mount a volume that the initiator
    //    still has mounted, writing to it behind the initiator's back.
    //    (VHDX: the virtual disk is detached and attached again, which this
    //    does not cover.)
    QSharedPointer<DeleteSignal> oldGone;
    std::unique_ptr<OfflineHolds> holds;
    QSharedPointer<IBackend> oldStrong;
    {
        QMutexLocker lock(&m_mutex);
        auto it = m_luns.find(cfg.lunId);
        if (it == m_luns.end()) return true;
        holds.reset(new OfflineHolds(it->requested));
        oldStrong = it->backend;
        if (oldStrong) oldGone = deleteSignalOf(oldStrong.data());
        it->backend.clear();
    }
    // Flush outside the lock (can take seconds on RAID 5). The backend is
    // already detached, so new commands get NOT READY meanwhile.
    if (oldStrong && oldStrong->isOpen())
        if (!oldStrong->flush()) qWarning() << "LUN" << cfg.lunId << "hot-reload: flush of the old backend failed";
    const QWeakPointer<IBackend> oldWeak = oldStrong;   // to put it back on a timeout
    oldStrong.clear();

    // 2. Wait for in-flight I/O to release the last reference; the old
    //    backend's destructor then closes it (and restores disk state).
    //    Wait for the deleter to finish, not just for the count to reach 0:
    //    the new backend must not open the same members while the old one is
    //    still draining its cache or clearing the unclean-stop flag.
    bool timedOut = false;
    if (oldGone) {
        QElapsedTimer t;
        t.start();
        QMutexLocker dl(&deleteMutex());
        while (!oldGone->done) {
            const qint64 left = 30000 - t.elapsed();
            if (left <= 0) { timedOut = true; break; }
            deleteCond().wait(&deleteMutex(), (unsigned long)left);
        }
    }
    if (timedOut) {
        // The old backend is still in use (a stuck command holds it), so NO
        // new backend may open on its source: two instances on the same
        // members would let the old one's late cache drain overwrite the new
        // one's data and clear the shared unclean-stop flag. Put the old
        // backend back: it is still open and was flushed above (it only
        // closes in its destructor), and `requested` still describes it, so
        // the caller's roll-back is an in-place change and the LUN serves
        // again. (Lock order: m_mutex before deleteMutex; the wait lock is
        // released above.)
        bool restored = false;
        {
            QMutexLocker lock(&m_mutex);
            auto it = m_luns.find(cfg.lunId);
            if (it != m_luns.end() && !it->backend) {
                if (QSharedPointer<IBackend> old = oldWeak.toStrongRef()) {
                    it->backend = old;
                    restored = true;
                }
            }
        }
        if (restored) {
            errorMsg = QString("LUN %1: old backend still busy after 30 s").arg(cfg.lunId);
            return false;
        }
        // Not restorable: the last reference was dropped right at the timeout,
        // so the destructor is running (or the entry is gone). It is certain
        // to finish; wait for it and go on with the normal reopen below, so
        // no new backend opens while the old one is still inside close().
        QMutexLocker dl(&deleteMutex());
        while (!oldGone->done)
            deleteCond().wait(&deleteMutex());
    }

    // 3. Open the new backend and install it.
    auto backend = createBackend(cfg);
    QString openErr;
    bool ok = backend && backend->open(cfg.readOnly, cfg.takeOffline);
    LunConfig resolved = cfg;
    if (ok) {
        uint64_t srcSize = backend->size();
        if (resolved.offsetBytes >= srcSize) {
            openErr = QString("LUN %1: Offset(%2) >= Source size(%3)")
                      .arg(cfg.lunId).arg(cfg.offsetBytes).arg(srcSize);
            ok = false;
        } else {
            if (resolved.lengthBytes == 0)
                resolved.lengthBytes = srcSize - resolved.offsetBytes;
            if (resolved.lengthBytes > srcSize - resolved.offsetBytes) {
                openErr = QString("LUN %1: Offset + Length > Source size(%2)")
                          .arg(cfg.lunId).arg(srcSize);
                ok = false;
            } else if (!sectorAligned(cfg, resolved.lengthBytes, *backend, openErr)) {
                ok = false;
            }
        }
        if (!ok) backend->close();
    } else {
        openErr = cfg.sourceType == LunSourceType::Raid
            ? QString("LUN %1: Failed to open RAID array").arg(cfg.lunId)
            : QString("LUN %1: Failed to open '%2'").arg(cfg.lunId).arg(cfg.path);
    }

    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(cfg.lunId);
    if (!ok) {
        // The old backend is gone; drop the LUN so it does not stay
        // "becoming ready" forever. The caller may roll back.
        if (it != m_luns.end()) {
            m_luns.erase(it);
            ++m_lunSetGen;
        }
        errorMsg = openErr;
        return false;
    }
    if (it == m_luns.end()) return true;
    bool sizeChanged = it->config.lengthBytes != resolved.lengthBytes;
    it->config = resolved;
    it->requested = cfg;
    it->backend = backend;
    it->generation = ++m_genCounter;
    it->uaAsc  = sizeChanged ? 0x2A : 0x3F;
    it->uaAscq = sizeChanged ? 0x09 : 0x03;
    return true;
}

uint64_t LunManager::lunSetGeneration() const
{
    QMutexLocker lock(&m_mutex);
    return m_lunSetGen;
}

bool LunManager::lunChange(uint64_t lunId, uint64_t &generation, uint8_t &asc, uint8_t &ascq) const
{
    QMutexLocker lock(&m_mutex);
    auto it = m_luns.find(lunId);
    if (it == m_luns.end()) return false;
    generation = it->generation;
    asc = it->uaAsc;
    ascq = it->uaAscq;
    return true;
}

QSharedPointer<PersistentReservations> LunManager::reservations(uint64_t lunId)
{
    QMutexLocker lock(&m_mutex);
    if (!m_luns.contains(lunId)) return {};
    auto &pr = m_reservations[lunId];
    if (!pr) pr = QSharedPointer<PersistentReservations>::create();
    return pr;
}

uint64_t LunManager::beginCommand(uint64_t lunId)
{
    QMutexLocker lock(&m_cmdMutex);
    const uint64_t token = m_nextCmdToken++;
    m_activeCmds[lunId].insert(token);
    return token;
}

void LunManager::endCommand(uint64_t lunId, uint64_t token)
{
    QMutexLocker lock(&m_cmdMutex);
    auto it = m_activeCmds.find(lunId);
    if (it == m_activeCmds.end()) return;
    it->erase(token);
    if (it->empty())
        m_activeCmds.erase(it);
}

uint64_t LunManager::commandBarrier() const
{
    QMutexLocker lock(&m_cmdMutex);
    return m_nextCmdToken - 1;
}

bool LunManager::commandsDrained(uint64_t lunId, uint64_t barrier) const
{
    QMutexLocker lock(&m_cmdMutex);
    auto it = m_activeCmds.constFind(lunId);
    // Tokens grow, so the smallest running one decides.
    return it == m_activeCmds.constEnd() || it->empty() || *it->begin() > barrier;
}

uint64_t LunManager::lunReset(uint64_t lunId)
{
    QMutexLocker lock(&m_cmdMutex);
    return ++m_resetEpochs[lunId];
}

uint64_t LunManager::resetEpoch(uint64_t lunId) const
{
    QMutexLocker lock(&m_cmdMutex);
    return m_resetEpochs.value(lunId, 0);
}

QList<uint64_t> LunManager::lunIds() const
{
    QMutexLocker lock(&m_mutex);
    return m_luns.keys();
}
