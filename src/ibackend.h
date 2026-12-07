#ifndef IBACKEND_H
#define IBACKEND_H

#include <QString>
#include <cstdint>
#include <functional>
#include <vector>

// Abstract interface for storage backends
class IBackend {
public:
    virtual ~IBackend() = default;

    // Open the backend. Returns true on success.
    // takeOffline: lock/dismount volumes and mark disk offline in Windows (Physical/VHDX only).
    virtual bool open(bool readOnly, bool takeOffline = true) = 0;

    // Close the backend.
    virtual void close() = 0;

    // Is the backend currently open?
    virtual bool isOpen() const = 0;

    // Total size of the backend in bytes.
    virtual uint64_t size() const = 0;

    // Logical sector size in bytes (typically 512 or 4096).
    virtual uint32_t sectorSize() const = 0;

    // Read data. Returns bytes actually read, or -1 on error.
    virtual int64_t read(uint64_t offset, uint8_t *buffer, uint32_t length) = 0;

    // Write data. Returns bytes written, or -1 on error.
    virtual int64_t write(uint64_t offset, const uint8_t *buffer, uint32_t length) = 0;

    // Flush pending writes. Returns false if any pending write could not be
    // committed to stable storage (I/O error, alignment failure, etc.), so the
    // caller can surface the failure on SYNCHRONIZE_CACHE instead of silently
    // acknowledging unwritten data.
    virtual bool flush() = 0;

    // Descriptive info
    virtual QString typeName() const = 0;
    virtual QString path() const = 0;

    // Enable direct I/O (bypass OS file cache). Must be called before open().
    virtual void setDirectIO(bool) {}

    // Enable write-through (commit writes to disk cache, no NT dirty pages).
    // Must be called before open(). Incompatible with setDirectIO(true).
    virtual void setWriteThrough(bool) {}

    // Redundant arrays (RAID 1 / 5): health of each member, empty for other
    // backends, and rebuild progress 0-100 (-1 when no rebuild is running).
    enum MemberState { MemberActive = 0, MemberFailed = 1, MemberRebuilding = 2 };
    virtual std::vector<int> memberStates() const { return {}; }
    virtual int rebuildPercent() const { return -1; }
    // Resynchronisation after an unclean stop (parity / mirrors may disagree)
    // 0-100, -1 when none is running.
    virtual int resyncPercent() const { return -1; }
    // Called (from any thread, possibly with internal locks held: it must
    // only post the event on) when a member becomes Failed, so the owner can
    // record it in the config at once. Without that a member that failed
    // while the array was closing, or shortly before a crash, would come back
    // as Active with stale data on the next start. Call before open().
    virtual void setMemberFailedCallback(std::function<void(int member)>) {}

    // Is the backend read-only?
    bool isReadOnly() const { return m_readOnly; }

protected:
    bool m_readOnly = false;
};

#endif // IBACKEND_H
