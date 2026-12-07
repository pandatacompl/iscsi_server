#ifndef BACKEND_VHDX_H
#define BACKEND_VHDX_H

#include "ibackend.h"
#include <QString>
#include <QList>

#ifdef Q_OS_WIN
#include <windows.h>

// ═══════════════════════════════════════════════════════
// VirtDisk API manual declarations (MinGW lacks virtdisk.h)
// All types/constants from Microsoft documentation.
// Functions are loaded dynamically from virtdisk.dll.
// ═══════════════════════════════════════════════════════

typedef struct _VIRTUAL_STORAGE_TYPE {
    ULONG DeviceId;
    GUID  VendorId;
} VIRTUAL_STORAGE_TYPE, *PVIRTUAL_STORAGE_TYPE;

#define VIRTUAL_STORAGE_TYPE_DEVICE_VHD   2
#define VIRTUAL_STORAGE_TYPE_DEVICE_VHDX  3

// {EC984AEC-A0F9-47e9-901F-71415A66345B}
static const GUID VHDX_VENDOR_MICROSOFT =
    { 0xEC984AEC, 0xA0F9, 0x47e9, { 0x90, 0x1F, 0x71, 0x41, 0x5A, 0x66, 0x34, 0x5B } };

// ── Open ──
typedef enum _OPEN_VIRTUAL_DISK_VERSION {
    OPEN_VD_VERSION_UNSPECIFIED = 0,
    OPEN_VD_VERSION_1 = 1,
    OPEN_VD_VERSION_2 = 2
} OPEN_VIRTUAL_DISK_VERSION;

typedef struct _OPEN_VIRTUAL_DISK_PARAMETERS {
    OPEN_VIRTUAL_DISK_VERSION Version;
    union {
        struct { ULONG RWDepth; } Version1;
        struct { BOOL GetInfoOnly; BOOL ReadOnly; GUID ResiliencyGuid; } Version2;
    };
} OPEN_VIRTUAL_DISK_PARAMETERS, *POPEN_VIRTUAL_DISK_PARAMETERS;

typedef enum _VIRTUAL_DISK_ACCESS_MASK_E {
    VD_ACCESS_NONE        = 0x00000000,
    VD_ACCESS_ATTACH_RO   = 0x00010000,
    VD_ACCESS_ATTACH_RW   = 0x00020000,
    VD_ACCESS_DETACH      = 0x00040000,
    VD_ACCESS_GET_INFO    = 0x00080000,
    VD_ACCESS_CREATE      = 0x00100000,
    VD_ACCESS_ALL         = 0x003f0000
} VIRTUAL_DISK_ACCESS_MASK_E;

typedef enum _OPEN_VIRTUAL_DISK_FLAG {
    OPEN_VD_FLAG_NONE = 0x00000000
} OPEN_VIRTUAL_DISK_FLAG;

// ── Attach ──
typedef enum _ATTACH_VIRTUAL_DISK_VERSION {
    ATTACH_VD_VERSION_UNSPECIFIED = 0,
    ATTACH_VD_VERSION_1 = 1
} ATTACH_VIRTUAL_DISK_VERSION;

typedef struct _ATTACH_VIRTUAL_DISK_PARAMETERS {
    ATTACH_VIRTUAL_DISK_VERSION Version;
    union { struct { ULONG Reserved; } Version1; };
} ATTACH_VIRTUAL_DISK_PARAMETERS, *PATTACH_VIRTUAL_DISK_PARAMETERS;

#define ATTACH_VD_FLAG_NONE                0x00000000
#define ATTACH_VD_FLAG_READ_ONLY           0x00000001
#define ATTACH_VD_FLAG_NO_DRIVE_LETTER     0x00000002
#define ATTACH_VD_FLAG_PERMANENT_LIFETIME  0x00000004

// ── Detach ──
#define DETACH_VD_FLAG_NONE  0x00000000

// ── Create ──
typedef enum _CREATE_VIRTUAL_DISK_VERSION {
    CREATE_VD_VERSION_UNSPECIFIED = 0,
    CREATE_VD_VERSION_1           = 1
} CREATE_VIRTUAL_DISK_VERSION;

typedef struct _CREATE_VIRTUAL_DISK_PARAMETERS {
    CREATE_VIRTUAL_DISK_VERSION Version;
    union {
        struct {
            GUID      UniqueId;
            ULONGLONG MaximumSize;
            ULONG     BlockSizeInBytes;
            ULONG     SectorSizeInBytes;
            PCWSTR    ParentLocationBuffer;
            PCWSTR    SourceLocationBuffer;
        } Version1;
    };
} CREATE_VIRTUAL_DISK_PARAMETERS, *PCREATE_VIRTUAL_DISK_PARAMETERS;

#define CREATE_VD_FLAG_NONE                    0x00000000
#define CREATE_VD_FLAG_FULL_PHYSICAL_ALLOCATION 0x00000001

// ── Get Info ──
typedef enum _GET_VIRTUAL_DISK_INFO_VERSION {
    GET_VD_INFO_UNSPECIFIED = 0,
    GET_VD_INFO_SIZE        = 1
} GET_VIRTUAL_DISK_INFO_VERSION;

typedef struct _GET_VIRTUAL_DISK_INFO {
    GET_VIRTUAL_DISK_INFO_VERSION Version;
    union {
        struct {
            ULONGLONG VirtualSize;
            ULONGLONG PhysicalSize;
            ULONG     BlockSize;
            ULONG     SectorSize;
        } Size;
    };
} GET_VIRTUAL_DISK_INFO, *PGET_VIRTUAL_DISK_INFO;

// ── Function pointer typedefs ──
typedef DWORD (WINAPI *PFN_OpenVirtualDisk)(
    PVIRTUAL_STORAGE_TYPE, LPCWSTR, DWORD, DWORD,
    POPEN_VIRTUAL_DISK_PARAMETERS, PHANDLE);
typedef DWORD (WINAPI *PFN_AttachVirtualDisk)(
    HANDLE, PSECURITY_DESCRIPTOR, DWORD, ULONG,
    PATTACH_VIRTUAL_DISK_PARAMETERS, LPOVERLAPPED);
typedef DWORD (WINAPI *PFN_DetachVirtualDisk)(
    HANDLE, DWORD, ULONG);
typedef DWORD (WINAPI *PFN_GetVirtualDiskInformation)(
    HANDLE, PULONG, PGET_VIRTUAL_DISK_INFO, PULONG);
typedef DWORD (WINAPI *PFN_GetVirtualDiskPhysicalPath)(
    HANDLE, PULONG, PWSTR);
typedef DWORD (WINAPI *PFN_CreateVirtualDisk)(
    PVIRTUAL_STORAGE_TYPE, LPCWSTR, DWORD, PSECURITY_DESCRIPTOR,
    DWORD, ULONG, PCREATE_VIRTUAL_DISK_PARAMETERS, LPOVERLAPPED, PHANDLE);

#endif // Q_OS_WIN

class BackendVhdx : public IBackend {
public:
    explicit BackendVhdx(const QString &vhdPath);
    ~BackendVhdx() override;

    bool open(bool readOnly, bool takeOffline = true) override;
    void close() override;
    bool isOpen() const override;
    uint64_t size() const override;
    uint32_t sectorSize() const override { return m_sectorSize; }
    int64_t read(uint64_t offset, uint8_t *buffer, uint32_t length) override;
    int64_t write(uint64_t offset, const uint8_t *buffer, uint32_t length) override;
    bool flush() override;
    QString typeName() const override { return QStringLiteral("VHD/VHDX"); }
    QString path() const override { return m_vhdPath; }

    QString attachedPhysicalPath() const { return m_physicalPath; }

    // Opens the VHD/VHDX in info-only mode (no attach) and returns the
    // declared virtual size in bytes, or 0 on failure.
    static uint64_t queryVirtualSize(const QString &path);

    // Creates a new dynamic VHDX (or VHD for .vhd extension) of the given size.
    // Returns true on success. Dynamic = no pre-allocation; blocks are allocated on write.
    static bool createDynamic(const QString &path, uint64_t sizeBytes, QString &errMsg);

    // Enable direct I/O (FILE_FLAG_NO_BUFFERING) on the physical disk handle.
    // Must be called before open(). When set, all I/O must be sector-aligned.
    // RAID backends set this because they guarantee aligned buffers/offsets.
    void setDirectIO(bool enabled) override { m_directIO = enabled; }
    // FILE_FLAG_WRITE_THROUGH when not direct. Off by default: on the attached
    // disk (never cached by Windows) it only adds FUA to every write, so each
    // write waits for the medium. Durability comes from flush(), which
    // SYNCHRONIZE CACHE and FUA writes call (WCE=1 is reported), as with a
    // physical disk. Call before open().
    void setWriteThrough(bool enabled) override { m_writeThrough = enabled; }

private:
    QString m_vhdPath;
    QString m_physicalPath;
    uint64_t m_size = 0;
    uint32_t m_sectorSize = 512;
    bool m_directIO = false;
    bool m_writeThrough = false;

#ifdef Q_OS_WIN
    HANDLE m_vhdHandle  = INVALID_HANDLE_VALUE;
    HANDLE m_diskHandle = INVALID_HANDLE_VALUE;  // control handle (IOCTLs)
    HANDLE m_ioHandle   = INVALID_HANDLE_VALUE;  // FILE_FLAG_OVERLAPPED, for read/write/flush
    bool   m_diskSetOffline = false;
    QList<HANDLE> m_lockedVolumes; // volume handles kept open to prevent remount

    // Dynamically loaded from virtdisk.dll
    static HMODULE s_virtdiskDll;
    static PFN_OpenVirtualDisk       s_pfnOpen;
    static PFN_AttachVirtualDisk     s_pfnAttach;
    static PFN_DetachVirtualDisk     s_pfnDetach;
    static PFN_GetVirtualDiskInformation s_pfnGetInfo;
    static PFN_GetVirtualDiskPhysicalPath s_pfnGetPath;
    static PFN_CreateVirtualDisk          s_pfnCreate;
    static bool s_loaded;

    static bool loadVirtDiskDll();
    bool attachVhd(bool readOnly);
    void detachVhd();
    bool openPhysicalDisk(bool readOnly, bool takeOffline);
    QString getPhysicalDiskPath();
    void lockVolumesOnDisk(const QString &physicalPath);
    void setDiskOffline(bool offline);
#endif
};

#endif // BACKEND_VHDX_H
