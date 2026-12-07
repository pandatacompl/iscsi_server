#ifndef PARTITIONPARSER_H
#define PARTITIONPARSER_H

#include <QString>
#include <QList>
#include <cstdint>

struct PartitionEntry {
    int index;
    QString type;           // "MBR" or "GPT"
    QString label;          // GPT partition name or MBR type hex
    uint64_t startSector;   // in 512-byte units, whatever the disk's sector size
    uint64_t sectorCount;   // in 512-byte units
    uint64_t startByte;
    uint64_t sizeBytes;
    uint8_t mbrType;        // MBR partition type byte
    QString gptTypeGuid;    // GPT partition type GUID
};

class PartitionParser {
public:
    // Parse partitions from raw sector data. sectorSize is the disk's logical
    // sector size (512 or 4096): MBR/GPT LBAs are in those units.
    // Requires the first 34 sectors for GPT, or 1 sector for MBR.
    static QList<PartitionEntry> parse(const uint8_t *data, uint64_t dataSize,
                                       uint32_t sectorSize = 512);

    // Parse from a file/device path
    static QList<PartitionEntry> parseFromPath(const QString &path);

    // Format size for display
    static QString formatSize(uint64_t bytes);

private:
    static QList<PartitionEntry> parseMBR(const uint8_t *sector0, uint32_t sectorSize);
    static QList<PartitionEntry> parseGPT(const uint8_t *data, uint64_t dataSize,
                                          uint32_t sectorSize);
    static QString guidToString(const uint8_t *guid);
    static QString mbrTypeName(uint8_t type);
};

#endif // PARTITIONPARSER_H
