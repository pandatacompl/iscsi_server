#ifndef BACKEND_PHYSICAL_H
#define BACKEND_PHYSICAL_H

#include "ibackend.h"
#include <QString>
#include <QList>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

class BackendPhysical : public IBackend {
public:
    explicit BackendPhysical(const QString &devicePath);
    ~BackendPhysical() override;

    bool open(bool readOnly, bool takeOffline = true) override;
    void close() override;
    bool isOpen() const override;
    uint64_t size() const override;
    uint32_t sectorSize() const override { return m_sectorSize; }
    int64_t read(uint64_t offset, uint8_t *buffer, uint32_t length) override;
    int64_t write(uint64_t offset, const uint8_t *buffer, uint32_t length) override;
    bool flush() override;
    QString typeName() const override { return QStringLiteral("PhysicalDisk"); }
    QString path() const override { return m_devicePath; }

    // Enumerate physical drives: returns list of {path, sizeBytes}
    struct DriveInfo {
        QString path;
        uint64_t sizeBytes;
        QString model;
        QString serialNumber;
        bool isSystem = false;   // holds the Windows system volume
    };
    static QList<DriveInfo> enumerateDrives();

    // Disk numbers that hold the Windows system volume (usually one).
    static QList<int> systemDiskNumbers();

    // An extra reference on a disk's offline state (taken by a backend
    // opened with takeOffline), so the disk stays offline while its backend
    // is closed and a new one opened on it (hot-reload): otherwise Windows
    // could mount volumes in between that an initiator has mounted too.
    // retain returns false (and takes nothing) when the disk is not held
    // offline; each true must be paired with releaseOfflineHold().
    static bool retainOfflineHold(const QString &devicePath);
    static void releaseOfflineHold(const QString &devicePath);

private:
    QString m_devicePath;
    uint64_t m_size = 0;
    uint32_t m_sectorSize = 512;
#ifdef Q_OS_WIN
    HANDLE m_handle = INVALID_HANDLE_VALUE;    // control handle (IOCTLs)
    HANDLE m_ioHandle = INVALID_HANDLE_VALUE;  // FILE_FLAG_OVERLAPPED, for read/write/flush
    // This backend holds a reference on the disk's offline state. Several
    // backends may use one disk (LUNs on different partitions, a LUN moved
    // to another ID or target by a hot-reload): the disk and its volumes are
    // taken offline by the first and brought back online only when the last
    // one closes, never under a backend that is still writing.
    bool m_holdsOffline = false;

    void acquireOffline();
    void releaseOffline();
#endif
};

#endif // BACKEND_PHYSICAL_H
