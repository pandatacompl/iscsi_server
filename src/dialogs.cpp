#include "dialogs.h"
#include "backend_physical.h"
#include "backend_vhdx.h"
#include "partitionparser.h"
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QFileDialog>
#include <QFileInfo>
#include <QMessageBox>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QDateTime>
#include <QStandardItemModel>
#include <QDoubleSpinBox>
#include <QComboBox>
#include <QLabel>
#include <QRegularExpressionValidator>
#include <QApplication>
#include <QEventLoop>
#include <QFutureWatcher>
#include <QThreadPool>
#include <QtConcurrent>
#ifdef Q_OS_WIN
#include <windows.h>
#include <winioctl.h>
#endif

// Runs a blocking disk query (drive IOCTLs, raw sector reads) in a worker
// thread and keeps the GUI event loop running meanwhile (user input excluded).
// iSCSI sessions live in the GUI thread: if the initiator runs on this same
// machine, its disk is one of the \\.\PhysicalDriveN being queried, the query
// becomes a SCSI command to this very server, and doing it in the GUI thread
// deadlocks (the app hangs on "Add LUN" while a session is connected).
// A private pool: the global one may be full of commands blocked on I/O.
template <typename F>
static auto runOffGuiThread(F fn) -> decltype(fn())
{
    static QThreadPool *pool = [] {
        auto *p = new QThreadPool;
        p->setMaxThreadCount(4);
        return p;
    }();
    QFutureWatcher<decltype(fn())> watcher;
    QEventLoop loop;
    QObject::connect(&watcher, &QFutureWatcherBase::finished, &loop, &QEventLoop::quit);
    watcher.setFuture(QtConcurrent::run(pool, fn));
    if (!watcher.isFinished()) {
        QApplication::setOverrideCursor(Qt::WaitCursor);
        loop.exec(QEventLoop::ExcludeUserInputEvents);
        QApplication::restoreOverrideCursor();
    }
    return watcher.result();
}

static uint64_t queryVhdxSize(const QString &path)
{
    return runOffGuiThread([path] { return BackendVhdx::queryVirtualSize(path); });
}


// ─── Create sparse/pre-allocated file without zeroing ───────────────────────
// On NTFS: marks the file sparse so unwritten regions read as zero but
// consume no physical disk space until written.
// On FAT/ReFS: falls back to SetEndOfFile (fast, uninitialized clusters).
// Returns true on success.
static bool createSparseFile(const QString &path, quint64 sizeBytes, QString &errMsg)
{
#ifdef Q_OS_WIN
    HANDLE h = CreateFileW(reinterpret_cast<const wchar_t *>(path.utf16()),
                           GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        errMsg = QString("CreateFile failed: error %1").arg(GetLastError());
        return false;
    }
    // Try to mark as sparse (NTFS only; silently ignored on other filesystems)
    DWORD dummy;
    DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &dummy, nullptr);

    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(sizeBytes);
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
        errMsg = QString("SetEndOfFile failed: error %1").arg(GetLastError());
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);
    return true;
#else
    // Fallback: seek + write one zero byte
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        errMsg = f.errorString();
        return false;
    }
    if (sizeBytes > 0) {
        if (!f.seek(static_cast<qint64>(sizeBytes) - 1) || f.write("\0", 1) != 1) {
            errMsg = f.errorString();
            return false;
        }
    }
    return true;
#endif
}

// ─── Dialog for choosing file size ──────────────────────────────────────────
static quint64 askFileSize(QWidget *parent)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(QObject::tr("Create Empty File"));
    dlg.setFixedWidth(320);

    auto *layout = new QVBoxLayout(&dlg);
    auto *form   = new QFormLayout;

    auto *spin = new QDoubleSpinBox;
    spin->setDecimals(3);
    spin->setRange(0.001, 65536.0);
    spin->setValue(1.0);
    spin->setSingleStep(1.0);

    auto *unitCombo = new QComboBox;
    unitCombo->addItem(QObject::tr("MB"),  QVariant(quint64(1024*1024)));
    unitCombo->addItem(QObject::tr("GB"),  QVariant(quint64(1024)*1024*1024));
    unitCombo->addItem(QObject::tr("TB"),  QVariant(quint64(1024)*1024*1024*1024));
    unitCombo->setCurrentIndex(1); // GB by default

    auto *sizeRow = new QHBoxLayout;
    sizeRow->addWidget(spin);
    sizeRow->addWidget(unitCombo);
    form->addRow(QObject::tr("Size:"), sizeRow);

    auto *infoLabel = new QLabel;
    form->addRow(QString(), infoLabel);
    layout->addLayout(form);

    auto updateInfo = [&]() {
        quint64 unit = unitCombo->currentData().toULongLong();
        quint64 bytes = static_cast<quint64>(spin->value() * unit);
        quint64 sectors = bytes / 512;
        infoLabel->setText(QString("%1 bytes  /  %2 sectors")
                           .arg(bytes).arg(sectors));
    };
    QObject::connect(spin,      QOverload<double>::of(&QDoubleSpinBox::valueChanged),
                     &dlg, [&](double) { updateInfo(); });
    QObject::connect(unitCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                     &dlg, [&](int)    { updateInfo(); });
    updateInfo();

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    layout->addWidget(buttons);

    if (dlg.exec() != QDialog::Accepted)
        return 0;

    quint64 unit = unitCombo->currentData().toULongLong();
    return static_cast<quint64>(spin->value() * unit);
}

// ─── Shared helpers for the disk / offset widgets ───────────────────────────

// Sector fields accept digits only: an unparsable value used to become 0,
// silently exposing the whole disk instead of the intended partition.
static void setSectorValidator(QLineEdit *edit)
{
    static const QRegularExpression re(QStringLiteral("\\d{1,19}"));
    edit->setValidator(new QRegularExpressionValidator(re, edit));
}

// Rebuild a disk combo from the current drive list and select `selectPath`.
// If `selectPath` is not present (disk removed or renumbered), it is kept as
// a "not found" entry instead of falling back to row 0 — that row is usually
// \\.\PhysicalDrive0, the system disk.
static void fillDriveCombo(QComboBox *combo, QList<DialogDriveItem> &drives,
                           const QString &selectPath)
{
    combo->blockSignals(true);
    combo->clear();
    drives.clear();

#ifdef Q_OS_WIN
    const auto found = runOffGuiThread([] { return BackendPhysical::enumerateDrives(); });
    for (const auto &d : found) {
        DialogDriveItem item;
        item.path = d.path;
        item.size = d.sizeBytes;
        item.serialNumber = d.serialNumber;
        item.isSystem = d.isSystem;
        drives.append(item);

        QString label = QString("%1 - %2 (%3)")
            .arg(d.path)
            .arg(d.model.isEmpty() ? QStringLiteral("Unknown") : d.model)
            .arg(PartitionParser::formatSize(d.sizeBytes));
        if (d.isSystem)
            label += QObject::tr("  [SYSTEM DISK]");
        combo->addItem(label);
    }
#endif

    int selIdx = -1;
    for (int i = 0; i < drives.size(); ++i) {
        if (drives[i].path.compare(selectPath, Qt::CaseInsensitive) == 0) {
            selIdx = i;
            break;
        }
    }
    if (selIdx < 0 && !selectPath.isEmpty()) {
        DialogDriveItem item;
        item.path = selectPath;
        item.missing = true;
        drives.append(item);
        combo->addItem(QObject::tr("%1 - NOT FOUND (kept from config)").arg(selectPath));
        selIdx = drives.size() - 1;
    }
    // A fresh dialog (no configured path) never pre-selects the system disk.
    if (selIdx < 0) {
        for (int i = 0; i < drives.size(); ++i)
            if (!drives[i].isSystem) { selIdx = i; break; }
    }
    if (selIdx < 0 && !drives.isEmpty())
        selIdx = 0;

    combo->setCurrentIndex(selIdx);
    combo->blockSignals(false);
}

// Validate the offset/length sector fields against the source size.
// sourceSize == 0 means "unknown" (only the format is checked then).
static bool validateSectorRange(QWidget *parent, QLineEdit *offsetEdit,
                                QLineEdit *lengthEdit, uint64_t sourceSize)
{
    bool okOff = false, okLen = false;
    uint64_t offset = offsetEdit->text().toULongLong(&okOff);
    uint64_t length = lengthEdit->text().toULongLong(&okLen);
    if (!okOff || !okLen) {
        QMessageBox::warning(parent, QObject::tr("Error"),
            QObject::tr("Offset and Length must be whole numbers of sectors."));
        return false;
    }
    // Byte values must fit in 64 bits.
    if (offset > UINT64_MAX / 512 || length > UINT64_MAX / 512) {
        QMessageBox::warning(parent, QObject::tr("Error"), QObject::tr("Offset or Length is too large."));
        return false;
    }
    if (sourceSize > 0) {
        uint64_t total = sourceSize / 512;
        if (offset >= total) {
            QMessageBox::warning(parent, QObject::tr("Error"),
                QObject::tr("Offset (%1) is beyond the end of the source (%2 sectors).")
                    .arg(offset).arg(total));
            return false;
        }
        if (length > total - offset) {
            QMessageBox::warning(parent, QObject::tr("Error"),
                QObject::tr("Offset + Length (%1 + %2) exceeds the source size (%3 sectors).")
                    .arg(offset).arg(length).arg(total));
            return false;
        }
    }
    return true;
}

// Ask before serving a disk that is risky to take over.
static bool confirmDiskChoice(QWidget *parent, const DialogDriveItem &d)
{
    if (d.isSystem) {
        return QMessageBox::warning(parent, QObject::tr("System disk"),
            QObject::tr("%1 holds the Windows system volume.\n\n"
                        "Serving it over iSCSI (especially read-write, or with "
                        "\"Take disk offline\") can corrupt or crash this computer.\n\n"
                        "Use it anyway?").arg(d.path),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
    }
    if (d.missing) {
        return QMessageBox::question(parent, QObject::tr("Disk not found"),
            QObject::tr("%1 is not present right now. Keep it in the configuration anyway?")
                .arg(d.path)) == QMessageBox::Yes;
    }
    return true;
}

// ═══════════════════════════════════════════════
// TARGET DIALOG
// ═══════════════════════════════════════════════
TargetDialog::TargetDialog(const QString &suggestedIqn, QWidget *parent) : QDialog(parent)
{
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setupUi();
    m_iqnEdit->setText(suggestedIqn);
}

TargetDialog::TargetDialog(const TargetConfig &config, QWidget *parent) : QDialog(parent)
{
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setupUi();
    populateFromConfig(config);
}

void TargetDialog::setupUi()
{
    setWindowTitle(tr("Target Configuration"));
    setMinimumWidth(500);

    auto *layout = new QVBoxLayout(this);

    auto *form = new QFormLayout;
    m_iqnEdit = new QLineEdit;
    m_iqnEdit->setPlaceholderText("iqn.2024-01.com.example:target0");
    form->addRow(tr("IQN:"), m_iqnEdit);

    m_vendorIdEdit = new QLineEdit;
    m_vendorIdEdit->setPlaceholderText("PANDATA");
    m_vendorIdEdit->setMaxLength(8);
    // INQUIRY Vendor ID is 8 bytes of printable ASCII; non-ASCII characters
    // would be cut mid-sequence when encoded.
    m_vendorIdEdit->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("[\\x20-\\x7E]{0,8}")), m_vendorIdEdit));
    form->addRow(tr("Vendor ID:"), m_vendorIdEdit);

    layout->addLayout(form);

    // CHAP group
    m_chapEnable = new QCheckBox(tr("Enable CHAP Authentication"));
    layout->addWidget(m_chapEnable);

    auto *chapForm = new QFormLayout;
    m_chapUser = new QLineEdit;
    m_chapUser->setPlaceholderText("username");
    m_chapUser->setEnabled(false);
    chapForm->addRow(tr("CHAP Username:"), m_chapUser);

    m_chapSecret = new QLineEdit;
    m_chapSecret->setPlaceholderText("secret (12-16 chars)");
    m_chapSecret->setEchoMode(QLineEdit::Password);
    m_chapSecret->setEnabled(false);
    chapForm->addRow(tr("CHAP Secret:"), m_chapSecret);

    m_mutualEnable = new QCheckBox(tr("Mutual CHAP (initiator also authenticates the target)"));
    m_mutualEnable->setEnabled(false);
    chapForm->addRow(QString(), m_mutualEnable);

    m_mutualUser = new QLineEdit;
    m_mutualUser->setPlaceholderText(tr("target name sent to the initiator"));
    m_mutualUser->setEnabled(false);
    chapForm->addRow(tr("Target CHAP Name:"), m_mutualUser);

    m_mutualSecret = new QLineEdit;
    m_mutualSecret->setPlaceholderText(tr("target secret (12-16 chars, not the CHAP secret)"));
    m_mutualSecret->setEchoMode(QLineEdit::Password);
    m_mutualSecret->setEnabled(false);
    chapForm->addRow(tr("Target CHAP Secret:"), m_mutualSecret);
    layout->addLayout(chapForm);

    auto updateChapFields = [this]() {
        const bool chap = m_chapEnable->isChecked();
        const bool mutual = chap && m_mutualEnable->isChecked();
        m_chapUser->setEnabled(chap);
        m_chapSecret->setEnabled(chap);
        m_mutualEnable->setEnabled(chap);
        m_mutualUser->setEnabled(mutual);
        m_mutualSecret->setEnabled(mutual);
    };
    connect(m_chapEnable, &QCheckBox::toggled, this, updateChapFields);
    connect(m_mutualEnable, &QCheckBox::toggled, this, updateChapFields);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
        if (m_iqnEdit->text().trimmed().isEmpty()) {
            QMessageBox::warning(this, tr("Error"), tr("IQN cannot be empty"));
            return;
        }
        if (!m_vendorIdEdit->hasAcceptableInput()) {
            QMessageBox::warning(this, tr("Error"),
                tr("Vendor ID must be up to 8 printable ASCII characters"));
            return;
        }
        if (m_chapEnable->isChecked()) {
            if (m_chapUser->text().trimmed().isEmpty()) {
                QMessageBox::warning(this, tr("Error"), tr("CHAP username cannot be empty"));
                return;
            }
            // The Microsoft iSCSI Initiator accepts only 12-16 character secrets.
            int len = m_chapSecret->text().size();
            if (len < 12 || len > 16) {
                QMessageBox::warning(this, tr("Error"), tr("CHAP secret must be 12-16 characters"));
                return;
            }
            if (m_mutualEnable->isChecked()) {
                if (m_mutualUser->text().trimmed().isEmpty()) {
                    QMessageBox::warning(this, tr("Error"), tr("Target CHAP name cannot be empty"));
                    return;
                }
                int mlen = m_mutualSecret->text().size();
                if (mlen < 12 || mlen > 16) {
                    QMessageBox::warning(this, tr("Error"),
                                         tr("Target CHAP secret must be 12-16 characters"));
                    return;
                }
                if (m_mutualSecret->text() == m_chapSecret->text()) {
                    QMessageBox::warning(this, tr("Error"),
                        tr("The target CHAP secret must differ from the CHAP secret"));
                    return;
                }
            }
        }
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);
}

void TargetDialog::populateFromConfig(const TargetConfig &config)
{
    m_iqnEdit->setText(config.iqn);
    m_vendorIdEdit->setText(config.vendorId);
    m_chapEnable->setChecked(config.chap.enabled);
    m_chapUser->setText(config.chap.username);
    m_chapSecret->setText(config.chap.secret);
    m_mutualEnable->setChecked(config.chap.mutual);
    m_mutualUser->setText(config.chap.mutualUsername);
    m_mutualSecret->setText(config.chap.mutualSecret);
}

TargetConfig TargetDialog::result() const
{
    TargetConfig cfg;
    cfg.iqn = m_iqnEdit->text().trimmed();
    cfg.vendorId = m_vendorIdEdit->text().trimmed().isEmpty()
                   ? QStringLiteral("PANDATA")
                   : m_vendorIdEdit->text().trimmed();
    cfg.chap.enabled = m_chapEnable->isChecked();
    cfg.chap.username = m_chapUser->text().trimmed();
    cfg.chap.secret = m_chapSecret->text();
    cfg.chap.mutual = cfg.chap.enabled && m_mutualEnable->isChecked();
    cfg.chap.mutualUsername = m_mutualUser->text().trimmed();
    cfg.chap.mutualSecret = m_mutualSecret->text();
    return cfg;
}

// ═══════════════════════════════════════════════
// RAID MEMBER DIALOG
// ═══════════════════════════════════════════════

RaidMemberDialog::RaidMemberDialog(QWidget *parent) : QDialog(parent)
{
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setupUi();
    onSourceTypeChanged(m_sourceTypeCombo->currentIndex());   // reads the drives
}

RaidMemberDialog::RaidMemberDialog(const RaidMemberConfig &config, QWidget *parent) : QDialog(parent)
{
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setupUi();
    populateFromConfig(config);
    onSourceTypeChanged(m_sourceTypeCombo->currentIndex());
}

void RaidMemberDialog::setupUi()
{
    setWindowTitle(tr("RAID Member"));
    setMinimumWidth(420);

    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;

    m_sourceTypeCombo = new QComboBox;
    m_sourceTypeCombo->addItem(tr("Physical Disk"), (int)LunSourceType::PhysicalDisk);
    m_sourceTypeCombo->addItem(tr("File Image (raw/img)"), (int)LunSourceType::FileImage);
    m_sourceTypeCombo->addItem(tr("VHD/VHDX"), (int)LunSourceType::VhdxVhd);
    form->addRow(tr("Source Type:"), m_sourceTypeCombo);
    layout->addLayout(form);

    // Physical disk group
    m_diskGroup = new QGroupBox(tr("Physical Disk"));
    auto *diskLayout = new QHBoxLayout(m_diskGroup);
    m_diskCombo = new QComboBox;
    m_diskCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_diskCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_diskCombo->setMinimumContentsLength(20);
    m_diskCombo->view()->setTextElideMode(Qt::ElideMiddle);
    { QLineEdit probe; m_diskCombo->setFixedHeight(probe.sizeHint().height()); }
    diskLayout->addWidget(m_diskCombo);
    m_refreshBtn = new QPushButton(tr("Refresh"));
    diskLayout->addWidget(m_refreshBtn);
    layout->addWidget(m_diskGroup);

    // File group
    m_fileGroup = new QGroupBox(tr("File Path"));
    auto *fileLayout = new QHBoxLayout(m_fileGroup);
    m_filePathEdit = new QLineEdit;
    fileLayout->addWidget(m_filePathEdit);
    m_browseBtn = new QPushButton(tr("Browse..."));
    fileLayout->addWidget(m_browseBtn);
    m_createBtn = new QPushButton(tr("Create..."));
    m_createBtn->setToolTip(tr("Create a new empty file of a given size (sparse, no zeroing)"));
    fileLayout->addWidget(m_createBtn);
    layout->addWidget(m_fileGroup);

    m_takeOfflineCheck = new QCheckBox(tr("Take disk offline (recommended)"));
    m_takeOfflineCheck->setChecked(true);
    layout->addWidget(m_takeOfflineCheck);

    // Offset / Length
    auto *offsetForm = new QFormLayout;
    offsetForm->setContentsMargins(0, 0, 0, 0);
    m_offsetEdit = new QLineEdit("0");
    m_offsetEdit->setToolTip(tr("Offset in sectors (x512 bytes)"));
    offsetForm->addRow(tr("Offset (sectors):"), m_offsetEdit);
    m_lengthEdit = new QLineEdit("0");
    m_lengthEdit->setToolTip(tr("Length in sectors (0 = full size). x512 bytes."));
    offsetForm->addRow(tr("Length (sectors):"), m_lengthEdit);
    setSectorValidator(m_offsetEdit);
    setSectorValidator(m_lengthEdit);
    m_endSectorLabel = new QLabel(tr("End sector: ---"));
    offsetForm->addRow(QString(), m_endSectorLabel);
    m_sizeInfoLabel = new QLabel;
    offsetForm->addRow(tr("Source size:"), m_sizeInfoLabel);
    layout->addLayout(offsetForm);

    // Health (RAID 1 / RAID 5)
    m_healthLabel = new QLabel;
    m_healthLabel->setStyleSheet("QLabel { color: #f44336; font-weight: bold; }");
    m_healthLabel->hide();
    layout->addWidget(m_healthLabel);
    m_rebuildCheck = new QCheckBox(tr("Rebuild this member from the others (replacement disk)"));
    m_rebuildCheck->setToolTip(tr(
        "RAID 1 / RAID 5 only. The member's current contents are ignored and overwritten:\n"
        "it is rebuilt in the background from the other members while the array stays online.\n"
        "Use after replacing a failed disk."));
    layout->addWidget(m_rebuildCheck);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
        if (m_rebuildCheck->isChecked() && !m_wasFailed &&
            QMessageBox::warning(this, tr("Rebuild member"),
                tr("Everything on this member will be overwritten with data rebuilt from the "
                   "other members. Continue?"),
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;
        int type = m_sourceTypeCombo->currentData().toInt();
        if (type == (int)LunSourceType::PhysicalDisk) {
            int idx = m_diskCombo->currentIndex();
            if (idx < 0 || idx >= m_drives.size()) {
                QMessageBox::warning(this, tr("Error"), tr("No physical disk selected"));
                return;
            }
            if (!confirmDiskChoice(this, m_drives[idx]))
                return;
        } else if (m_filePathEdit->text().trimmed().isEmpty()) {
            QMessageBox::warning(this, tr("Error"), tr("File path cannot be empty"));
            return;
        }
        if (!validateSectorRange(this, m_offsetEdit, m_lengthEdit, m_sourceSize))
            return;
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    connect(m_sourceTypeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &RaidMemberDialog::onSourceTypeChanged);
    connect(m_browseBtn, &QPushButton::clicked, this, &RaidMemberDialog::onBrowseFile);
    connect(m_createBtn, &QPushButton::clicked, this, &RaidMemberDialog::onCreateFile);
    connect(m_refreshBtn, &QPushButton::clicked, this, &RaidMemberDialog::onRefreshDrives);
    connect(m_diskCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx >= 0 && idx < m_drives.size()) {
            m_sourceSize = m_drives[idx].size;
            updateSizeInfo();
        }
    });
    connect(m_offsetEdit, &QLineEdit::textChanged, this, [this]() {
        // Follow the offset with "rest of source" only while the length was
        // not set explicitly (by hand or from a partition).
        if (m_lengthAuto && m_sourceSize > 0) {
            bool ok;
            uint64_t offset = m_offsetEdit->text().toULongLong(&ok);
            if (ok) {
                uint64_t totalSectors = m_sourceSize / 512;
                uint64_t newLength = (offset < totalSectors) ? totalSectors - offset : 0;
                m_lengthEdit->blockSignals(true);
                m_lengthEdit->setText(QString::number(newLength));
                m_lengthEdit->blockSignals(false);
            }
        }
        recalcEndSector();
    });
    connect(m_lengthEdit, &QLineEdit::textEdited, this, [this]() { m_lengthAuto = false; });
    connect(m_lengthEdit, &QLineEdit::textChanged, this, &RaidMemberDialog::recalcEndSector);
}

void RaidMemberDialog::onSourceTypeChanged(int index)
{
    int type = m_sourceTypeCombo->itemData(index).toInt();
    if (type == (int)LunSourceType::PhysicalDisk && !m_drivesLoaded)
        onRefreshDrives();
    m_diskGroup->setVisible(type == (int)LunSourceType::PhysicalDisk);
    m_fileGroup->setVisible(type != (int)LunSourceType::PhysicalDisk);
    // Create button: available for file image and VHD/VHDX
    m_createBtn->setVisible(type == (int)LunSourceType::FileImage ||
                            type == (int)LunSourceType::VhdxVhd);
    bool diskBacked = (type == (int)LunSourceType::PhysicalDisk ||
                       type == (int)LunSourceType::VhdxVhd);
    m_takeOfflineCheck->setVisible(diskBacked);
    // The file path is kept on purpose: switching type back and forth while
    // editing must not lose what was configured.
    adjustSize();
}

void RaidMemberDialog::onBrowseFile()
{
    int type = m_sourceTypeCombo->currentData().toInt();
    QString filter = (type == (int)LunSourceType::VhdxVhd)
        ? tr("VHD/VHDX Files (*.vhd *.vhdx);;All Files (*)")
        : tr("Disk Images (*.img *.raw *.bin *.iso);;All Files (*)");
    QString path = QFileDialog::getOpenFileName(this, tr("Select File"), QString(), filter);
    if (!path.isEmpty()) {
        m_filePathEdit->setText(path);
        if (type == (int)LunSourceType::VhdxVhd) {
            m_sourceSize = queryVhdxSize(path);
            if (m_sourceSize == 0)
                m_sourceSize = QFileInfo(path).size();
        } else {
            m_sourceSize = QFileInfo(path).size();
        }
        updateSizeInfo();
    }
}

void RaidMemberDialog::onCreateFile()
{
    int type = m_sourceTypeCombo->currentData().toInt();
    bool isVhdx = (type == (int)LunSourceType::VhdxVhd);

    QString filter = isVhdx
        ? tr("VHD/VHDX Files (*.vhdx *.vhd);;All Files (*)")
        : tr("Disk Images (*.img *.raw *.bin);;All Files (*)");
    QString title = isVhdx ? tr("Create Dynamic VHD/VHDX") : tr("Create Empty File");

    QString path = QFileDialog::getSaveFileName(this, title, QString(), filter);
    if (path.isEmpty()) return;

    quint64 sizeBytes = askFileSize(this);
    if (sizeBytes == 0) return;

    sizeBytes = (sizeBytes / 512) * 512;
    if (sizeBytes == 0) {
        QMessageBox::warning(this, tr("Error"), tr("Size must be at least 512 bytes"));
        return;
    }

    QString errMsg;
    bool ok = isVhdx ? BackendVhdx::createDynamic(path, sizeBytes, errMsg)
                     : createSparseFile(path, sizeBytes, errMsg);
    if (!ok) {
        QMessageBox::critical(this, tr("Error"),
            tr("Failed to create file:\n%1").arg(errMsg));
        return;
    }

    m_filePathEdit->setText(path);
    m_sourceSize = isVhdx ? queryVhdxSize(path) : sizeBytes;
    if (m_sourceSize == 0) m_sourceSize = sizeBytes;
    updateSizeInfo();
}

void RaidMemberDialog::onRefreshDrives()
{
    int cur = m_diskCombo->currentIndex();
    QString keep = (cur >= 0 && cur < m_drives.size()) ? m_drives[cur].path : QString();
    fillDriveCombo(m_diskCombo, m_drives, keep);
    m_drivesLoaded = true;

    if (m_sourceTypeCombo->currentData().toInt() == (int)LunSourceType::PhysicalDisk) {
        int idx = m_diskCombo->currentIndex();
        m_sourceSize = (idx >= 0 && idx < m_drives.size()) ? m_drives[idx].size : 0;
        updateSizeInfo();
    }
}

void RaidMemberDialog::populateFromConfig(const RaidMemberConfig &config)
{
    int idx = m_sourceTypeCombo->findData((int)config.sourceType);
    if (idx >= 0) m_sourceTypeCombo->setCurrentIndex(idx);

    // Set before the offset text so the offset handler does not overwrite length.
    m_lengthAuto = (config.lengthBytes == 0);

    if (config.sourceType == LunSourceType::PhysicalDisk) {
        fillDriveCombo(m_diskCombo, m_drives, config.path);
        m_drivesLoaded = true;
        int di = m_diskCombo->currentIndex();
        m_sourceSize = (di >= 0 && di < m_drives.size()) ? m_drives[di].size : 0;
    } else {
        m_filePathEdit->setText(config.path);
        if (config.sourceType == LunSourceType::VhdxVhd) {
            m_sourceSize = queryVhdxSize(config.path);
            if (m_sourceSize == 0 && QFileInfo(config.path).exists())
                m_sourceSize = QFileInfo(config.path).size();
        } else {
            QFileInfo fi(config.path);
            if (fi.exists()) m_sourceSize = fi.size();
        }
    }
    m_offsetEdit->setText(QString::number(config.offsetBytes / 512));
    m_lengthEdit->setText(QString::number(config.lengthBytes / 512));
    m_takeOfflineCheck->setChecked(config.takeOffline);
    m_wasFailed = config.failed;
    m_rebuildCheck->setChecked(config.rebuild);
    if (config.failed) {
        m_healthLabel->setText(tr("This member failed and is not used. Replace the disk if "
                                  "needed and tick \"Rebuild\" to bring it back."));
        m_healthLabel->setWordWrap(true);
        m_healthLabel->show();
    }
    updateSizeInfo();
}

void RaidMemberDialog::updateSizeInfo()
{
    m_sizeInfoLabel->setText(QString("%1 (%2 sectors)")
        .arg(PartitionParser::formatSize(m_sourceSize))
        .arg(m_sourceSize / 512));
    recalcEndSector();
}

void RaidMemberDialog::recalcEndSector()
{
    bool ok1, ok2;
    uint64_t offset = m_offsetEdit->text().toULongLong(&ok1);
    uint64_t length = m_lengthEdit->text().toULongLong(&ok2);

    if (ok1 && ok2 && length > 0) {
        uint64_t endSector = offset + length - 1;
        m_endSectorLabel->setText(QString("End sector: %1 (%2)")
            .arg(endSector)
            .arg(PartitionParser::formatSize(length * 512)));
    } else {
        m_endSectorLabel->setText(tr("End sector: ---"));
    }
}

RaidMemberConfig RaidMemberDialog::result() const
{
    RaidMemberConfig cfg;
    cfg.sourceType = (LunSourceType)m_sourceTypeCombo->currentData().toInt();
    if (cfg.sourceType == LunSourceType::PhysicalDisk) {
        int i = m_diskCombo->currentIndex();
        if (i >= 0 && i < m_drives.size())
            cfg.path = m_drives[i].path;
    } else {
        cfg.path = m_filePathEdit->text().trimmed();
    }
    cfg.offsetBytes = m_offsetEdit->text().toULongLong() * 512;
    cfg.lengthBytes = m_lengthEdit->text().toULongLong() * 512;
    cfg.takeOffline = m_takeOfflineCheck->isChecked();
    cfg.rebuild = m_rebuildCheck->isChecked();
    cfg.failed = m_wasFailed && !cfg.rebuild;
    return cfg;
}

// ═══════════════════════════════════════════════
// LUN DIALOG
// ═══════════════════════════════════════════════
LunDialog::LunDialog(int nextLunId, QWidget *parent) : QDialog(parent)
{
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setupUi();
    m_serialFollow = true;   // a new LUN takes the serial of its source
    onSourceTypeChanged(m_sourceTypeCombo->currentIndex());   // reads the drives
    m_lunIdSpin->setValue(nextLunId);
}

LunDialog::LunDialog(const LunConfig &config, QWidget *parent) : QDialog(parent)
{
    setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    setupUi();
    populateFromConfig(config);
    onSourceTypeChanged(m_sourceTypeCombo->currentIndex());
    m_serialFollow = true;   // from now on only user changes of the source
}

void LunDialog::setupUi()
{
    setWindowTitle(tr("LUN Configuration"));
    setMinimumSize(420, 500);
    setMaximumWidth(520);

    auto *layout = new QVBoxLayout(this);

    // LUN ID and source type
    auto *topForm = new QFormLayout;
    m_lunIdSpin = new QSpinBox;
    m_lunIdSpin->setRange(0, 255);
    topForm->addRow(tr("LUN ID:"), m_lunIdSpin);

    m_sourceTypeCombo = new QComboBox;
    m_sourceTypeCombo->addItem(tr("Physical Disk"), (int)LunSourceType::PhysicalDisk);
    m_sourceTypeCombo->addItem(tr("File Image (raw/img)"), (int)LunSourceType::FileImage);
    m_sourceTypeCombo->addItem(tr("VHD/VHDX"), (int)LunSourceType::VhdxVhd);
    m_sourceTypeCombo->addItem(tr("RAID Array"), (int)LunSourceType::Raid);
    topForm->addRow(tr("Source Type:"), m_sourceTypeCombo);
    layout->addLayout(topForm);

    // Physical disk group — same GroupBox style as File Path group below.
    // ComboBox height is pinned to match QLineEdit so both groups look identical.
    m_diskGroup = new QGroupBox(tr("Physical Disk"));
    auto *diskLayout = new QHBoxLayout(m_diskGroup);
    m_diskCombo = new QComboBox;
    m_diskCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    m_diskCombo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_diskCombo->setMinimumContentsLength(20);
    m_diskCombo->view()->setTextElideMode(Qt::ElideMiddle);
    // Match the natural height of a QLineEdit so the group box is not taller
    // than the File Path group that sits next to it in the stacked layout.
    { QLineEdit probe; m_diskCombo->setFixedHeight(probe.sizeHint().height()); }
    diskLayout->addWidget(m_diskCombo);
    m_refreshBtn = new QPushButton(tr("Refresh"));
    diskLayout->addWidget(m_refreshBtn);
    layout->addWidget(m_diskGroup);

    // File group
    m_fileGroup = new QGroupBox(tr("File Path"));
    auto *fileLayout = new QHBoxLayout(m_fileGroup);
    m_filePathEdit = new QLineEdit;
    fileLayout->addWidget(m_filePathEdit);
    m_browseBtn = new QPushButton(tr("Browse..."));
    fileLayout->addWidget(m_browseBtn);
    m_createBtn = new QPushButton(tr("Create..."));
    m_createBtn->setToolTip(tr("Create a new empty file of a given size (sparse, no zeroing)"));
    fileLayout->addWidget(m_createBtn);
    layout->addWidget(m_fileGroup);

    // Offset and Length (wrapped in a widget so it can be hidden for RAID)
    m_offsetWidget = new QWidget;
    auto *offsetForm = new QFormLayout(m_offsetWidget);
    offsetForm->setContentsMargins(0, 0, 0, 0);
    m_offsetEdit = new QLineEdit("0");
    m_offsetEdit->setToolTip(tr("Offset in sectors (x512 bytes)"));
    offsetForm->addRow(tr("Offset (sectors):"), m_offsetEdit);

    m_lengthEdit = new QLineEdit("0");
    m_lengthEdit->setToolTip(tr("Length in sectors (0 = entire source). x512 bytes."));
    offsetForm->addRow(tr("Length (sectors):"), m_lengthEdit);
    setSectorValidator(m_offsetEdit);
    setSectorValidator(m_lengthEdit);

    m_endSectorLabel = new QLabel(tr("End sector: 0"));
    offsetForm->addRow(tr(""), m_endSectorLabel);

    m_sizeInfoLabel = new QLabel;
    offsetForm->addRow(tr("Source size:"), m_sizeInfoLabel);
    layout->addWidget(m_offsetWidget);

    // Action buttons (wrapped for hiding)
    m_actionWidget = new QWidget;
    auto *actionLayout = new QHBoxLayout(m_actionWidget);
    actionLayout->setContentsMargins(0, 0, 0, 0);
    m_wholeBtn = new QPushButton(tr("Whole Disk/File"));
    m_partitionsBtn = new QPushButton(tr("Detect Partitions"));
    actionLayout->addWidget(m_wholeBtn);
    actionLayout->addWidget(m_partitionsBtn);
    actionLayout->addStretch();
    layout->addWidget(m_actionWidget);

    // Partitions table
    m_partTable = new QTableWidget(0, 5);
    m_partTable->setHorizontalHeaderLabels({tr("#"), tr("Type"), tr("Label"),
                                            tr("Start Sector"), tr("Size")});
    m_partTable->horizontalHeader()->setStretchLastSection(true);
    m_partTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_partTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_partTable->setMaximumHeight(150);
    m_partTable->hide();
    layout->addWidget(m_partTable);

    // RAID group (shown only when source type == Raid)
    m_raidGroup = new QGroupBox(tr("RAID Configuration"));
    auto *raidLayout = new QVBoxLayout(m_raidGroup);

    auto *raidTopForm = new QFormLayout;
    m_raidLevelCombo = new QComboBox;
    m_raidLevelCombo->addItem(raidLevelName(RaidLevel::Raid0), (int)RaidLevel::Raid0);
    m_raidLevelCombo->addItem(raidLevelName(RaidLevel::Raid1), (int)RaidLevel::Raid1);
    m_raidLevelCombo->addItem(raidLevelName(RaidLevel::Raid5), (int)RaidLevel::Raid5);
    m_raidLevelCombo->addItem(raidLevelName(RaidLevel::Jbod),  (int)RaidLevel::Jbod);
    raidTopForm->addRow(tr("RAID Level:"), m_raidLevelCombo);
    raidLayout->addLayout(raidTopForm);

    m_raidStripeSizeCombo = new QComboBox;
    m_raidStripeSizeCombo->addItem(tr("1 KB"),   QVariant(1024u));
    m_raidStripeSizeCombo->addItem(tr("2 KB"),   QVariant(2048u));
    m_raidStripeSizeCombo->addItem(tr("4 KB"),   QVariant(4096u));
    m_raidStripeSizeCombo->addItem(tr("8 KB"),   QVariant(8192u));
    m_raidStripeSizeCombo->addItem(tr("16 KB"),  QVariant(16384u));
    m_raidStripeSizeCombo->addItem(tr("32 KB"),  QVariant(32768u));
    m_raidStripeSizeCombo->addItem(tr("64 KB"),  QVariant(65536u));
    m_raidStripeSizeCombo->addItem(tr("128 KB"), QVariant(131072u));
    m_raidStripeSizeCombo->addItem(tr("256 KB"), QVariant(262144u));
    m_raidStripeSizeCombo->addItem(tr("512 KB"), QVariant(524288u));
    m_raidStripeSizeCombo->addItem(tr("1 MB"),   QVariant(1048576u));
    m_raidStripeSizeCombo->setCurrentIndex(m_raidStripeSizeCombo->findData(65536u)); // default 64 KB
    m_raidStripeSizeRow = new QWidget;
    { auto *l = new QHBoxLayout(m_raidStripeSizeRow);
      l->setContentsMargins(0,0,0,0);
      l->addWidget(new QLabel(tr("Stripe Size:")));
      l->addWidget(m_raidStripeSizeCombo);
      l->addStretch(); }
    raidLayout->addWidget(m_raidStripeSizeRow);

    m_raidLayoutCombo = new QComboBox;
    m_raidLayoutCombo->addItem(raid5LayoutName(Raid5Layout::LeftAsymmetric),
                               (int)Raid5Layout::LeftAsymmetric);
    m_raidLayoutCombo->addItem(raid5LayoutName(Raid5Layout::LeftSymmetric),
                               (int)Raid5Layout::LeftSymmetric);
    m_raidLayoutCombo->addItem(raid5LayoutName(Raid5Layout::RightAsymmetric),
                               (int)Raid5Layout::RightAsymmetric);
    m_raidLayoutCombo->addItem(raid5LayoutName(Raid5Layout::RightSymmetric),
                               (int)Raid5Layout::RightSymmetric);
    m_raidLayoutRow = new QWidget;
    { auto *l = new QHBoxLayout(m_raidLayoutRow);
      l->setContentsMargins(0,0,0,0);
      l->addWidget(new QLabel(tr("Parity Layout:")));
      l->addWidget(m_raidLayoutCombo);
      l->addStretch(); }
    m_raidLayoutRow->hide(); // hidden for RAID 0/1
    raidLayout->addWidget(m_raidLayoutRow);

    m_raidCacheNote = new QLabel(tr("RAID 0, 1 and 5 use a write cache: a write is confirmed to the initiator "
                                    "before it reaches the disks. If the computer loses power or the program "
                                    "crashes, that data is LOST and the file system on the volume may be "
                                    "damaged. Use a UPS."));
    m_raidCacheNote->setWordWrap(true);
    raidLayout->addWidget(m_raidCacheNote);

    // Members table
    m_raidMembersTable = new QTableWidget(0, 5);
    m_raidMembersTable->setHorizontalHeaderLabels({tr("#"), tr("Type"), tr("Path"),
                                                   tr("Offset (sect.)"), tr("Length (sect.)")});
    m_raidMembersTable->horizontalHeader()->setStretchLastSection(true);
    m_raidMembersTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_raidMembersTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_raidMembersTable->setMinimumHeight(100);
    raidLayout->addWidget(m_raidMembersTable);

    auto *raidBtnLayout = new QHBoxLayout;
    m_raidAddBtn    = new QPushButton(tr("Add Member..."));
    m_raidEditBtn   = new QPushButton(tr("Edit..."));
    m_raidRemoveBtn = new QPushButton(tr("Remove"));
    raidBtnLayout->addWidget(m_raidAddBtn);
    raidBtnLayout->addWidget(m_raidEditBtn);
    raidBtnLayout->addWidget(m_raidRemoveBtn);
    raidBtnLayout->addStretch();
    raidLayout->addLayout(raidBtnLayout);

    // Stripe size and parity layout are irrelevant for RAID 1 and JBOD
    connect(m_raidLevelCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this](int idx) {
        int level = m_raidLevelCombo->itemData(idx).toInt();
        bool isRaid1 = (level == (int)RaidLevel::Raid1);
        bool isRaid5 = (level == (int)RaidLevel::Raid5);
        bool isJbod  = (level == (int)RaidLevel::Jbod);
        m_raidStripeSizeRow->setVisible(!isRaid1 && !isJbod);
        m_raidLayoutRow->setVisible(isRaid5);
        m_raidCacheNote->setVisible(!isJbod);

        // RAID 5 members use direct I/O: stripes must be multiples of 4 KB.
        // Disable the 1 KB / 2 KB entries and move off them if selected.
        if (auto *model = qobject_cast<QStandardItemModel *>(m_raidStripeSizeCombo->model())) {
            for (int i = 0; i < m_raidStripeSizeCombo->count(); ++i) {
                bool tooSmall = m_raidStripeSizeCombo->itemData(i).toUInt() < 4096;
                model->item(i)->setEnabled(!(isRaid5 && tooSmall));
            }
        }
        if (isRaid5 && m_raidStripeSizeCombo->currentData().toUInt() < 4096)
            m_raidStripeSizeCombo->setCurrentIndex(m_raidStripeSizeCombo->findData(65536u));
    });
    connect(m_raidAddBtn, &QPushButton::clicked, this, &LunDialog::onRaidAddMember);
    connect(m_raidEditBtn, &QPushButton::clicked, this, &LunDialog::onRaidEditMember);
    connect(m_raidRemoveBtn, &QPushButton::clicked, this, &LunDialog::onRaidRemoveMember);
    connect(m_raidMembersTable, &QTableWidget::cellDoubleClicked,
            this, [this](int row, int) { Q_UNUSED(row); onRaidEditMember(); });

    m_raidGroup->hide();
    layout->addWidget(m_raidGroup);

    // Serial number
    auto *serialForm = new QFormLayout;
    m_serialEdit = new QLineEdit;
    m_serialEdit->setPlaceholderText(tr("e.g. SN1234567890  (optional)"));
    m_serialEdit->setMaxLength(20);
    serialForm->addRow(tr("Serial Number:"), m_serialEdit);
    layout->addLayout(serialForm);

    // ReadOnly
    m_readOnlyCheck = new QCheckBox(tr("Read Only"));
    layout->addWidget(m_readOnlyCheck);

    // Take offline
    m_takeOfflineCheck = new QCheckBox(tr("Take disk offline (recommended)"));
    m_takeOfflineCheck->setChecked(true);
    m_takeOfflineCheck->setToolTip(tr(
        "Lock, dismount and take the disk offline in Windows before serving it via iSCSI.\n"
        "Prevents Windows from writing to the disk (NTFS journal, dirty bit) while it is in use.\n"
        "Recommended for both read-only and read-write LUNs backed by a physical disk or VHDX."));
    layout->addWidget(m_takeOfflineCheck);

    // Buttons
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, [this]() {
        int srcType = m_sourceTypeCombo->currentData().toInt();
        if (srcType == (int)LunSourceType::Raid) {
            int level = m_raidLevelCombo->currentData().toInt();
            int minMembers = (level == (int)RaidLevel::Raid5) ? 3
                           : (level == (int)RaidLevel::Jbod)  ? 2 : 2;
            if (m_raidMembers.size() < minMembers) {
                QMessageBox::warning(this, tr("Error"),
                    tr("%1 requires at least %2 members")
                        .arg(m_raidLevelCombo->currentText())
                        .arg(minMembers));
                return;
            }
            // The same source twice in one array (e.g. a RAID 0 over one disk
            // listed twice) silently corrupts data. Overlap against other LUNs
            // is checked by the main window, which sees the whole config.
            for (int i = 0; i < m_raidMembers.size(); ++i) {
                for (int j = i + 1; j < m_raidMembers.size(); ++j) {
                    if (m_raidMembers[i].path.compare(m_raidMembers[j].path,
                                                      Qt::CaseInsensitive) == 0) {
                        QMessageBox::warning(this, tr("Error"),
                            tr("Members %1 and %2 use the same source:\n%3")
                                .arg(i).arg(j).arg(m_raidMembers[i].path));
                        return;
                    }
                }
            }
        } else {
            if (srcType == (int)LunSourceType::PhysicalDisk) {
                int idx = m_diskCombo->currentIndex();
                if (idx < 0 || idx >= m_drives.size()) {
                    QMessageBox::warning(this, tr("Error"), tr("No physical disk selected"));
                    return;
                }
                if (!confirmDiskChoice(this, m_drives[idx]))
                    return;
            } else if (m_filePathEdit->text().trimmed().isEmpty()) {
                QMessageBox::warning(this, tr("Error"), tr("File path cannot be empty"));
                return;
            }
            if (!validateSectorRange(this, m_offsetEdit, m_lengthEdit, m_sourceSize))
                return;
        }
        accept();
    });
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    layout->addWidget(buttons);

    // Connections
    connect(m_sourceTypeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &LunDialog::onSourceTypeChanged);
    connect(m_diskCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx >= 0 && idx < m_drives.size()) {
            m_sourceSize = m_drives[idx].size;
            updateSizeInfo();
        }
        updateAutoSerial();
        m_partTable->hide();
        m_partTable->setRowCount(0);
    });
    // Browse/Create set the path through setText, so this covers them too.
    connect(m_filePathEdit, &QLineEdit::textChanged, this, &LunDialog::updateAutoSerial);
    // A serial typed by hand is kept; clearing the field hands it back to
    // the source (filled again on the next source change).
    connect(m_serialEdit, &QLineEdit::textEdited, this, [this](const QString &text) {
        m_serialTyped = !text.trimmed().isEmpty();
    });
    connect(m_browseBtn, &QPushButton::clicked, this, &LunDialog::onBrowseFile);
    connect(m_createBtn, &QPushButton::clicked, this, &LunDialog::onCreateFile);
    connect(m_refreshBtn, &QPushButton::clicked, this, &LunDialog::onRefreshDrives);
    connect(m_wholeBtn, &QPushButton::clicked, this, &LunDialog::onWholeDevice);
    connect(m_partitionsBtn, &QPushButton::clicked, this, &LunDialog::onDetectPartitions);
    connect(m_partTable, &QTableWidget::cellClicked, this, &LunDialog::onPartitionSelected);
    connect(m_offsetEdit, &QLineEdit::textChanged, this, [this]() {
        // Follow the offset with "rest of source" only while the length was
        // not set explicitly (by hand or from a partition): tweaking the
        // offset of a selected partition must not stretch it to end of disk.
        if (m_lengthAuto && m_sourceSize > 0) {
            bool ok;
            uint64_t offset = m_offsetEdit->text().toULongLong(&ok);
            if (ok) {
                uint64_t totalSectors = m_sourceSize / 512;
                uint64_t newLength = (offset < totalSectors) ? totalSectors - offset : 0;
                m_lengthEdit->blockSignals(true);
                m_lengthEdit->setText(QString::number(newLength));
                m_lengthEdit->blockSignals(false);
            }
        }
        recalcEndSector();
    });
    connect(m_lengthEdit, &QLineEdit::textEdited, this, [this]() { m_lengthAuto = false; });
    connect(m_lengthEdit, &QLineEdit::textChanged, this, &LunDialog::recalcEndSector);

}

void LunDialog::onSourceTypeChanged(int index)
{
    int type = m_sourceTypeCombo->itemData(index).toInt();
    bool isRaid = (type == (int)LunSourceType::Raid);
    if (type == (int)LunSourceType::PhysicalDisk && !m_drivesLoaded)
        onRefreshDrives();

    m_diskGroup->setVisible(!isRaid && type == (int)LunSourceType::PhysicalDisk);
    m_fileGroup->setVisible(!isRaid && type != (int)LunSourceType::PhysicalDisk);
    // Create button: available for file image and VHD/VHDX
    m_createBtn->setVisible(!isRaid && (type == (int)LunSourceType::FileImage ||
                                        type == (int)LunSourceType::VhdxVhd));
    m_offsetWidget->setVisible(!isRaid);
    m_actionWidget->setVisible(!isRaid);
    m_partTable->hide();
    m_partTable->setRowCount(0);
    m_raidGroup->setVisible(isRaid);

    bool diskBacked = !isRaid && (type == (int)LunSourceType::PhysicalDisk ||
                                  type == (int)LunSourceType::VhdxVhd);
    m_takeOfflineCheck->setVisible(diskBacked);

    // The path is kept on purpose: switching type back and forth while
    // editing a LUN must not lose what was configured. The serial follows the
    // source unless it was typed by hand.
    updateAutoSerial();

    adjustSize();
}

// Serial derived from the source: the drive's own serial for a physical disk,
// the file name (without extension) for an image or VHD/VHDX, none for RAID
// (the server then reports a stable per-target/LUN hash). The serial is sent
// as ASCII (VPD 0x80, also shown as the product ID), so characters outside
// [A-Za-z0-9._-] become '_'; a name with nothing usable gives no serial.
QString LunDialog::autoSerial() const
{
    const int type = m_sourceTypeCombo->currentData().toInt();
    if (type == (int)LunSourceType::PhysicalDisk) {
        const int idx = m_diskCombo->currentIndex();
        if (idx >= 0 && idx < m_drives.size() && !m_drives[idx].missing)
            return m_drives[idx].serialNumber.left(20);
        return QString();
    }
    if (type != (int)LunSourceType::FileImage && type != (int)LunSourceType::VhdxVhd)
        return QString();

    const QString name = QFileInfo(m_filePathEdit->text().trimmed()).completeBaseName();
    QString out;
    for (const QChar c : name) {
        const ushort u = c.unicode();
        const bool ok = (u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z')
                     || (u >= '0' && u <= '9') || u == '.' || u == '-' || u == '_';
        if (ok)
            out += c;
        else if (!out.endsWith('_'))
            out += '_';
    }
    while (out.startsWith('_')) out.remove(0, 1);
    out = out.left(20);
    while (out.endsWith('_')) out.chop(1);
    return out;
}

void LunDialog::updateAutoSerial()
{
    if (m_serialFollow && !m_serialTyped)
        m_serialEdit->setText(autoSerial());
}

void LunDialog::onBrowseFile()
{
    int type = m_sourceTypeCombo->currentData().toInt();
    QString filter;
    if (type == (int)LunSourceType::VhdxVhd) {
        filter = tr("VHD/VHDX Files (*.vhd *.vhdx);;All Files (*)");
    } else {
        filter = tr("Disk Images (*.img *.raw *.bin *.iso);;All Files (*)");
    }

    QString path = QFileDialog::getOpenFileName(this, tr("Select File"), QString(), filter);
    if (!path.isEmpty()) {
        m_filePathEdit->setText(path);
        if (type == (int)LunSourceType::VhdxVhd) {
            m_sourceSize = queryVhdxSize(path);
            if (m_sourceSize == 0)
                m_sourceSize = QFileInfo(path).size(); // fallback
        } else {
            m_sourceSize = QFileInfo(path).size();
        }
        updateSizeInfo();
    }
}

void LunDialog::onCreateFile()
{
    int type = m_sourceTypeCombo->currentData().toInt();
    bool isVhdx = (type == (int)LunSourceType::VhdxVhd);

    QString filter = isVhdx
        ? tr("VHD/VHDX Files (*.vhdx *.vhd);;All Files (*)")
        : tr("Disk Images (*.img *.raw *.bin);;All Files (*)");
    QString title = isVhdx ? tr("Create Dynamic VHD/VHDX") : tr("Create Empty File");

    QString path = QFileDialog::getSaveFileName(this, title, QString(), filter);
    if (path.isEmpty()) return;

    quint64 sizeBytes = askFileSize(this);
    if (sizeBytes == 0) return;

    sizeBytes = (sizeBytes / 512) * 512;
    if (sizeBytes == 0) {
        QMessageBox::warning(this, tr("Error"), tr("Size must be at least 512 bytes"));
        return;
    }

    QString errMsg;
    bool ok = isVhdx ? BackendVhdx::createDynamic(path, sizeBytes, errMsg)
                     : createSparseFile(path, sizeBytes, errMsg);
    if (!ok) {
        QMessageBox::critical(this, tr("Error"),
            tr("Failed to create file:\n%1").arg(errMsg));
        return;
    }

    m_filePathEdit->setText(path);
    m_sourceSize = isVhdx ? queryVhdxSize(path) : sizeBytes;
    if (m_sourceSize == 0) m_sourceSize = sizeBytes;
    m_lengthAuto = true;
    m_lengthEdit->setText(QString::number(m_sourceSize / 512));
    m_offsetEdit->setText("0");
    updateSizeInfo();
}

void LunDialog::onRefreshDrives()
{
    int cur = m_diskCombo->currentIndex();
    QString keep = (cur >= 0 && cur < m_drives.size()) ? m_drives[cur].path : QString();
    fillDriveCombo(m_diskCombo, m_drives, keep);
    m_drivesLoaded = true;

    if (m_sourceTypeCombo->currentData().toInt() == (int)LunSourceType::PhysicalDisk) {
        int idx = m_diskCombo->currentIndex();
        m_sourceSize = (idx >= 0 && idx < m_drives.size()) ? m_drives[idx].size : 0;
        updateSizeInfo();
        // The combo was refilled with signals blocked: follow a changed
        // selection (or the first fill of a new LUN), not a mere refresh.
        const QString now = (idx >= 0 && idx < m_drives.size()) ? m_drives[idx].path : QString();
        if (keep.isEmpty() || now.compare(keep, Qt::CaseInsensitive) != 0)
            updateAutoSerial();
    }
}

void LunDialog::onWholeDevice()
{
    m_lengthAuto = true;
    m_offsetEdit->setText("0");

    int srcType = m_sourceTypeCombo->currentData().toInt();
    uint64_t totalSectors = 0;

    if (srcType == (int)LunSourceType::PhysicalDisk) {
        int idx = m_diskCombo->currentIndex();
        if (idx >= 0 && idx < m_drives.size()) {
            totalSectors = m_drives[idx].size / 512;
            m_sourceSize = m_drives[idx].size;
        }
    } else {
        QString path = m_filePathEdit->text();
        if (!path.isEmpty()) {
            if (srcType == (int)LunSourceType::VhdxVhd) {
                m_sourceSize = queryVhdxSize(path);
                if (m_sourceSize == 0)
                    m_sourceSize = QFileInfo(path).size();
            } else {
                m_sourceSize = QFileInfo(path).size();
            }
            totalSectors = m_sourceSize / 512;
        }
    }

    m_lengthEdit->setText(QString::number(totalSectors));
    updateSizeInfo();
}

void LunDialog::onDetectPartitions()
{
    QString path;
    int srcType = m_sourceTypeCombo->currentData().toInt();

    if (srcType == (int)LunSourceType::PhysicalDisk) {
        int idx = m_diskCombo->currentIndex();
        if (idx >= 0 && idx < m_drives.size()) {
            path = m_drives[idx].path;
        }
    } else {
        path = m_filePathEdit->text();
    }

    if (path.isEmpty()) {
        QMessageBox::warning(this, tr("Error"), tr("No source selected"));
        return;
    }

    auto partitions = runOffGuiThread([path] { return PartitionParser::parseFromPath(path); });
    if (partitions.isEmpty()) {
        QMessageBox::information(this, tr("Partitions"), tr("No partitions found"));
        return;
    }

    m_partTable->setRowCount(partitions.size());
    for (int i = 0; i < partitions.size(); ++i) {
        const auto &p = partitions[i];
        m_partTable->setItem(i, 0, new QTableWidgetItem(QString::number(p.index)));
        m_partTable->setItem(i, 1, new QTableWidgetItem(p.type));
        m_partTable->setItem(i, 2, new QTableWidgetItem(p.label));
        m_partTable->setItem(i, 3, new QTableWidgetItem(QString::number(p.startSector)));
        m_partTable->setItem(i, 4, new QTableWidgetItem(PartitionParser::formatSize(p.sizeBytes)));

        // Store data for selection
        m_partTable->item(i, 0)->setData(Qt::UserRole, (qulonglong)p.startSector);
        m_partTable->item(i, 0)->setData(Qt::UserRole + 1, (qulonglong)p.sectorCount);
    }

    m_partTable->show();
    m_partTable->resizeColumnsToContents();
}

void LunDialog::onPartitionSelected(int row)
{
    if (row < 0 || row >= m_partTable->rowCount()) return;

    uint64_t startSector = m_partTable->item(row, 0)->data(Qt::UserRole).toULongLong();
    uint64_t sectorCount = m_partTable->item(row, 0)->data(Qt::UserRole + 1).toULongLong();

    m_lengthAuto = false;   // partition length is explicit
    m_offsetEdit->setText(QString::number(startSector));
    m_lengthEdit->setText(QString::number(sectorCount));
    recalcEndSector();
}

void LunDialog::recalcEndSector()
{
    bool ok1, ok2;
    uint64_t offset = m_offsetEdit->text().toULongLong(&ok1);
    uint64_t length = m_lengthEdit->text().toULongLong(&ok2);

    if (ok1 && ok2 && length > 0) {
        uint64_t endSector = offset + length - 1;
        m_endSectorLabel->setText(QString("End sector: %1 (%2)")
            .arg(endSector)
            .arg(PartitionParser::formatSize(length * 512)));
    } else {
        m_endSectorLabel->setText("End sector: ---");
    }
}

void LunDialog::updateSizeInfo()
{
    m_sizeInfoLabel->setText(QString("%1 (%2 sectors)")
        .arg(PartitionParser::formatSize(m_sourceSize))
        .arg(m_sourceSize / 512));
    recalcEndSector();
}

void LunDialog::onRaidAddMember()
{
    RaidMemberDialog dlg(this);
    if (dlg.exec() == QDialog::Accepted) {
        m_raidMembers.append(dlg.result());
        refreshRaidMembersTable();
    }
}

void LunDialog::onRaidEditMember()
{
    int row = m_raidMembersTable->currentRow();
    if (row < 0 || row >= m_raidMembers.size()) return;
    RaidMemberDialog dlg(m_raidMembers[row], this);
    if (dlg.exec() == QDialog::Accepted) {
        m_raidMembers[row] = dlg.result();
        refreshRaidMembersTable();
    }
}

void LunDialog::onRaidRemoveMember()
{
    int row = m_raidMembersTable->currentRow();
    if (row >= 0 && row < m_raidMembers.size()) {
        m_raidMembers.removeAt(row);
        refreshRaidMembersTable();
    }
}

void LunDialog::refreshRaidMembersTable()
{
    m_raidMembersTable->setRowCount(m_raidMembers.size());
    for (int i = 0; i < m_raidMembers.size(); ++i) {
        const auto &m = m_raidMembers[i];
        m_raidMembersTable->setItem(i, 0, new QTableWidgetItem(QString::number(i)));
        m_raidMembersTable->setItem(i, 1, new QTableWidgetItem(lunSourceTypeName(m.sourceType)));
        m_raidMembersTable->setItem(i, 2, new QTableWidgetItem(
            m.path + (m.rebuild ? tr("  [rebuild]") : m.failed ? tr("  [FAILED]") : QString())));
        m_raidMembersTable->setItem(i, 3, new QTableWidgetItem(
            m.offsetBytes > 0 ? QString::number(m.offsetBytes / 512) : QString("0")));
        m_raidMembersTable->setItem(i, 4, new QTableWidgetItem(
            m.lengthBytes > 0 ? QString::number(m.lengthBytes / 512) : tr("full")));
    }
    m_raidMembersTable->resizeColumnToContents(0);
    m_raidMembersTable->resizeColumnToContents(1);
    m_raidMembersTable->resizeColumnToContents(3);
    m_raidMembersTable->resizeColumnToContents(4);
}

void LunDialog::populateFromConfig(const LunConfig &config)
{
    m_lunIdSpin->setValue(config.lunId);

    int typeIdx = m_sourceTypeCombo->findData((int)config.sourceType);
    if (typeIdx >= 0) m_sourceTypeCombo->setCurrentIndex(typeIdx);

    if (config.sourceType == LunSourceType::Raid) {
        // Populate RAID config
        int levelIdx = m_raidLevelCombo->findData((int)config.raidConfig.level);
        if (levelIdx >= 0) m_raidLevelCombo->setCurrentIndex(levelIdx);

        int stripeIdx = m_raidStripeSizeCombo->findData(config.raidConfig.stripeSize);
        if (stripeIdx >= 0) m_raidStripeSizeCombo->setCurrentIndex(stripeIdx);

        int layoutIdx = m_raidLayoutCombo->findData((int)config.raidConfig.layout);
        if (layoutIdx >= 0) m_raidLayoutCombo->setCurrentIndex(layoutIdx);

        m_raidMembers = config.raidConfig.members;
        refreshRaidMembersTable();
    } else if (config.sourceType == LunSourceType::PhysicalDisk) {
        // Keeps the configured path even if the disk is missing right now,
        // instead of silently falling back to the first disk in the list.
        fillDriveCombo(m_diskCombo, m_drives, config.path);
        m_drivesLoaded = true;
        int di = m_diskCombo->currentIndex();
        m_sourceSize = (di >= 0 && di < m_drives.size()) ? m_drives[di].size : 0;
    } else {
        m_filePathEdit->setText(config.path);
        if (config.sourceType == LunSourceType::VhdxVhd) {
            m_sourceSize = queryVhdxSize(config.path);
            if (m_sourceSize == 0 && QFileInfo(config.path).exists())
                m_sourceSize = QFileInfo(config.path).size();
        } else {
            QFileInfo fi(config.path);
            if (fi.exists()) m_sourceSize = fi.size();
        }
    }

    if (config.sourceType != LunSourceType::Raid) {
        // Set before the offset text so the offset handler does not overwrite length.
        m_lengthAuto = (config.lengthBytes == 0);
        m_offsetEdit->setText(QString::number(config.offsetBytes / 512));
        m_lengthEdit->setText(QString::number(config.lengthBytes / 512));
    }
    m_readOnlyCheck->setChecked(config.readOnly);
    m_takeOfflineCheck->setChecked(config.takeOffline);
    // An existing LUN keeps its serial until the user changes the source
    // (m_serialFollow is still off here).
    m_serialEdit->setText(config.serialNumber);

    updateSizeInfo();
}

LunConfig LunDialog::result() const
{
    LunConfig cfg;
    cfg.lunId = m_lunIdSpin->value();
    cfg.sourceType = (LunSourceType)m_sourceTypeCombo->currentData().toInt();

    if (cfg.sourceType == LunSourceType::Raid) {
        cfg.path.clear();
        cfg.offsetBytes = 0;
        cfg.lengthBytes = 0;
        cfg.raidConfig.level = (RaidLevel)m_raidLevelCombo->currentData().toInt();
        cfg.raidConfig.stripeSize = m_raidStripeSizeCombo->currentData().toUInt();
        cfg.raidConfig.layout = (Raid5Layout)m_raidLayoutCombo->currentData().toInt();
        cfg.raidConfig.members = m_raidMembers;
    } else {
        if (cfg.sourceType == LunSourceType::PhysicalDisk) {
            int idx = m_diskCombo->currentIndex();
            if (idx >= 0 && idx < m_drives.size())
                cfg.path = m_drives[idx].path;
        } else {
            cfg.path = m_filePathEdit->text().trimmed();
        }
        cfg.offsetBytes = m_offsetEdit->text().toULongLong() * 512;
        cfg.lengthBytes = m_lengthEdit->text().toULongLong() * 512;
    }

    cfg.readOnly = m_readOnlyCheck->isChecked();
    cfg.takeOffline = m_takeOfflineCheck->isChecked();
    cfg.serialNumber = m_serialEdit->text().trimmed();

    return cfg;
}
