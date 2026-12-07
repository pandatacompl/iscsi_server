#ifndef TARGETCONFIG_H
#define TARGETCONFIG_H

#include <QString>
#include <QList>
#include <QVariant>
#include <QJsonObject>
#include <QJsonArray>
#include <QJsonValue>
#include <cstdint>
#include "winutil.h"

// ─── RAID Level ───
enum class RaidLevel {
    Raid0 = 0,  // Striping (performance, no redundancy)
    Raid1 = 1,  // Mirroring (redundancy)
    Raid5 = 2,  // Distributed parity (balance)
    Jbod  = 3   // Concatenation (span, no redundancy)
};

// ─── RAID 5 Parity Layout ───
// Controls how parity and data rotate across disks between rows.
// Left/Right = direction parity moves; Asymmetric/Symmetric = data ordering.
enum class Raid5Layout {
    LeftAsymmetric  = 0,  // LA: parity left→right, data fills gaps from disk 0
    LeftSymmetric   = 1,  // LS: parity left→right, data rotates with parity
    RightAsymmetric = 2,  // RA: parity right→left, data fills gaps from disk 0
    RightSymmetric  = 3,  // RS: parity right→left, data rotates with parity
};

inline QString raid5LayoutName(Raid5Layout l) {
    switch (l) {
    case Raid5Layout::LeftAsymmetric:  return QStringLiteral("Left Asymmetric (LA)");
    case Raid5Layout::LeftSymmetric:   return QStringLiteral("Left Symmetric (LS)");
    case Raid5Layout::RightAsymmetric: return QStringLiteral("Right Asymmetric (RA)");
    case Raid5Layout::RightSymmetric:  return QStringLiteral("Right Symmetric (RS)");
    }
    return QStringLiteral("Unknown");
}

inline QString raidLevelName(RaidLevel l) {
    switch (l) {
    case RaidLevel::Raid0: return QStringLiteral("RAID 0 (Stripe)");
    case RaidLevel::Raid1: return QStringLiteral("RAID 1 (Mirror)");
    case RaidLevel::Raid5: return QStringLiteral("RAID 5 (Parity)");
    case RaidLevel::Jbod:  return QStringLiteral("JBOD (Concatenate)");
    }
    return QStringLiteral("Unknown");
}

// Short form for table cells (LUN list "Type" column).
inline QString raidLevelShortName(RaidLevel l) {
    switch (l) {
    case RaidLevel::Raid0: return QStringLiteral("RAID 0");
    case RaidLevel::Raid1: return QStringLiteral("RAID 1");
    case RaidLevel::Raid5: return QStringLiteral("RAID 5");
    case RaidLevel::Jbod:  return QStringLiteral("JBOD");
    }
    return QStringLiteral("RAID");
}

// ─── LUN Source Type ───
enum class LunSourceType {
    PhysicalDisk = 0,
    FileImage    = 1,
    VhdxVhd      = 2,
    Raid         = 3
};

inline QString lunSourceTypeName(LunSourceType t) {
    switch (t) {
    case LunSourceType::PhysicalDisk: return QStringLiteral("PhysicalDisk");
    case LunSourceType::FileImage:    return QStringLiteral("FileImage");
    case LunSourceType::VhdxVhd:      return QStringLiteral("VHD/VHDX");
    case LunSourceType::Raid:         return QStringLiteral("RAID");
    }
    return QStringLiteral("Unknown");
}

// ─── RAID Member Config ───
struct RaidMemberConfig {
    LunSourceType sourceType  = LunSourceType::FileImage;
    QString path;
    uint64_t offsetBytes = 0;   // Offset into member source (bytes, 512-aligned)
    uint64_t lengthBytes = 0;   // Length to use (bytes, 512-aligned). 0 = full size
    bool takeOffline = true;

    // Health, kept across restarts. Not part of operator==: a hot-reload that
    // only changes these does not reopen the array (LunManager reopens it
    // when `rebuild` is newly set).
    //  failed  — the member failed; it is not opened and the array runs degraded.
    //  rebuild — replacement member: rebuilt from the others in the background
    //            on open. Its old contents are ignored.
    bool failed = false;
    bool rebuild = false;

    bool operator==(const RaidMemberConfig &o) const {
        return sourceType == o.sourceType && path == o.path
            && offsetBytes == o.offsetBytes && lengthBytes == o.lengthBytes
            && takeOffline == o.takeOffline;
    }
    bool operator!=(const RaidMemberConfig &o) const { return !(*this == o); }

    QJsonObject toJson() const {
        QJsonObject obj;
        obj["sourceType"]  = (int)sourceType;
        obj["path"]        = path;
        obj["offsetBytes"] = (qint64)offsetBytes;
        obj["lengthBytes"] = (qint64)lengthBytes;
        obj["takeOffline"] = takeOffline;
        if (failed)  obj["failed"] = true;
        if (rebuild) obj["rebuild"] = true;
        return obj;
    }

    static RaidMemberConfig fromJson(const QJsonObject &obj) {
        RaidMemberConfig m;
        m.sourceType  = (LunSourceType)obj["sourceType"].toInt();
        m.path        = obj["path"].toString();
        m.offsetBytes = obj["offsetBytes"].toVariant().toULongLong();
        m.lengthBytes = obj["lengthBytes"].toVariant().toULongLong();
        m.takeOffline = obj.contains("takeOffline") ? obj["takeOffline"].toBool() : true;
        m.failed  = obj["failed"].toBool(false);
        m.rebuild = obj["rebuild"].toBool(false);
        return m;
    }
};

// ─── RAID Configuration ───
struct RaidConfig {
    RaidLevel    level      = RaidLevel::Raid0;
    uint32_t     stripeSize = 65536;            // Stripe chunk size in bytes (64 KB default)
    Raid5Layout  layout     = Raid5Layout::LeftAsymmetric; // RAID 5 only
    QList<RaidMemberConfig> members;

    bool operator==(const RaidConfig &o) const {
        return level == o.level && stripeSize == o.stripeSize
            && layout == o.layout && members == o.members;
    }
    bool operator!=(const RaidConfig &o) const { return !(*this == o); }

    QJsonObject toJson() const {
        QJsonObject obj;
        obj["level"] = (int)level;
        obj["stripeSize"] = (qint64)stripeSize;
        obj["layout"] = (int)layout;
        QJsonArray mArr;
        for (const auto &m : members)
            mArr.append(m.toJson());
        obj["members"] = mArr;
        return obj;
    }

    static RaidConfig fromJson(const QJsonObject &obj) {
        RaidConfig r;
        r.level = (RaidLevel)obj["level"].toInt();
        r.stripeSize = (uint32_t)obj["stripeSize"].toInt(65536);
        // Invalid sizes are kept as-is (not "fixed"): changing the stripe
        // would silently remap an existing array's data. BackendRaid::open
        // rejects them with an explicit error instead.
        if (r.stripeSize == 0) r.stripeSize = 65536;
        r.layout = (Raid5Layout)obj["layout"].toInt(0);
        QJsonArray mArr = obj["members"].toArray();
        for (const auto &v : mArr)
            r.members.append(RaidMemberConfig::fromJson(v.toObject()));
        return r;
    }
};

// ─── LUN Configuration ───
struct LunConfig {
    uint64_t lunId = 0;
    LunSourceType sourceType = LunSourceType::FileImage;
    QString path;               // Device path or file path (unused for Raid)
    uint64_t offsetBytes = 0;   // Offset into the source (bytes, 512-aligned)
    uint64_t lengthBytes = 0;   // Length to expose (bytes, 512-aligned). 0 = full size
    bool readOnly = false;
    bool takeOffline = true;    // Take disk offline in Windows when opening (Physical/VHDX only)
    QString serialNumber;       // SCSI Unit Serial Number (VPD 0x80), empty = none
    RaidConfig raidConfig;      // Only used when sourceType == Raid

    uint64_t offsetSectors() const { return offsetBytes / 512; }
    uint64_t lengthSectors() const { return lengthBytes / 512; }

    QJsonObject toJson() const {
        QJsonObject obj;
        obj["lunId"] = (qint64)lunId;
        obj["sourceType"] = (int)sourceType;
        obj["path"] = path;
        obj["offsetBytes"] = (qint64)offsetBytes;
        obj["lengthBytes"] = (qint64)lengthBytes;
        obj["readOnly"] = readOnly;
        obj["takeOffline"] = takeOffline;
        obj["serialNumber"] = serialNumber;
        if (sourceType == LunSourceType::Raid)
            obj["raidConfig"] = raidConfig.toJson();
        return obj;
    }

    static LunConfig fromJson(const QJsonObject &obj) {
        LunConfig c;
        c.lunId = obj["lunId"].toVariant().toULongLong();
        c.sourceType = (LunSourceType)obj["sourceType"].toInt();
        c.path = obj["path"].toString();
        c.offsetBytes = obj["offsetBytes"].toVariant().toULongLong();
        c.lengthBytes = obj["lengthBytes"].toVariant().toULongLong();
        c.readOnly = obj["readOnly"].toBool();
        c.takeOffline = obj.contains("takeOffline") ? obj["takeOffline"].toBool() : true;
        c.serialNumber = obj["serialNumber"].toString();
        if (c.sourceType == LunSourceType::Raid && obj.contains("raidConfig"))
            c.raidConfig = RaidConfig::fromJson(obj["raidConfig"].toObject());
        return c;
    }
};

// ─── CHAP Configuration ───
// Secrets are stored encrypted with Windows DPAPI ("...Protected" keys,
// machine scope): readable on this computer only. Configs with a plain
// "secret" (older versions) are still read.
struct ChapSecret {
    QString plain;
    // Set when the protected blob could not be decrypted (config copied from
    // another computer). The blob is kept so saving does not destroy it.
    bool unreadable = false;
    QString blob;

    void save(QJsonObject &obj, const QString &key) const {
        if (unreadable && plain.isEmpty()) {
            obj[key + "Protected"] = blob;
        } else if (!plain.isEmpty()) {
            QString b = WinUtil::protectSecret(plain);
            if (!b.isEmpty())
                obj[key + "Protected"] = b;
            else
                obj[key] = plain;   // no DPAPI available
        }
    }
    static ChapSecret load(const QJsonObject &obj, const QString &key) {
        ChapSecret s;
        if (obj.contains(key + "Protected")) {
            s.blob = obj[key + "Protected"].toString();
            if (!WinUtil::unprotectSecret(s.blob, s.plain)) {
                s.plain.clear();
                s.unreadable = true;
            }
        } else {
            s.plain = obj[key].toString();
        }
        return s;
    }
};

struct ChapConfig {
    bool enabled = false;
    QString username;
    QString secret;         // 12-16 chars for iSCSI CHAP
    bool secretUnreadable = false;
    QString secretBlob;

    // Mutual CHAP: the initiator also authenticates the target, which answers
    // its challenge with mutualUsername / mutualSecret. Must differ from the
    // initiator's secret (RFC 3720 §8.2.1).
    bool mutual = false;
    QString mutualUsername;
    QString mutualSecret;
    bool mutualSecretUnreadable = false;
    QString mutualSecretBlob;

    QJsonObject toJson() const {
        QJsonObject obj;
        obj["enabled"] = enabled;
        obj["username"] = username;
        ChapSecret{secret, secretUnreadable, secretBlob}.save(obj, "secret");
        obj["mutual"] = mutual;
        if (!mutualUsername.isEmpty())
            obj["mutualUsername"] = mutualUsername;
        ChapSecret{mutualSecret, mutualSecretUnreadable, mutualSecretBlob}.save(obj, "mutualSecret");
        return obj;
    }

    static ChapConfig fromJson(const QJsonObject &obj) {
        ChapConfig c;
        c.enabled = obj["enabled"].toBool();
        c.username = obj["username"].toString();
        ChapSecret s = ChapSecret::load(obj, "secret");
        c.secret = s.plain; c.secretUnreadable = s.unreadable; c.secretBlob = s.blob;
        c.mutual = obj["mutual"].toBool(false);
        c.mutualUsername = obj["mutualUsername"].toString();
        ChapSecret m = ChapSecret::load(obj, "mutualSecret");
        c.mutualSecret = m.plain; c.mutualSecretUnreadable = m.unreadable; c.mutualSecretBlob = m.blob;
        return c;
    }
};

// ─── Target Configuration ───
struct TargetConfig {
    QString iqn;            // e.g., iqn.2024-01.com.example:target0
    QList<LunConfig> luns;
    ChapConfig chap;
    QString vendorId = QStringLiteral("PANDATA");  // SCSI INQUIRY Vendor ID (8 chars max)

    QJsonObject toJson() const {
        QJsonObject obj;
        obj["iqn"] = iqn;
        QJsonArray lunsArr;
        for (const auto &l : luns)
            lunsArr.append(l.toJson());
        obj["luns"] = lunsArr;
        obj["chap"] = chap.toJson();
        obj["vendorId"] = vendorId;
        return obj;
    }

    static TargetConfig fromJson(const QJsonObject &obj) {
        TargetConfig t;
        t.iqn = obj["iqn"].toString();
        QJsonArray lunsArr = obj["luns"].toArray();
        for (const auto &v : lunsArr)
            t.luns.append(LunConfig::fromJson(v.toObject()));
        t.chap = ChapConfig::fromJson(obj["chap"].toObject());
        t.vendorId = obj.contains("vendorId") ? obj["vendorId"].toString() : QStringLiteral("PANDATA");
        return t;
    }
};

#endif // TARGETCONFIG_H
