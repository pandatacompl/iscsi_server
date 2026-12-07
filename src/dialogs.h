#ifndef DIALOGS_H
#define DIALOGS_H

#include <QDialog>
#include <QLineEdit>
#include <QComboBox>
#include <QSpinBox>
#include <QCheckBox>
#include <QGroupBox>
#include <QTableWidget>
#include <QPushButton>
#include <QLabel>
#include "targetconfig.h"

// Physical disk entry shown in the disk combo boxes.
struct DialogDriveItem {
    QString  path;
    uint64_t size = 0;
    QString  serialNumber;
    bool     isSystem = false;   // holds the Windows system volume
    bool     missing  = false;   // configured but not present right now
};

// ─── Target Dialog ───
class TargetDialog : public QDialog {
    Q_OBJECT
public:
    explicit TargetDialog(const QString &suggestedIqn, QWidget *parent = nullptr);
    TargetDialog(const TargetConfig &config, QWidget *parent = nullptr);

    TargetConfig result() const;

private:
    void setupUi();
    void populateFromConfig(const TargetConfig &config);

    QLineEdit *m_iqnEdit;
    QLineEdit *m_vendorIdEdit;
    QCheckBox *m_chapEnable;
    QLineEdit *m_chapUser;
    QLineEdit *m_chapSecret;
    QCheckBox *m_mutualEnable;
    QLineEdit *m_mutualUser;
    QLineEdit *m_mutualSecret;
};

// ─── RAID Member Dialog ───
// Selects one member backend (disk/file/vhdx) for a RAID array.
class RaidMemberDialog : public QDialog {
    Q_OBJECT
public:
    explicit RaidMemberDialog(QWidget *parent = nullptr);
    RaidMemberDialog(const RaidMemberConfig &config, QWidget *parent = nullptr);

    RaidMemberConfig result() const;

private slots:
    void onSourceTypeChanged(int index);
    void onBrowseFile();
    void onCreateFile();
    void onRefreshDrives();
    void recalcEndSector();

private:
    void setupUi();
    void populateFromConfig(const RaidMemberConfig &config);
    void updateSizeInfo();

    QComboBox  *m_sourceTypeCombo;
    QGroupBox  *m_diskGroup;
    QComboBox  *m_diskCombo;
    QPushButton *m_refreshBtn;
    QGroupBox  *m_fileGroup;
    QLineEdit  *m_filePathEdit;
    QPushButton *m_browseBtn;
    QPushButton *m_createBtn;
    QLineEdit  *m_offsetEdit;
    QLineEdit  *m_lengthEdit;
    QLabel     *m_endSectorLabel;
    QLabel     *m_sizeInfoLabel;
    QCheckBox  *m_takeOfflineCheck;
    QLabel     *m_healthLabel;
    QCheckBox  *m_rebuildCheck;
    bool        m_wasFailed = false;

    uint64_t m_sourceSize = 0;
    bool     m_lengthAuto = true;   // length follows offset until the user edits it

    QList<DialogDriveItem> m_drives;
    // The drive list is read only when the source type is Physical Disk:
    // enumerating opens every disk, including busy ones that belong to a
    // running LUN, and blocks the GUI while they answer.
    bool m_drivesLoaded = false;
};

// ─── LUN Dialog ───
class LunDialog : public QDialog {
    Q_OBJECT
public:
    explicit LunDialog(int nextLunId, QWidget *parent = nullptr);
    LunDialog(const LunConfig &config, QWidget *parent = nullptr);

    LunConfig result() const;

private slots:
    void onSourceTypeChanged(int index);
    void onBrowseFile();
    void onCreateFile();
    void onRefreshDrives();
    void onWholeDevice();
    void onDetectPartitions();
    void onPartitionSelected(int row);
    void recalcEndSector();
    void onRaidAddMember();
    void onRaidEditMember();
    void onRaidRemoveMember();

private:
    void setupUi();
    void populateFromConfig(const LunConfig &config);
    void updateSizeInfo();
    void refreshRaidMembersTable();
    QString autoSerial() const;     // serial derived from the current source
    void updateAutoSerial();        // apply it unless the serial was typed by hand

    QSpinBox  *m_lunIdSpin;
    QComboBox *m_sourceTypeCombo;

    // Physical disk
    QGroupBox  *m_diskGroup;
    QComboBox  *m_diskCombo;
    QPushButton *m_refreshBtn;

    // File/VHDX
    QGroupBox  *m_fileGroup;
    QLineEdit  *m_filePathEdit;
    QPushButton *m_browseBtn;
    QPushButton *m_createBtn;

    // Offset/Length (hidden for RAID)
    QWidget    *m_offsetWidget;
    QLineEdit  *m_offsetEdit;
    QLineEdit  *m_lengthEdit;
    QLabel     *m_endSectorLabel;
    QLabel     *m_sizeInfoLabel;

    // Action buttons (hidden for RAID)
    QWidget    *m_actionWidget;
    QPushButton *m_wholeBtn;
    QPushButton *m_partitionsBtn;

    // Partitions table
    QTableWidget *m_partTable;

    QCheckBox  *m_readOnlyCheck;
    QCheckBox  *m_takeOfflineCheck;
    QLineEdit  *m_serialEdit;

    // RAID group (shown only when source type == Raid)
    QGroupBox   *m_raidGroup;
    QComboBox   *m_raidLevelCombo;
    QWidget     *m_raidStripeSizeRow;
    QComboBox   *m_raidStripeSizeCombo;
    QWidget     *m_raidLayoutRow;
    QComboBox   *m_raidLayoutCombo;
    QLabel      *m_raidCacheNote;
    QTableWidget *m_raidMembersTable;
    QPushButton  *m_raidAddBtn;
    QPushButton  *m_raidEditBtn;
    QPushButton  *m_raidRemoveBtn;

    QList<RaidMemberConfig> m_raidMembers;

    // Cached source size
    uint64_t m_sourceSize = 0;
    bool     m_lengthAuto = true;   // length follows offset until the user edits it
    // The serial follows the source when the user changes it (type, disk,
    // file), unless a serial was typed in this dialog. Off while the dialog
    // is being filled, so opening an existing LUN keeps its serial.
    bool     m_serialTyped = false;
    bool     m_serialFollow = false;

    QList<DialogDriveItem> m_drives;
    // The drive list is read only when the source type is Physical Disk:
    // enumerating opens every disk, including busy ones that belong to a
    // running LUN, and blocks the GUI while they answer.
    bool m_drivesLoaded = false;
};

#endif // DIALOGS_H
