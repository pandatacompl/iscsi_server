#include "backend_physical.h"
#include "winutil.h"
#include <QDebug>
#include <QHash>
#include <QMutex>

#ifdef Q_OS_WIN
#include <winioctl.h>
#include <ntddscsi.h>

// Correct order when taking a disk offline for iSCSI use:
//   1. lockDiskVolumes()   — flush & dismount each NTFS volume first
//   2. setDiskOffline(true) — mark the disk Offline in Disk Management
// Reversing the order caused "failed to flush transaction log" events
// because Windows tries to flush NTFS after the disk is already offline.
// Is the disk already marked Offline? Used so close() only brings a disk
// back online if open() was the one that took it offline.
static bool isDiskOffline(HANDLE h)
{
#ifndef IOCTL_DISK_GET_DISK_ATTRIBUTES
#define IOCTL_DISK_GET_DISK_ATTRIBUTES \
    CTL_CODE(IOCTL_DISK_BASE, 0x003C, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
    struct GetDiskAttrs {
        DWORD     Version;
        DWORD     Reserved1;
        DWORDLONG Attributes;
    } attrs = {};
    DWORD bytesReturned = 0;
    if (!DeviceIoControl(h, IOCTL_DISK_GET_DISK_ATTRIBUTES, nullptr, 0,
                         &attrs, sizeof(attrs), &bytesReturned, nullptr))
        return false;
    return (attrs.Attributes & 0x1ULL) != 0;   // DISK_ATTRIBUTE_OFFLINE
}

// Sets or clears the disk's Offline attribute; returns true if it changed it.
static bool setDiskOffline(HANDLE h, const QString &devicePath, bool offline)
{
    if (h == INVALID_HANDLE_VALUE)
        return false;

    if (offline && isDiskOffline(h)) {
        // Already offline (by the admin): not ours to bring back online.
        qDebug() << "Disk" << devicePath << "already offline";
        return false;
    }

#ifndef IOCTL_DISK_SET_DISK_ATTRIBUTES
#define IOCTL_DISK_SET_DISK_ATTRIBUTES \
    CTL_CODE(IOCTL_DISK_BASE, 0x003D, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#endif
#ifndef DISK_ATTRIBUTE_OFFLINE
#define DISK_ATTRIBUTE_OFFLINE 0x0000000000000001ULL
#endif

#pragma pack(push, 1)
    struct SetDiskAttrs {
        DWORD     Version;
        BOOLEAN   Persist;
        BYTE      Reserved1[3];
        DWORDLONG Attributes;
        DWORDLONG AttributesMask;
        GUID      ReservedGuid;
    };
#pragma pack(pop)

    SetDiskAttrs attrs = {};
    attrs.Version = sizeof(SetDiskAttrs);
    attrs.Persist = FALSE;
    attrs.Attributes = offline ? DISK_ATTRIBUTE_OFFLINE : 0;
    attrs.AttributesMask = DISK_ATTRIBUTE_OFFLINE;

    DWORD bytesReturned = 0;
    if (!DeviceIoControl(h, IOCTL_DISK_SET_DISK_ATTRIBUTES,
                         &attrs, sizeof(attrs), nullptr, 0,
                         &bytesReturned, nullptr)) {
        qWarning() << "setDiskOffline" << offline << "failed, err:" << GetLastError();
        return false;
    }
    qDebug() << "Disk" << devicePath << (offline ? "→ OFFLINE" : "→ ONLINE");
    return true;
}

// Lock, dismount and offline every volume on the disk; returns the volume
// handles, which must stay open to keep the volumes from being remounted.
static QList<HANDLE> lockDiskVolumes(const QString &devicePath)
{
    QList<HANDLE> locked;
    // Extract disk number from path, e.g. "\\.\PhysicalDrive2" → 2
    const QString prefix = "\\\\.\\PhysicalDrive";
    if (!devicePath.startsWith(prefix, Qt::CaseInsensitive))
        return locked;
    bool ok;
    int diskNumber = devicePath.mid(prefix.length()).toInt(&ok);
    if (!ok || diskNumber < 0)
        return locked;

    // Walk all volumes on the system and offline those that live on diskNumber.
    WCHAR volName[MAX_PATH];
    HANDLE hFind = FindFirstVolumeW(volName, MAX_PATH);
    if (hFind == INVALID_HANDLE_VALUE)
        return locked;

    do {
        // Strip trailing backslash so CreateFile accepts the path
        int len = (int)wcslen(volName);
        if (len > 0 && volName[len - 1] == L'\\')
            volName[len - 1] = L'\0';

        HANDLE hVol = CreateFileW(volName,
                                  GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);

        if (len > 0) volName[len - 1] = L'\\'; // restore for FindNextVolume

        if (hVol == INVALID_HANDLE_VALUE)
            continue;

        // Check whether this volume lives on our disk.
        // Room for 64 extents (spanned/striped dynamic volumes); a too-small
        // buffer fails with ERROR_MORE_DATA and the volume stays mounted.
        char extBuf[sizeof(VOLUME_DISK_EXTENTS) + 64 * sizeof(DISK_EXTENT)] = {};
        DWORD bytesReturned = 0;
        bool onThisDisk = false;
        if (DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                            nullptr, 0, extBuf, sizeof(extBuf),
                            &bytesReturned, nullptr)) {
            auto *extents = reinterpret_cast<VOLUME_DISK_EXTENTS *>(extBuf);
            for (DWORD i = 0; i < extents->NumberOfDiskExtents; ++i) {
                if ((int)extents->Extents[i].DiskNumber == diskNumber) {
                    onThisDisk = true;
                    break;
                }
            }
        }

        if (onThisDisk) {
            DWORD dummy = 0;

            // 1. Lock — prevents new file opens; may fail if system holds handles
            if (!DeviceIoControl(hVol, FSCTL_LOCK_VOLUME,
                                 nullptr, 0, nullptr, 0, &dummy, nullptr)) {
                qDebug() << "FSCTL_LOCK_VOLUME failed (err" << GetLastError()
                         << ") — continuing with dismount";
            }

            // 2. Dismount — tears down in-memory filesystem state and flushes
            if (!DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME,
                                 nullptr, 0, nullptr, 0, &dummy, nullptr)) {
                qWarning() << "FSCTL_DISMOUNT_VOLUME failed, err:" << GetLastError();
            }

            // 3. Offline — prevents Windows from remounting the volume
            if (!DeviceIoControl(hVol, IOCTL_VOLUME_OFFLINE,
                                 nullptr, 0, nullptr, 0, &dummy, nullptr)) {
                qDebug() << "IOCTL_VOLUME_OFFLINE failed (err" << GetLastError()
                         << ") — volume may remount";
            }

            // Keep the handle open to sustain the offline/locked state
            locked.append(hVol);
            qDebug() << "Volume on disk" << diskNumber << "taken offline";
        } else {
            CloseHandle(hVol);
        }
    } while (FindNextVolumeW(hFind, volName, MAX_PATH));

    FindVolumeClose(hFind);
    return locked;
}

// Process-wide offline state per disk, shared by all backends on that disk.
namespace {
struct OfflineHold {
    int refs = 0;
    HANDLE ctl = INVALID_HANDLE_VALUE;   // own control handle, for the final ONLINE
    bool diskSetOffline = false;         // we set the Offline attribute
    QList<HANDLE> volumes;               // locked/offlined volume handles
};
QMutex g_offlineMutex;
QHash<QString, OfflineHold> g_offlineHolds;   // key: lower-case device path
}

void BackendPhysical::acquireOffline()
{
    QMutexLocker lock(&g_offlineMutex);
    const QString key = m_devicePath.toLower();
    auto it = g_offlineHolds.find(key);
    if (it != g_offlineHolds.end()) {
        ++it->refs;
        m_holdsOffline = true;
        return;
    }
    OfflineHold hold;
    hold.refs = 1;
    // A handle owned by the registry, so the disk can be brought back
    // online by whichever backend closes last. Write access is needed for
    // IOCTL_DISK_SET_DISK_ATTRIBUTES even for a read-only LUN.
    hold.ctl = CreateFileW(reinterpret_cast<LPCWSTR>(m_devicePath.utf16()),
                           GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (hold.ctl == INVALID_HANDLE_VALUE)
        hold.ctl = CreateFileW(reinterpret_cast<LPCWSTR>(m_devicePath.utf16()),
                               GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
    // Step 1: flush & dismount each volume WHILE the disk is still online
    // so NTFS can write its journal cleanly.
    hold.volumes = lockDiskVolumes(m_devicePath);
    // Step 2: mark the entire disk Offline in Disk Management so Windows
    // cannot remount anything while the iSCSI target owns it.
    hold.diskSetOffline = setDiskOffline(hold.ctl, m_devicePath, true);
    g_offlineHolds.insert(key, hold);
    m_holdsOffline = true;
}

void BackendPhysical::releaseOffline()
{
    if (!m_holdsOffline)
        return;
    m_holdsOffline = false;
    releaseOfflineHold(m_devicePath);
}

bool BackendPhysical::retainOfflineHold(const QString &devicePath)
{
    QMutexLocker lock(&g_offlineMutex);
    auto it = g_offlineHolds.find(devicePath.toLower());
    if (it == g_offlineHolds.end())
        return false;   // the disk is not held offline: nothing to keep
    ++it->refs;
    return true;
}

void BackendPhysical::releaseOfflineHold(const QString &devicePath)
{
    QMutexLocker lock(&g_offlineMutex);
    auto it = g_offlineHolds.find(devicePath.toLower());
    if (it == g_offlineHolds.end())
        return;
    if (--it->refs > 0)
        return;   // another backend still uses the disk: keep it offline

    // Last user: reverse order of acquire — disk online, then volumes online.
    if (it->diskSetOffline)
        setDiskOffline(it->ctl, devicePath, false);
    for (HANDLE h : it->volumes) {
        DWORD dummy = 0;
        DeviceIoControl(h, IOCTL_VOLUME_ONLINE, nullptr, 0, nullptr, 0, &dummy, nullptr);
        CloseHandle(h);
    }
    if (it->ctl != INVALID_HANDLE_VALUE)
        CloseHandle(it->ctl);
    g_offlineHolds.erase(it);
}
#else
bool BackendPhysical::retainOfflineHold(const QString &) { return false; }
void BackendPhysical::releaseOfflineHold(const QString &) {}
#endif

BackendPhysical::BackendPhysical(const QString &devicePath)
    : m_devicePath(devicePath)
{
}

BackendPhysical::~BackendPhysical()
{
    close();
}

bool BackendPhysical::open(bool readOnly, bool takeOffline)
{
    m_readOnly = readOnly;
#ifdef Q_OS_WIN
    DWORD access = GENERIC_READ;
    if (!readOnly) access |= GENERIC_WRITE;

    // Open the disk handle FIRST, then take the disk offline.
    // Do NOT use FILE_FLAG_WRITE_THROUGH — it bypasses the OS write cache
    // and makes every small write (e.g. 512–4096 bytes) block until the
    // hardware acknowledges the I/O, killing throughput for metadata-heavy
    // workloads like chkdsk/format.  Writes are committed to the underlying
    // storage when the initiator sends SYNCHRONIZE_CACHE, which triggers
    // FlushFileBuffers() in flush().
    // Do NOT use FILE_FLAG_NO_BUFFERING — QByteArray alignment is insufficient.
    m_handle = CreateFileW(
        reinterpret_cast<LPCWSTR>(m_devicePath.utf16()),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        0,
        nullptr
    );

    if (m_handle == INVALID_HANDLE_VALUE) {
        qWarning() << "Failed to open physical disk:" << m_devicePath
                    << "Error:" << GetLastError();
        return false;
    }

    if (takeOffline)
        acquireOffline();

    // Get disk size
    DISK_GEOMETRY_EX geom;
    DWORD bytesReturned;
    if (DeviceIoControl(m_handle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                        nullptr, 0, &geom, sizeof(geom), &bytesReturned, nullptr)) {
        m_size = geom.DiskSize.QuadPart;
        m_sectorSize = geom.Geometry.BytesPerSector;
    } else {
        // Fallback: seek to end
        LARGE_INTEGER liSize;
        LARGE_INTEGER liZero;
        liZero.QuadPart = 0;
        if (SetFilePointerEx(m_handle, liZero, &liSize, FILE_END)) {
            m_size = liSize.QuadPart;
        }
    }

    // Data handle: overlapped, so concurrent commands are not serialized on
    // the handle. m_handle stays synchronous for the IOCTLs above.
    m_ioHandle = CreateFileW(
        reinterpret_cast<LPCWSTR>(m_devicePath.utf16()),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_OVERLAPPED,
        nullptr
    );
    if (m_ioHandle == INVALID_HANDLE_VALUE) {
        qWarning() << "Failed to open I/O handle for" << m_devicePath
                   << "Error:" << GetLastError();
        close();
        return false;
    }

    return true;
#else
    Q_UNUSED(readOnly)
    qWarning() << "Physical disk backend only supported on Windows";
    return false;
#endif
}

void BackendPhysical::close()
{
#ifdef Q_OS_WIN
    if (m_ioHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_ioHandle);
        m_ioHandle = INVALID_HANDLE_VALUE;
    }

    // Disk and volumes go back online only if no other backend uses the disk.
    releaseOffline();

    if (m_handle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_handle);
        m_handle = INVALID_HANDLE_VALUE;
    }
#endif
    m_size = 0;
    m_sectorSize = 512;
}

bool BackendPhysical::isOpen() const
{
#ifdef Q_OS_WIN
    return m_handle != INVALID_HANDLE_VALUE;
#else
    return false;
#endif
}

uint64_t BackendPhysical::size() const
{
    return m_size;
}

int64_t BackendPhysical::read(uint64_t offset, uint8_t *buffer, uint32_t length)
{
#ifdef Q_OS_WIN
    if (m_ioHandle == INVALID_HANDLE_VALUE) return -1;
    unsigned long err = 0;
    long long n = WinUtil::overlappedIo(m_ioHandle, false, offset, buffer, length, &err);
    if (n < 0)
        qWarning() << "ReadFile failed: offset=" << offset << "len=" << length << "err=" << err;
    return n;
#else
    Q_UNUSED(offset) Q_UNUSED(buffer) Q_UNUSED(length)
    return -1;
#endif
}

int64_t BackendPhysical::write(uint64_t offset, const uint8_t *buffer, uint32_t length)
{
    if (m_readOnly) return -1;
#ifdef Q_OS_WIN
    if (m_ioHandle == INVALID_HANDLE_VALUE) return -1;
    unsigned long err = 0;
    long long n = WinUtil::overlappedIo(m_ioHandle, true, offset,
                                        const_cast<uint8_t *>(buffer), length, &err);
    if (n < 0)
        qWarning() << "WriteFile failed: offset=" << offset << "len=" << length << "err=" << err;
    else if (n < (long long)length)
        qWarning() << "Partial write: offset=" << offset << "requested=" << length << "written=" << n;
    return n;
#else
    Q_UNUSED(offset) Q_UNUSED(buffer) Q_UNUSED(length)
    return -1;
#endif
}

bool BackendPhysical::flush()
{
#ifdef Q_OS_WIN
    if (m_ioHandle != INVALID_HANDLE_VALUE)
        return FlushFileBuffers(m_ioHandle) != 0;
#endif
    return true;
}

QList<int> BackendPhysical::systemDiskNumbers()
{
    QList<int> disks;
#ifdef Q_OS_WIN
    WCHAR winDir[MAX_PATH] = {};
    if (GetSystemWindowsDirectoryW(winDir, MAX_PATH) < 2 || winDir[1] != L':')
        return disks;
    WCHAR volPath[] = L"\\\\.\\X:";
    volPath[4] = winDir[0];

    HANDLE hVol = CreateFileW(volPath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING, 0, nullptr);
    if (hVol == INVALID_HANDLE_VALUE)
        return disks;

    char extBuf[sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT)] = {};
    DWORD bytesReturned = 0;
    if (DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                        nullptr, 0, extBuf, sizeof(extBuf), &bytesReturned, nullptr)) {
        auto *extents = reinterpret_cast<VOLUME_DISK_EXTENTS *>(extBuf);
        for (DWORD i = 0; i < extents->NumberOfDiskExtents; ++i)
            disks.append((int)extents->Extents[i].DiskNumber);
    }
    CloseHandle(hVol);
#endif
    return disks;
}

QList<BackendPhysical::DriveInfo> BackendPhysical::enumerateDrives()
{
    QList<DriveInfo> drives;
#ifdef Q_OS_WIN
    const QList<int> systemDisks = systemDiskNumbers();
    for (int i = 0; i < 32; ++i) {
        QString path = QString("\\\\.\\PhysicalDrive%1").arg(i);
        HANDLE h = CreateFileW(
            reinterpret_cast<LPCWSTR>(path.utf16()),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            0,
            nullptr
        );
        if (h == INVALID_HANDLE_VALUE) continue;

        DriveInfo info;
        info.path = path;
        info.sizeBytes = 0;
        info.isSystem = systemDisks.contains(i);

        DISK_GEOMETRY_EX geom;
        DWORD bytesReturned;
        if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                            nullptr, 0, &geom, sizeof(geom), &bytesReturned, nullptr)) {
            info.sizeBytes = geom.DiskSize.QuadPart;
        }

        // Try to get model name via STORAGE_PROPERTY_QUERY
        STORAGE_PROPERTY_QUERY query = {};
        query.PropertyId = StorageDeviceProperty;
        query.QueryType = PropertyStandardQuery;
        char propBuf[1024] = {};
        if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY,
                            &query, sizeof(query), propBuf, sizeof(propBuf),
                            &bytesReturned, nullptr)) {
            auto *desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(propBuf);
            if (desc->ProductIdOffset > 0 && desc->ProductIdOffset < bytesReturned) {
                info.model = QString::fromLatin1(propBuf + desc->ProductIdOffset).trimmed();
            }
            if (desc->SerialNumberOffset > 0 && desc->SerialNumberOffset < bytesReturned) {
                info.serialNumber = QString::fromLatin1(propBuf + desc->SerialNumberOffset).trimmed();
            }
        }

        CloseHandle(h);
        drives.append(info);
    }
#endif
    return drives;
}
