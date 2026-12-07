#include "backend_vhdx.h"
#include "winutil.h"
#include <QDebug>
#include <QFileInfo>

#ifdef Q_OS_WIN
#include <winioctl.h>

// MinGW 7.3 winioctl.h forward-declares DISK_EXTENT / VOLUME_DISK_EXTENTS as
// "typedef int" placeholders that cannot be redefined.  Use private struct
// names for the one place we need them (dismountVolumesOnDisk).
#ifndef IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS
#  define IOCTL_VOLUME_BASE ((DWORD)'V')
#  define IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS \
       CTL_CODE(IOCTL_VOLUME_BASE, 0, METHOD_BUFFERED, FILE_ANY_ACCESS)
#endif
struct IscsiDiskExtent {
    DWORD         DiskNumber;
    LARGE_INTEGER StartingOffset;
    LARGE_INTEGER ExtentLength;
};
struct IscsiVolumeDiskExtents {
    DWORD          NumberOfDiskExtents;
    IscsiDiskExtent Extents[1];
};

// Static members for dynamic loading
HMODULE BackendVhdx::s_virtdiskDll = nullptr;
PFN_OpenVirtualDisk       BackendVhdx::s_pfnOpen = nullptr;
PFN_AttachVirtualDisk     BackendVhdx::s_pfnAttach = nullptr;
PFN_DetachVirtualDisk     BackendVhdx::s_pfnDetach = nullptr;
PFN_GetVirtualDiskInformation BackendVhdx::s_pfnGetInfo = nullptr;
PFN_GetVirtualDiskPhysicalPath BackendVhdx::s_pfnGetPath = nullptr;
PFN_CreateVirtualDisk          BackendVhdx::s_pfnCreate  = nullptr;
bool BackendVhdx::s_loaded = false;

bool BackendVhdx::loadVirtDiskDll()
{
    if (s_loaded) return (s_virtdiskDll != nullptr);
    s_loaded = true;

    s_virtdiskDll = LoadLibraryW(L"virtdisk.dll");
    if (!s_virtdiskDll) {
        qWarning() << "Cannot load virtdisk.dll - VHD/VHDX support unavailable";
        return false;
    }

    s_pfnOpen    = (PFN_OpenVirtualDisk)GetProcAddress(s_virtdiskDll, "OpenVirtualDisk");
    s_pfnAttach  = (PFN_AttachVirtualDisk)GetProcAddress(s_virtdiskDll, "AttachVirtualDisk");
    s_pfnDetach  = (PFN_DetachVirtualDisk)GetProcAddress(s_virtdiskDll, "DetachVirtualDisk");
    s_pfnGetInfo = (PFN_GetVirtualDiskInformation)GetProcAddress(s_virtdiskDll, "GetVirtualDiskInformation");
    s_pfnGetPath = (PFN_GetVirtualDiskPhysicalPath)GetProcAddress(s_virtdiskDll, "GetVirtualDiskPhysicalPath");
    s_pfnCreate  = (PFN_CreateVirtualDisk)GetProcAddress(s_virtdiskDll, "CreateVirtualDisk");

    if (!s_pfnOpen || !s_pfnAttach || !s_pfnDetach || !s_pfnGetInfo || !s_pfnGetPath) {
        qWarning() << "Failed to resolve virtdisk.dll functions";
        FreeLibrary(s_virtdiskDll);
        s_virtdiskDll = nullptr;
        return false;
    }

    return true;
}

#endif // Q_OS_WIN

BackendVhdx::BackendVhdx(const QString &vhdPath)
    : m_vhdPath(vhdPath)
{
}

BackendVhdx::~BackendVhdx()
{
    close();
}

#ifdef Q_OS_WIN

bool BackendVhdx::open(bool readOnly, bool takeOffline)
{
    m_readOnly = readOnly;

    if (!loadVirtDiskDll()) {
        qWarning() << "VirtDisk API not available";
        return false;
    }

    if (!attachVhd(readOnly))
        return false;

    if (!openPhysicalDisk(readOnly, takeOffline)) {
        detachVhd();
        return false;
    }

    return true;
}

void BackendVhdx::close()
{
    // For VHD/VHDX, DetachVirtualDisk removes the disk and all its volumes
    // from the system automatically. We must NOT call IOCTL_VOLUME_ONLINE
    // before detaching — that would cause Windows to start mounting the
    // volume right before we pull the disk away, which hangs for minutes.
    // Just close all open handles, then detach.
    if (m_ioHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_ioHandle);
        m_ioHandle = INVALID_HANDLE_VALUE;
    }
    for (HANDLE h : m_lockedVolumes)
        CloseHandle(h);
    m_lockedVolumes.clear();

    if (m_diskHandle != INVALID_HANDLE_VALUE) {
        CloseHandle(m_diskHandle);
        m_diskHandle = INVALID_HANDLE_VALUE;
    }
    detachVhd();
    m_size = 0;
    m_sectorSize = 512;
    m_physicalPath.clear();
}

bool BackendVhdx::isOpen() const
{
    return m_diskHandle != INVALID_HANDLE_VALUE;
}

uint64_t BackendVhdx::size() const
{
    return m_size;
}

int64_t BackendVhdx::read(uint64_t offset, uint8_t *buffer, uint32_t length)
{
    if (m_ioHandle == INVALID_HANDLE_VALUE) return -1;
    unsigned long err = 0;
    long long n = WinUtil::overlappedIo(m_ioHandle, false, offset, buffer, length, &err);
    if (n < 0)
        qWarning() << "VHD ReadFile failed: offset=" << offset << "len=" << length << "err=" << err;
    return n;
}

int64_t BackendVhdx::write(uint64_t offset, const uint8_t *buffer, uint32_t length)
{
    if (m_readOnly) return -1;
    if (m_ioHandle == INVALID_HANDLE_VALUE) return -1;
    unsigned long err = 0;
    long long n = WinUtil::overlappedIo(m_ioHandle, true, offset,
                                        const_cast<uint8_t *>(buffer), length, &err);
    if (n < 0)
        qWarning() << "VHD WriteFile failed: offset=" << offset << "len=" << length << "err=" << err;
    return n;
}

bool BackendVhdx::flush()
{
    if (m_ioHandle != INVALID_HANDLE_VALUE)
        return FlushFileBuffers(m_ioHandle) != 0;
    return true;
}

void BackendVhdx::setDiskOffline(bool offline)
{
    if (m_diskHandle == INVALID_HANDLE_VALUE) return;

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
    if (!DeviceIoControl(m_diskHandle, IOCTL_DISK_SET_DISK_ATTRIBUTES,
                         &attrs, sizeof(attrs), nullptr, 0,
                         &bytesReturned, nullptr)) {
        qWarning() << "VHD setDiskOffline" << offline << "failed, err:" << GetLastError();
    } else {
        qDebug() << "VHD disk" << (offline ? "→ OFFLINE" : "→ ONLINE");
        m_diskSetOffline = offline;
    }
}

// Lock, dismount, and offline all volumes on the given physical disk.
// Volume handles are kept open in m_lockedVolumes to prevent Windows
// from remounting while our iSCSI target owns the disk.
void BackendVhdx::lockVolumesOnDisk(const QString &physicalPath)
{
    QString lower = physicalPath.toLower();
    int idx = lower.lastIndexOf("physicaldrive");
    if (idx < 0) return;
    bool ok = false;
    int diskNum = physicalPath.mid(idx + 13).toInt(&ok);
    if (!ok) return;

    WCHAR volName[MAX_PATH];
    HANDLE hFind = FindFirstVolumeW(volName, MAX_PATH);
    if (hFind == INVALID_HANDLE_VALUE) return;

    do {
        size_t len = wcslen(volName);
        if (len > 0 && volName[len - 1] == L'\\') volName[len - 1] = L'\0';

        HANDLE hVol = CreateFileW(volName,
                                   GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   nullptr, OPEN_EXISTING, 0, nullptr);
        if (len > 0) volName[len - 1] = L'\\';
        if (hVol == INVALID_HANDLE_VALUE) continue;

        // Room for 64 extents: a spanned/striped volume with more than the old
        // limit of 8 failed with ERROR_MORE_DATA and was never taken offline.
        char extBuf[sizeof(IscsiVolumeDiskExtents) + 64 * sizeof(IscsiDiskExtent)] = {};
        DWORD returned = 0;
        bool onThisDisk = false;
        if (DeviceIoControl(hVol, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS,
                            nullptr, 0, extBuf, sizeof(extBuf), &returned, nullptr)) {
            auto *vde = reinterpret_cast<IscsiVolumeDiskExtents *>(extBuf);
            for (DWORD e = 0; e < vde->NumberOfDiskExtents; ++e) {
                if ((int)vde->Extents[e].DiskNumber == diskNum) {
                    onThisDisk = true;
                    break;
                }
            }
        }

        if (onThisDisk) {
            DWORD dummy = 0;
            DeviceIoControl(hVol, FSCTL_LOCK_VOLUME,
                            nullptr, 0, nullptr, 0, &dummy, nullptr);
            DeviceIoControl(hVol, FSCTL_DISMOUNT_VOLUME,
                            nullptr, 0, nullptr, 0, &dummy, nullptr);
            DeviceIoControl(hVol, IOCTL_VOLUME_OFFLINE,
                            nullptr, 0, nullptr, 0, &dummy, nullptr);
            m_lockedVolumes.append(hVol);
            qDebug() << "VHD volume on disk" << diskNum << "taken offline";
        } else {
            CloseHandle(hVol);
        }

    } while (FindNextVolumeW(hFind, volName, MAX_PATH));

    FindVolumeClose(hFind);
}

bool BackendVhdx::attachVhd(bool readOnly)
{
    // Determine virtual storage type based on extension
    VIRTUAL_STORAGE_TYPE storageType = {};
    QString ext = QFileInfo(m_vhdPath).suffix().toLower();
    if (ext == "vhdx") {
        storageType.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHDX;
    } else {
        storageType.DeviceId = VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
    }
    storageType.VendorId = VHDX_VENDOR_MICROSOFT;

    // Open the virtual disk
    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VD_VERSION_2;
    openParams.Version2.GetInfoOnly = FALSE;
    openParams.Version2.ReadOnly = readOnly ? TRUE : FALSE;

    DWORD accessMask = VD_ACCESS_NONE;
    DWORD openFlags = OPEN_VD_FLAG_NONE;

    DWORD result = s_pfnOpen(
        &storageType,
        reinterpret_cast<LPCWSTR>(m_vhdPath.utf16()),
        accessMask,
        openFlags,
        &openParams,
        &m_vhdHandle
    );

    if (result != ERROR_SUCCESS) {
        qWarning() << "OpenVirtualDisk failed:" << result << "for" << m_vhdPath;
        return false;
    }

    // Attach without drive letter
    ATTACH_VIRTUAL_DISK_PARAMETERS attachParams = {};
    attachParams.Version = ATTACH_VD_VERSION_1;

    // No ATTACH_VD_FLAG_PERMANENT_LIFETIME: the attachment then lives only
    // as long as m_vhdHandle, so if the process crashes Windows detaches the
    // disk itself. With a permanent attachment the next start could not
    // attach it again until it was detached by hand.
    DWORD attachFlags = ATTACH_VD_FLAG_NO_DRIVE_LETTER;
    if (readOnly) {
        attachFlags |= ATTACH_VD_FLAG_READ_ONLY;
    }

    result = s_pfnAttach(
        m_vhdHandle,
        nullptr,        // SecurityDescriptor
        attachFlags,
        0,              // ProviderSpecificFlags
        &attachParams,
        nullptr          // Overlapped
    );

    if (result != ERROR_SUCCESS) {
        qWarning() << "AttachVirtualDisk failed:" << result;
        CloseHandle(m_vhdHandle);
        m_vhdHandle = INVALID_HANDLE_VALUE;
        return false;
    }

    // Get the physical disk path
    m_physicalPath = getPhysicalDiskPath();
    if (m_physicalPath.isEmpty()) {
        qWarning() << "Could not determine physical path for VHD";
        detachVhd();
        return false;
    }

    return true;
}

void BackendVhdx::detachVhd()
{
    if (m_vhdHandle != INVALID_HANDLE_VALUE) {
        if (s_pfnDetach)
            s_pfnDetach(m_vhdHandle, DETACH_VD_FLAG_NONE, 0);
        CloseHandle(m_vhdHandle);
        m_vhdHandle = INVALID_HANDLE_VALUE;
    }
}

bool BackendVhdx::openPhysicalDisk(bool readOnly, bool takeOffline)
{
    DWORD access = GENERIC_READ;
    if (!readOnly) access |= GENERIC_WRITE;

    // I/O flags for the physical disk handle:
    //
    //   m_directIO = true  (set by RAID backends, which guarantee sector-aligned
    //                       buffers/offsets/lengths):
    //     FILE_FLAG_NO_BUFFERING — bypasses the OS page cache completely.
    //     Prevents the cache-fill cliff (~RAM size of data written) that causes
    //     progressive write slowdown, and makes CloseHandle() instant (no dirty
    //     pages to evict).  Requires buffer address, offset, and length to be
    //     multiples of the physical sector size (512 or 4096 bytes).
    //
    //   m_directIO = false (default, standalone LUN): no flag. A disk handle
    //     is not cached by Windows, so there are no dirty pages either way;
    //     FILE_FLAG_WRITE_THROUGH (only if setWriteThrough(true)) would add
    //     FUA to every write and make each one wait for the medium.
    //
    // In every case FlushFileBuffers() (called on SYNCHRONIZE_CACHE and for
    // FUA writes) sends a FLUSH_CACHE command to the disk for durability.
    DWORD flags = m_directIO ? FILE_FLAG_NO_BUFFERING
                             : (m_writeThrough ? FILE_FLAG_WRITE_THROUGH : 0);
    m_diskHandle = CreateFileW(
        reinterpret_cast<LPCWSTR>(m_physicalPath.utf16()),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        flags,
        nullptr
    );

    if (m_diskHandle == INVALID_HANDLE_VALUE) {
        qWarning() << "Failed to open VHD physical path:" << m_physicalPath
                    << "Error:" << GetLastError();
        return false;
    }

    // Primary: IOCTL_DISK_GET_DRIVE_GEOMETRY_EX on the physical handle.
    // This always works once the device object exists.
    DISK_GEOMETRY_EX geom = {};
    DWORD bytesReturned = 0;
    if (DeviceIoControl(m_diskHandle, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX,
                        nullptr, 0, &geom, sizeof(geom), &bytesReturned, nullptr)) {
        m_size = geom.DiskSize.QuadPart;
        if (geom.Geometry.BytesPerSector != 0)
            m_sectorSize = geom.Geometry.BytesPerSector;
    }

    // Secondary: VirtDisk API (authoritative virtual size; may fail if
    // VD_ACCESS_NONE did not grant GET_INFO access on this OS version).
    if (m_size == 0) {
        GET_VIRTUAL_DISK_INFO info = {};
        info.Version = GET_VD_INFO_SIZE;
        ULONG infoSize = sizeof(info);
        ULONG sizeUsed = 0;
        if (s_pfnGetInfo(m_vhdHandle, &infoSize, &info, &sizeUsed) == ERROR_SUCCESS) {
            m_size = info.Size.VirtualSize;
            if (info.Size.SectorSize != 0)
                m_sectorSize = info.Size.SectorSize;
        }
    }

    if (m_size == 0) {
        qWarning() << "Could not determine virtual disk size for" << m_vhdPath;
        CloseHandle(m_diskHandle);              // otherwise isOpen() stays true
        m_diskHandle = INVALID_HANDLE_VALUE;
        return false;
    }

    if (takeOffline) {
        // Step 1: flush & dismount volumes while disk is still online
        lockVolumesOnDisk(m_physicalPath);
        // Step 2: mark disk Offline so Windows cannot remount anything
        setDiskOffline(true);
    }

    // Data handle: overlapped, so concurrent commands are not serialized on
    // the handle. m_diskHandle stays synchronous for the IOCTLs.
    m_ioHandle = CreateFileW(
        reinterpret_cast<LPCWSTR>(m_physicalPath.utf16()),
        access,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        flags | FILE_FLAG_OVERLAPPED,
        nullptr
    );
    if (m_ioHandle == INVALID_HANDLE_VALUE) {
        qWarning() << "Failed to open VHD I/O handle:" << m_physicalPath
                   << "Error:" << GetLastError();
        for (HANDLE h : m_lockedVolumes)
            CloseHandle(h);
        m_lockedVolumes.clear();
        CloseHandle(m_diskHandle);
        m_diskHandle = INVALID_HANDLE_VALUE;
        return false;
    }

    return true;
}

QString BackendVhdx::getPhysicalDiskPath()
{
    if (m_vhdHandle == INVALID_HANDLE_VALUE || !s_pfnGetPath) return {};

    WCHAR pathBuf[MAX_PATH] = {};
    ULONG pathSize = sizeof(pathBuf);

    DWORD result = s_pfnGetPath(m_vhdHandle, &pathSize, pathBuf);
    if (result != ERROR_SUCCESS) {
        qWarning() << "GetVirtualDiskPhysicalPath failed:" << result;
        return {};
    }

    return QString::fromWCharArray(pathBuf);
}

uint64_t BackendVhdx::queryVirtualSize(const QString &path)
{
    if (!loadVirtDiskDll()) return 0;

    VIRTUAL_STORAGE_TYPE storageType = {};
    QString ext = QFileInfo(path).suffix().toLower();
    storageType.DeviceId = (ext == "vhdx") ? VIRTUAL_STORAGE_TYPE_DEVICE_VHDX
                                           : VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
    storageType.VendorId = VHDX_VENDOR_MICROSOFT;

    OPEN_VIRTUAL_DISK_PARAMETERS openParams = {};
    openParams.Version = OPEN_VD_VERSION_2;
    openParams.Version2.GetInfoOnly = TRUE;
    openParams.Version2.ReadOnly    = TRUE;

    // For OPEN_VD_VERSION_2 the access mask MUST be VD_ACCESS_NONE (0);
    // the GetInfoOnly flag controls read-only info access instead.
    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD res = s_pfnOpen(
        &storageType,
        reinterpret_cast<LPCWSTR>(path.utf16()),
        VD_ACCESS_NONE,
        OPEN_VD_FLAG_NONE,
        &openParams,
        &handle
    );
    if (res != ERROR_SUCCESS || handle == INVALID_HANDLE_VALUE)
        return 0;

    GET_VIRTUAL_DISK_INFO info = {};
    info.Version = GET_VD_INFO_SIZE;
    ULONG infoSize = sizeof(info);
    ULONG sizeUsed = 0;
    uint64_t virtualSize = 0;

    if (s_pfnGetInfo(handle, &infoSize, &info, &sizeUsed) == ERROR_SUCCESS)
        virtualSize = info.Size.VirtualSize;

    CloseHandle(handle);
    return virtualSize;
}

bool BackendVhdx::createDynamic(const QString &path, uint64_t sizeBytes, QString &errMsg)
{
    if (!loadVirtDiskDll()) {
        errMsg = "VirtDisk API not available (virtdisk.dll not found)";
        return false;
    }
    if (!s_pfnCreate) {
        errMsg = "CreateVirtualDisk not found in virtdisk.dll";
        return false;
    }

    VIRTUAL_STORAGE_TYPE storageType = {};
    QString ext = QFileInfo(path).suffix().toLower();
    storageType.DeviceId = (ext == "vhdx") ? VIRTUAL_STORAGE_TYPE_DEVICE_VHDX
                                           : VIRTUAL_STORAGE_TYPE_DEVICE_VHD;
    storageType.VendorId = VHDX_VENDOR_MICROSOFT;

    CREATE_VIRTUAL_DISK_PARAMETERS params = {};
    params.Version = CREATE_VD_VERSION_1;
    // UniqueId = GUID_NULL → auto-generated
    params.Version1.MaximumSize      = sizeBytes;
    params.Version1.BlockSizeInBytes = 0;        // default (32 MB for VHDX, 2 MB for VHD)
    params.Version1.SectorSizeInBytes = 512;
    params.Version1.ParentLocationBuffer = nullptr; // not a differencing disk
    params.Version1.SourceLocationBuffer = nullptr;

    HANDLE handle = INVALID_HANDLE_VALUE;
    DWORD result = s_pfnCreate(
        &storageType,
        reinterpret_cast<LPCWSTR>(path.utf16()),
        VD_ACCESS_ALL,
        nullptr,                          // SecurityDescriptor
        CREATE_VD_FLAG_NONE,              // 0 = dynamic (no pre-allocation)
        0,                                // ProviderSpecificFlags
        &params,
        nullptr,                          // Overlapped (synchronous)
        &handle
    );

    if (result != ERROR_SUCCESS) {
        errMsg = QString("CreateVirtualDisk failed: error %1").arg(result);
        return false;
    }

    CloseHandle(handle);
    return true;
}

#else // !Q_OS_WIN

bool BackendVhdx::open(bool readOnly, bool takeOffline) {
    Q_UNUSED(readOnly) Q_UNUSED(takeOffline)
    qWarning() << "VHDX backend only supported on Windows";
    return false;
}
void BackendVhdx::close() {}
bool BackendVhdx::isOpen() const { return false; }
uint64_t BackendVhdx::size() const { return 0; }
int64_t BackendVhdx::read(uint64_t, uint8_t*, uint32_t) { return -1; }
int64_t BackendVhdx::write(uint64_t, const uint8_t*, uint32_t) { return -1; }
bool BackendVhdx::flush() { return true; }

#endif
