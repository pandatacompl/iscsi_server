#include "partitionparser.h"
#include <QFile>
#include <QDebug>
#include <cstring>

#ifdef Q_OS_WIN
#include <windows.h>
#include <winioctl.h>
#endif

QString PartitionParser::formatSize(uint64_t bytes)
{
    if (bytes >= (1ULL << 40))
        return QString("%1 TB").arg(bytes / (double)(1ULL << 40), 0, 'f', 2);
    if (bytes >= (1ULL << 30))
        return QString("%1 GB").arg(bytes / (double)(1ULL << 30), 0, 'f', 2);
    if (bytes >= (1ULL << 20))
        return QString("%1 MB").arg(bytes / (double)(1ULL << 20), 0, 'f', 1);
    if (bytes >= 1024)
        return QString("%1 KB").arg(bytes / 1024.0, 0, 'f', 1);
    return QString("%1 B").arg(bytes);
}

QString PartitionParser::mbrTypeName(uint8_t type)
{
    switch (type) {
    case 0x01: return "FAT12";
    case 0x04: return "FAT16 <32MB";
    case 0x05: return "Extended";
    case 0x06: return "FAT16";
    case 0x07: return "NTFS/exFAT";
    case 0x0B: return "FAT32";
    case 0x0C: return "FAT32 LBA";
    case 0x0E: return "FAT16 LBA";
    case 0x0F: return "Extended LBA";
    case 0x11: return "Hidden FAT12";
    case 0x17: return "Hidden NTFS";
    case 0x27: return "WinRE";
    case 0x42: return "Dynamic";
    case 0x82: return "Linux swap";
    case 0x83: return "Linux";
    case 0x8E: return "Linux LVM";
    case 0xEE: return "GPT Protective";
    case 0xEF: return "EFI System";
    default:
        return QString("0x%1").arg(type, 2, 16, QChar('0'));
    }
}

QString PartitionParser::guidToString(const uint8_t *guid)
{
    // Mixed endian GUID format
    return QString("%1%2%3%4-%5%6-%7%8-%9%10-%11%12%13%14%15%16")
        .arg(guid[3], 2, 16, QChar('0')).arg(guid[2], 2, 16, QChar('0'))
        .arg(guid[1], 2, 16, QChar('0')).arg(guid[0], 2, 16, QChar('0'))
        .arg(guid[5], 2, 16, QChar('0')).arg(guid[4], 2, 16, QChar('0'))
        .arg(guid[7], 2, 16, QChar('0')).arg(guid[6], 2, 16, QChar('0'))
        .arg(guid[8], 2, 16, QChar('0')).arg(guid[9], 2, 16, QChar('0'))
        .arg(guid[10], 2, 16, QChar('0')).arg(guid[11], 2, 16, QChar('0'))
        .arg(guid[12], 2, 16, QChar('0')).arg(guid[13], 2, 16, QChar('0'))
        .arg(guid[14], 2, 16, QChar('0')).arg(guid[15], 2, 16, QChar('0'))
        .toUpper();
}

static uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

QList<PartitionEntry> PartitionParser::parseMBR(const uint8_t *sector0, uint32_t sectorSize)
{
    QList<PartitionEntry> parts;

    // MBR partition entries start at offset 446, 4 entries of 16 bytes each
    for (int i = 0; i < 4; ++i) {
        const uint8_t *entry = sector0 + 446 + i * 16;
        uint8_t type = entry[4];
        if (type == 0x00) continue; // Empty entry

        uint32_t startLBA = le32(entry + 8);
        uint32_t sectorCount = le32(entry + 12);

        if (startLBA == 0 || sectorCount == 0) continue;

        PartitionEntry pe;
        pe.index = i;
        pe.type = "MBR";
        pe.mbrType = type;
        pe.label = mbrTypeName(type);
        pe.startByte = (uint64_t)startLBA * sectorSize;
        pe.sizeBytes = (uint64_t)sectorCount * sectorSize;
        pe.startSector = pe.startByte / 512;
        pe.sectorCount = pe.sizeBytes / 512;
        parts.append(pe);
    }

    return parts;
}

QList<PartitionEntry> PartitionParser::parseGPT(const uint8_t *data, uint64_t dataSize,
                                                uint32_t sectorSize)
{
    QList<PartitionEntry> parts;

    if (dataSize < 2ULL * sectorSize) return parts; // need MBR + GPT header

    // GPT header is at LBA 1
    const uint8_t *gptHeader = data + sectorSize;

    // Check signature "EFI PART"
    if (memcmp(gptHeader, "EFI PART", 8) != 0) return parts;

    uint64_t partEntryLBA = gptHeader[72] | ((uint64_t)gptHeader[73] << 8) |
                            ((uint64_t)gptHeader[74] << 16) | ((uint64_t)gptHeader[75] << 24) |
                            ((uint64_t)gptHeader[76] << 32) | ((uint64_t)gptHeader[77] << 40) |
                            ((uint64_t)gptHeader[78] << 48) | ((uint64_t)gptHeader[79] << 56);

    uint32_t numEntries = le32(gptHeader + 80);
    uint32_t entrySize = le32(gptHeader + 84);

    if (entrySize < 128) entrySize = 128;
    if (entrySize > 4096) return parts;     // corrupt header
    if (numEntries > 256) numEntries = 256; // Sanity limit

    if (partEntryLBA > dataSize / sectorSize) return parts;
    uint64_t entryOffset = partEntryLBA * sectorSize;
    static const uint8_t emptyGuid[16] = {0};

    int partIndex = 0;
    for (uint32_t i = 0; i < numEntries; ++i) {
        uint64_t off = entryOffset + i * entrySize;
        if (off + entrySize > dataSize) break;

        const uint8_t *entry = data + off;

        // Check if partition type GUID is empty
        if (memcmp(entry, emptyGuid, 16) == 0) continue;

        uint64_t firstLBA = entry[32] | ((uint64_t)entry[33] << 8) |
                            ((uint64_t)entry[34] << 16) | ((uint64_t)entry[35] << 24) |
                            ((uint64_t)entry[36] << 32) | ((uint64_t)entry[37] << 40) |
                            ((uint64_t)entry[38] << 48) | ((uint64_t)entry[39] << 56);
        uint64_t lastLBA = entry[40] | ((uint64_t)entry[41] << 8) |
                           ((uint64_t)entry[42] << 16) | ((uint64_t)entry[43] << 24) |
                           ((uint64_t)entry[44] << 32) | ((uint64_t)entry[45] << 40) |
                           ((uint64_t)entry[46] << 48) | ((uint64_t)entry[47] << 56);

        // Read UTF-16LE name (72 bytes at offset 56)
        QString name;
        for (int c = 0; c < 36; ++c) {
            uint16_t ch = entry[56 + c * 2] | (entry[56 + c * 2 + 1] << 8);
            if (ch == 0) break;
            name += QChar(ch);
        }

        if (lastLBA < firstLBA) continue;   // corrupt entry

        PartitionEntry pe;
        pe.index = partIndex++;
        pe.type = "GPT";
        pe.gptTypeGuid = guidToString(entry);
        pe.label = name.isEmpty() ? pe.gptTypeGuid.left(8) + "..." : name;
        pe.startByte = firstLBA * sectorSize;
        pe.sizeBytes = (lastLBA - firstLBA + 1) * sectorSize;
        pe.startSector = pe.startByte / 512;
        pe.sectorCount = pe.sizeBytes / 512;
        pe.mbrType = 0;
        parts.append(pe);
    }

    return parts;
}

QList<PartitionEntry> PartitionParser::parse(const uint8_t *data, uint64_t dataSize,
                                             uint32_t sectorSize)
{
    if (dataSize < 512) return {};
    if (sectorSize < 512) sectorSize = 512;

    // Check MBR signature
    if (data[510] != 0x55 || data[511] != 0xAA) return {};

    // Check if it's a GPT protective MBR
    bool hasGPT = false;
    for (int i = 0; i < 4; ++i) {
        if (data[446 + i * 16 + 4] == 0xEE) {
            hasGPT = true;
            break;
        }
    }

    if (hasGPT) {
        auto gptParts = parseGPT(data, dataSize, sectorSize);
        if (!gptParts.isEmpty()) return gptParts;
    }

    return parseMBR(data, sectorSize);
}

QList<PartitionEntry> PartitionParser::parseFromPath(const QString &path)
{
#ifdef Q_OS_WIN
    if (path.startsWith("\\\\.\\")) {
        // Physical disk - use WinAPI
        HANDLE h = CreateFileW(
            reinterpret_cast<LPCWSTR>(path.utf16()),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_EXISTING, 0, nullptr
        );
        if (h == INVALID_HANDLE_VALUE) return {};

        // LBAs in the partition table are in the disk's logical sector size
        // (4096 on 4Kn disks); raw disk reads must also be whole sectors.
        uint32_t sectorSize = 512;
        DISK_GEOMETRY_EX geom = {};
        DWORD ret = 0;
        if (DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                            &geom, sizeof(geom), &ret, nullptr)
                && geom.Geometry.BytesPerSector >= 512)
            sectorSize = geom.Geometry.BytesPerSector;

        const DWORD readSize = 34 * sectorSize;   // enough for GPT
        QByteArray buf(readSize, '\0');
        DWORD bytesRead = 0;
        BOOL ok = ReadFile(h, buf.data(), readSize, &bytesRead, nullptr);
        CloseHandle(h);

        if (!ok || bytesRead < 512) return {};
        return parse(reinterpret_cast<const uint8_t*>(buf.constData()), bytesRead, sectorSize);
    }
#endif

    // Regular file (image). The sector size is unknown: read enough for a
    // 4Kn GPT and try 512 first, then 4096.
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) return {};

    QByteArray buf = f.read(34 * 4096);
    f.close();

    if (buf.size() < 512) return {};
    const uint8_t *d = reinterpret_cast<const uint8_t*>(buf.constData());
    if ((uint64_t)buf.size() >= 2 * 4096 && memcmp(d + 512, "EFI PART", 8) != 0
            && memcmp(d + 4096, "EFI PART", 8) == 0)
        return parse(d, buf.size(), 4096);
    return parse(d, buf.size(), 512);
}
