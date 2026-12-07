#include "mainwindow.h"
#include "dialogs.h"
#include "partitionparser.h"
#include "winutil.h"
#include "licensesdialog.h"
#include "version.h"
#include <QPushButton>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QGroupBox>
#include <QSplitter>
#include <QHeaderView>
#include <QMessageBox>
#include <QFileDialog>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QDateTime>
#include <QMenuBar>
#include <QMenu>
#include <QAction>
#include <QApplication>
#include <QStyle>
#include <QDialog>
#include <QFrame>
#include <QDialogButtonBox>
#include <QTextBrowser>
#include <QNetworkInterface>
#include <QCloseEvent>
#include <QSystemTrayIcon>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSettings>
#include <QDir>
#include <QSet>

MainWindow::MainWindow(QWidget *parent)
    : QMainWindow(parent)
    , m_server(new iSCSIServer(this))
{
    setupUi();

    connect(m_server, &iSCSIServer::logMessage, this, &MainWindow::appendLog);
    connect(m_server, &iSCSIServer::serverStarted, this, &MainWindow::onServerStarted);
    connect(m_server, &iSCSIServer::serverStopped, this, &MainWindow::onServerStopped);
    connect(m_server, &iSCSIServer::sessionCountChanged, this, [this](int count) {
        m_sessionsLabel->setText(QString("Sessions: %1").arg(count));
    });
    // Recorded at once (not only by the 2 s health poll, which does not run
    // once the server has stopped): a member that failed while the array
    // was closing must not come back as Active with stale data.
    connect(m_server, &iSCSIServer::raidMemberFailed, this,
            [this](const QString &iqn, quint64 lunId, int member) {
        auto t = m_targets.find(iqn);
        if (t == m_targets.end()) return;
        for (LunConfig &l : t->luns) {
            if (l.lunId != lunId || l.sourceType != LunSourceType::Raid) continue;
            if (member < 0 || member >= l.raidConfig.members.size()) return;
            RaidMemberConfig &mc = l.raidConfig.members[member];
            if (mc.failed && !mc.rebuild) return;
            mc.failed = true;
            mc.rebuild = false;
            appendLog(QString("RAID member failed: %1 / LUN %2 member %3 (%4). The array runs "
                              "degraded; replace the disk and mark it for rebuild.")
                      .arg(iqn).arg(lunId).arg(member).arg(mc.path));
            autosave();
            refreshLunTable();
            return;
        }
    });

    setWindowTitle(tr("PANDATA iSCSI Target Server"));
    resize(1150, 820);
    setupTray();

    m_healthTimer = new QTimer(this);
    m_healthTimer->setInterval(2000);
    connect(m_healthTimer, &QTimer::timeout, this, &MainWindow::onHealthTimer);
    m_healthTimer->start();

    if (!WinUtil::isElevated()) {
        appendLog("Warning: not running as Administrator. Physical disks and VHD/VHDX "
                  "cannot be opened; file images still work.");
    }

    // Restore the last configuration (autosaved on every change).
    const QString autoPath = autosavePath();
    if (QFile::exists(autoPath)) {
        QString err;
        QStringList warnings;
        if (readConfigFile(autoPath, err, warnings)) {
            appendLog("Configuration restored from " + autoPath);
            for (const QString &w : warnings)
                appendLog("Warning: " + w);
        } else {
            appendLog(QString("Could not restore configuration from %1: %2").arg(autoPath, err));
        }
    }
}

MainWindow::~MainWindow()
{
    // Normally already stopped in closeEvent; this covers other exit paths.
    // The failure handler autosaves by itself when a member is recorded.
    stopServerForQuit();
}

void MainWindow::setupUi()
{
    auto *central = new QWidget;
    setCentralWidget(central);
    auto *mainLayout = new QVBoxLayout(central);

    // ─── Menu bar ───
    auto *fileMenu = menuBar()->addMenu(tr("&File"));
    fileMenu->addAction(tr("&Save Config..."), this, &MainWindow::onSaveConfig);
    fileMenu->addAction(tr("&Load Config..."), this, &MainWindow::onLoadConfig);
    fileMenu->addSeparator();
    fileMenu->addAction(tr("E&xit"), this, [this]() {
        m_forceQuit = true;
        close();
    });

    auto *settingsMenu = menuBar()->addMenu(tr("&Settings"));
    QAction *singleAct = settingsMenu->addAction(tr("Allow only one &instance"));
    singleAct->setCheckable(true);
    singleAct->setChecked(singleInstanceSetting());
    singleAct->setToolTip(tr("A second copy of the program would open the same disks; "
                             "starting it shows this window instead."));
    settingsMenu->setToolTipsVisible(true);
    connect(singleAct, &QAction::toggled, this, [this](bool on) {
        QSettings().setValue(QStringLiteral("singleInstance"), on);
        appendLog(on ? QStringLiteral("Only one instance allowed (from the next start).")
                     : QStringLiteral("Several instances allowed (from the next start)."));
    });

    auto *helpMenu = menuBar()->addMenu(tr("&Help"));
    helpMenu->addAction(tr("&Licenses..."), this, [this]() { showLicensesDialog(this); });
    helpMenu->addAction(tr("&About..."), this, &MainWindow::onAbout);

    // ─── Top: Targets + LUNs ───
    auto *topSplitter = new QSplitter(Qt::Horizontal);

    // Left: Targets
    auto *targetGroup = new QGroupBox(tr("Targets"));
    auto *targetLayout = new QVBoxLayout(targetGroup);

    m_targetTree = new QTreeWidget;
    m_targetTree->setHeaderLabels({tr("IQN"), tr("CHAP"), tr("LUNs")});
    m_targetTree->setRootIsDecorated(false);
    m_targetTree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_targetTree->header()->setStretchLastSection(false);
    m_targetTree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    targetLayout->addWidget(m_targetTree);

    auto *targetBtnLayout = new QHBoxLayout;
    m_addTargetBtn = new QPushButton(tr("Add Target"));
    m_editTargetBtn = new QPushButton(tr("Edit"));
    m_deleteTargetBtn = new QPushButton(tr("Delete"));
    m_editTargetBtn->setEnabled(false);
    m_deleteTargetBtn->setEnabled(false);
    targetBtnLayout->addWidget(m_addTargetBtn);
    targetBtnLayout->addWidget(m_editTargetBtn);
    targetBtnLayout->addWidget(m_deleteTargetBtn);
    targetBtnLayout->addStretch();
    targetLayout->addLayout(targetBtnLayout);

    topSplitter->addWidget(targetGroup);

    // Right: LUNs for selected target
    auto *lunGroup = new QGroupBox(tr("LUNs"));
    auto *lunLayout = new QVBoxLayout(lunGroup);

    m_lunTable = new QTableWidget(0, 7);
    m_lunTable->setHorizontalHeaderLabels({tr("LUN"), tr("Type"), tr("Path"),
                                           tr("Offset"), tr("Length"), tr("RO"), tr("Status")});
    m_lunTable->horizontalHeader()->setStretchLastSection(false);
    m_lunTable->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    m_lunTable->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_lunTable->setSelectionMode(QAbstractItemView::SingleSelection);
    m_lunTable->setEditTriggers(QAbstractItemView::NoEditTriggers);
    lunLayout->addWidget(m_lunTable);

    auto *lunBtnLayout = new QHBoxLayout;
    m_addLunBtn = new QPushButton(tr("Add LUN"));
    m_editLunBtn = new QPushButton(tr("Edit"));
    m_deleteLunBtn = new QPushButton(tr("Delete"));
    m_addLunBtn->setEnabled(false);
    m_editLunBtn->setEnabled(false);
    m_deleteLunBtn->setEnabled(false);
    lunBtnLayout->addWidget(m_addLunBtn);
    lunBtnLayout->addWidget(m_editLunBtn);
    lunBtnLayout->addWidget(m_deleteLunBtn);
    lunBtnLayout->addStretch();
    lunLayout->addLayout(lunBtnLayout);

    topSplitter->addWidget(lunGroup);
    topSplitter->setStretchFactor(0, 2);
    topSplitter->setStretchFactor(1, 3);
    mainLayout->addWidget(topSplitter, 3);

    // ─── Server controls ───
    auto *serverGroup = new QGroupBox(tr("Server"));
    auto *serverLayout = new QHBoxLayout(serverGroup);

    serverLayout->addWidget(new QLabel(tr("IP:")));
    m_ipEdit = new QComboBox;
    m_ipEdit->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    m_ipEdit->addItem(tr("0.0.0.0  (all interfaces)"), QStringLiteral("0.0.0.0"));
    m_ipEdit->addItem(tr("127.0.0.1  (localhost)"), QStringLiteral("127.0.0.1"));
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        if (!(iface.flags() & QNetworkInterface::IsUp)) continue;
        if (iface.flags() & QNetworkInterface::IsLoopBack) continue;
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol) continue;
            QString ip = entry.ip().toString();
            QString label = QString("%1  (%2)").arg(ip, iface.humanReadableName());
            m_ipEdit->addItem(label, ip);
        }
    }
    m_ipEdit->setCurrentIndex(0);
    serverLayout->addWidget(m_ipEdit);

    serverLayout->addWidget(new QLabel(tr("Port:")));
    m_portSpin = new QSpinBox;
    m_portSpin->setRange(1, 65535);
    m_portSpin->setValue(3260);
    m_portSpin->setFixedWidth(80);
    serverLayout->addWidget(m_portSpin);

    m_startStopBtn = new QPushButton(tr("Start"));
    m_startStopBtn->setFixedWidth(100);
    m_startStopBtn->setStyleSheet(
        "QPushButton { background-color: #4CAF50; color: white; font-weight: bold; "
        "border-radius: 4px; padding: 6px; }"
        "QPushButton:hover { background-color: #45a049; }"
    );
    serverLayout->addWidget(m_startStopBtn);

    m_statusLabel = new QLabel(tr("Stopped"));
    m_statusLabel->setStyleSheet("QLabel { color: #888; font-weight: bold; }");
    serverLayout->addWidget(m_statusLabel);

    m_sessionsLabel = new QLabel(tr("Sessions: 0"));
    serverLayout->addWidget(m_sessionsLabel);

    serverLayout->addStretch();
    mainLayout->addWidget(serverGroup);

    // ─── Log ───
    auto *logGroup = new QGroupBox(tr("Event Log"));
    auto *logLayout = new QVBoxLayout(logGroup);

    m_logView = new QPlainTextEdit;
    m_logView->setReadOnly(true);
    // Bounded: the server runs for days and logs every login and SCSI error.
    m_logView->setMaximumBlockCount(5000);
    m_logView->setFont(QFont("Consolas", 9));
    m_logView->setStyleSheet("QPlainTextEdit { background-color: #1e1e1e; color: #d4d4d4; }");
    logLayout->addWidget(m_logView);

    auto *logBtnLayout = new QHBoxLayout;
    m_clearLogBtn = new QPushButton(tr("Clear Log"));
    logBtnLayout->addWidget(m_clearLogBtn);
    logBtnLayout->addStretch();
    logLayout->addLayout(logBtnLayout);

    mainLayout->addWidget(logGroup, 2);

    // ─── Connections ───
    connect(m_addTargetBtn, &QPushButton::clicked, this, &MainWindow::onAddTarget);
    connect(m_editTargetBtn, &QPushButton::clicked, this, &MainWindow::onEditTarget);
    connect(m_deleteTargetBtn, &QPushButton::clicked, this, &MainWindow::onDeleteTarget);
    connect(m_targetTree, &QTreeWidget::itemSelectionChanged, this, &MainWindow::onTargetSelectionChanged);

    connect(m_addLunBtn, &QPushButton::clicked, this, &MainWindow::onAddLun);
    connect(m_editLunBtn, &QPushButton::clicked, this, &MainWindow::onEditLun);
    connect(m_deleteLunBtn, &QPushButton::clicked, this, &MainWindow::onDeleteLun);

    connect(m_startStopBtn, &QPushButton::clicked, this, &MainWindow::onStartStop);
    connect(m_clearLogBtn, &QPushButton::clicked, this, &MainWindow::onClearLog);

    connect(m_targetTree, &QTreeWidget::itemDoubleClicked, this, [this](QTreeWidgetItem *, int) {
        onEditTarget();
    });
    connect(m_lunTable, &QTableWidget::cellDoubleClicked, this, [this](int, int) {
        onEditLun();
    });
    // Connected once here (it used to be reconnected on every table refresh,
    // piling up duplicate handlers).
    connect(m_lunTable, &QTableWidget::itemSelectionChanged, this, [this]() {
        bool hasSel = m_lunTable->currentRow() >= 0;
        m_editLunBtn->setEnabled(hasSel);
        m_deleteLunBtn->setEnabled(hasSel);
    });
}

// ═══════════════════════════════════════════════
// TARGET MANAGEMENT
// ═══════════════════════════════════════════════
void MainWindow::onAddTarget()
{
    QString base = QStringLiteral("iqn.2021-06.pl.com.pandata:dev");
    int nextNum = 1;
    for (auto it = m_targets.cbegin(); it != m_targets.cend(); ++it) {
        const QString &iqn = it.key();
        if (iqn.startsWith(base)) {
            bool ok;
            int n = iqn.mid(base.length()).toInt(&ok);
            if (ok && n >= nextNum)
                nextNum = n + 1;
        }
    }

    TargetDialog dlg(base + QString::number(nextNum), this);
    if (dlg.exec() != QDialog::Accepted) return;

    TargetConfig cfg = dlg.result();
    if (m_targets.contains(cfg.iqn)) {
        QMessageBox::warning(this, tr("Error"), tr("Target with this IQN already exists"));
        return;
    }

    const auto previous = m_targets;
    m_targets[cfg.iqn] = cfg;
    refreshTargetList();
    if (commitChange(previous))
        appendLog(QString("Target added: %1").arg(cfg.iqn));
}

void MainWindow::onEditTarget()
{
    QString iqn = currentTargetIqn();
    if (iqn.isEmpty()) return;

    TargetDialog dlg(m_targets[iqn], this);
    if (dlg.exec() != QDialog::Accepted) return;

    TargetConfig newCfg = dlg.result();

    if (newCfg.iqn != iqn && m_targets.contains(newCfg.iqn)) {
        QMessageBox::warning(this, tr("Error"), tr("Target with this IQN already exists"));
        return;
    }

    const auto previous = m_targets;
    if (newCfg.iqn != iqn) {
        // IQN changed - need to re-key
        TargetConfig old = m_targets.take(iqn);
        newCfg.luns = old.luns; // Preserve LUNs
        m_targets[newCfg.iqn] = newCfg;
    } else {
        m_targets[iqn].chap = newCfg.chap;
        m_targets[iqn].vendorId = newCfg.vendorId;
    }

    refreshTargetList();
    commitChange(previous);
}

void MainWindow::onDeleteTarget()
{
    QString iqn = currentTargetIqn();
    if (iqn.isEmpty()) return;

    if (QMessageBox::question(this, tr("Delete Target"),
            tr("Delete target '%1' and all its LUNs?").arg(iqn)) != QMessageBox::Yes)
        return;

    const auto previous = m_targets;
    m_targets.remove(iqn);
    refreshTargetList();
    refreshLunTable();
    // Previously not applied live: a deleted target kept being served.
    if (commitChange(previous))
        appendLog(QString("Target deleted: %1").arg(iqn));
}

void MainWindow::onTargetSelectionChanged()
{
    bool hasSel = !currentTargetIqn().isEmpty();
    m_editTargetBtn->setEnabled(hasSel);
    m_deleteTargetBtn->setEnabled(hasSel);
    m_addLunBtn->setEnabled(hasSel);
    refreshLunTable();
}

// ═══════════════════════════════════════════════
// LUN MANAGEMENT
// ═══════════════════════════════════════════════
void MainWindow::onAddLun()
{
    QString iqn = currentTargetIqn();
    if (iqn.isEmpty()) return;

    int nextLunId = 0;
    for (const auto &existing : m_targets[iqn].luns) {
        if (existing.lunId >= (uint64_t)nextLunId)
            nextLunId = (int)existing.lunId + 1;
    }

    LunDialog dlg(nextLunId, this);
    if (dlg.exec() != QDialog::Accepted) return;

    LunConfig cfg = dlg.result();

    // Check for duplicate LUN ID
    for (const auto &existing : m_targets[iqn].luns) {
        if (existing.lunId == cfg.lunId) {
            QMessageBox::warning(this, tr("Error"),
                tr("LUN %1 already exists in this target").arg(cfg.lunId));
            return;
        }
    }

    auto candidate = m_targets;
    candidate[iqn].luns.append(cfg);
    QString overlap = findOverlap(candidate);
    if (!overlap.isEmpty()) {
        QMessageBox::warning(this, tr("Error"), overlap);
        return;
    }

    const auto previous = m_targets;
    m_targets = candidate;
    refreshTargetList();
    refreshLunTable();
    if (commitChange(previous))
        appendLog(QString("LUN %1 added to %2: %3").arg(cfg.lunId).arg(iqn, cfg.path));
}

static bool sameMemberSource(const RaidMemberConfig &a, const RaidMemberConfig &b)
{
    return a.sourceType == b.sourceType
        && a.path.compare(b.path, Qt::CaseInsensitive) == 0
        && a.offsetBytes == b.offsetBytes && a.lengthBytes == b.lengthBytes;
}

// RAID member health that changed while the LUN dialog was open (`before` =
// what the dialog was given, `live` = the config now) is carried into the
// dialog's result `cfg`, unless the user changed that member's flags in the
// dialog. Otherwise a member that failed meanwhile would come back as Active
// and an array reopened by this edit would use its stale data.
static void keepMemberHealth(const LunConfig &before, const LunConfig &live, LunConfig &cfg)
{
    if (cfg.sourceType != LunSourceType::Raid || live.sourceType != LunSourceType::Raid
        || before.raidConfig.members.size() != live.raidConfig.members.size())
        return;
    const auto &was = before.raidConfig.members;
    const auto &now = live.raidConfig.members;
    for (RaidMemberConfig &m : cfg.raidConfig.members) {
        for (int i = 0; i < was.size(); ++i) {
            if (!sameMemberSource(m, was[i]) || !sameMemberSource(m, now[i])) continue;
            const bool changedMeanwhile = now[i].failed != was[i].failed
                                       || now[i].rebuild != was[i].rebuild;
            const bool userChanged = m.failed != was[i].failed || m.rebuild != was[i].rebuild;
            if (changedMeanwhile && !userChanged) {
                m.failed = now[i].failed;
                m.rebuild = now[i].rebuild;
            }
            break;
        }
    }
}

void MainWindow::onEditLun()
{
    QString iqn = currentTargetIqn();
    if (iqn.isEmpty()) return;

    int row = m_lunTable->currentRow();
    if (row < 0 || row >= m_targets[iqn].luns.size()) return;

    const LunConfig before = m_targets[iqn].luns[row];
    LunDialog dlg(before, this);
    if (dlg.exec() != QDialog::Accepted) return;

    LunConfig cfg = dlg.result();
    // exec() runs an event loop: the health poll and failure reports kept
    // updating member flags in m_targets while the dialog showed its copy.
    if (m_targets.contains(iqn) && row < m_targets[iqn].luns.size())
        keepMemberHealth(before, m_targets[iqn].luns[row], cfg);

    // The ID may have been changed in the dialog: it must stay unique.
    const auto &luns = m_targets[iqn].luns;
    for (int i = 0; i < luns.size(); ++i) {
        if (i != row && luns[i].lunId == cfg.lunId) {
            QMessageBox::warning(this, tr("Error"),
                tr("LUN %1 already exists in this target").arg(cfg.lunId));
            return;
        }
    }

    auto candidate = m_targets;
    candidate[iqn].luns[row] = cfg;
    QString overlap = findOverlap(candidate);
    if (!overlap.isEmpty()) {
        QMessageBox::warning(this, tr("Error"), overlap);
        return;
    }

    const auto previous = m_targets;
    m_targets = candidate;
    refreshTargetList();
    refreshLunTable();
    commitChange(previous);
}

void MainWindow::onDeleteLun()
{
    QString iqn = currentTargetIqn();
    if (iqn.isEmpty()) return;

    int row = m_lunTable->currentRow();
    if (row < 0 || row >= m_targets[iqn].luns.size()) return;

    if (QMessageBox::question(this, tr("Delete LUN"),
            tr("Delete LUN %1?").arg(m_targets[iqn].luns[row].lunId)) != QMessageBox::Yes)
        return;

    const auto previous = m_targets;
    m_targets[iqn].luns.removeAt(row);
    refreshTargetList();
    refreshLunTable();
    commitChange(previous);
}

// ═══════════════════════════════════════════════
// SERVER
// ═══════════════════════════════════════════════
void MainWindow::onStartStop()
{
    if (m_server->isRunning()) {
        m_server->stop();
    } else {
        if (m_targets.isEmpty()) {
            QMessageBox::warning(this, tr("Error"), tr("No targets configured"));
            return;
        }

        // Check all targets have at least one LUN
        for (auto it = m_targets.cbegin(); it != m_targets.cend(); ++it) {
            if (it.value().luns.isEmpty()) {
                QMessageBox::warning(this, tr("Error"),
                    tr("Target '%1' has no LUNs").arg(it.key()));
                return;
            }
        }

        QString overlap = findOverlap(m_targets);
        if (!overlap.isEmpty()) {
            QMessageBox::warning(this, tr("Error"), overlap);
            return;
        }

        // CHAP with an empty secret would accept MD5(id || "" || challenge).
        for (auto it = m_targets.cbegin(); it != m_targets.cend(); ++it) {
            if (it.value().chap.enabled && it.value().chap.secret.isEmpty()) {
                QMessageBox::warning(this, tr("Error"),
                    tr("Target '%1' has CHAP enabled but no secret. "
                       "Enter the secret in Edit Target.").arg(it.key()));
                return;
            }
            if (it.value().chap.enabled && it.value().chap.mutual
                    && it.value().chap.mutualSecret.isEmpty()) {
                QMessageBox::warning(this, tr("Error"),
                    tr("Target '%1' has mutual CHAP enabled but no target secret. "
                       "Enter it in Edit Target.").arg(it.key()));
                return;
            }
        }

        autosave();   // also persists the chosen IP/port

        // Prefer userData (pre-filled IP) over raw display text (which may include interface name)
        QString ip = m_ipEdit->currentData().toString();
        m_server->setTargets(m_targets);
        m_server->start(ip, m_portSpin->value());
    }
}

void MainWindow::onServerStarted()
{
    m_startStopBtn->setText(tr("Stop"));
    m_startStopBtn->setStyleSheet(
        "QPushButton { background-color: #f44336; color: white; font-weight: bold; "
        "border-radius: 4px; padding: 6px; }"
        "QPushButton:hover { background-color: #da190b; }"
    );
    m_statusLabel->setText(tr("Running"));
    m_statusLabel->setStyleSheet("QLabel { color: #4CAF50; font-weight: bold; }");

    m_ipEdit->setEnabled(false);
    m_portSpin->setEnabled(false);
}

void MainWindow::onServerStopped()
{
    m_startStopBtn->setText(tr("Start"));
    m_startStopBtn->setStyleSheet(
        "QPushButton { background-color: #4CAF50; color: white; font-weight: bold; "
        "border-radius: 4px; padding: 6px; }"
        "QPushButton:hover { background-color: #45a049; }"
    );
    m_statusLabel->setText(tr("Stopped"));
    m_statusLabel->setStyleSheet("QLabel { color: #888; font-weight: bold; }");

    m_ipEdit->setEnabled(true);
    m_portSpin->setEnabled(true);
    m_sessionsLabel->setText(tr("Sessions: 0"));
}

// ═══════════════════════════════════════════════
// LOG
// ═══════════════════════════════════════════════
void MainWindow::appendLog(const QString &msg)
{
    QString timestamp = QDateTime::currentDateTime().toString("hh:mm:ss.zzz");
    m_logView->appendHtml(QString("<span style='color:#569cd6;'>%1</span> %2")
                          .arg(timestamp, msg.toHtmlEscaped()));
}

void MainWindow::onClearLog()
{
    m_logView->clear();
}

void MainWindow::onAbout()
{
    QDialog dlg(this);
    dlg.setWindowFlag(Qt::WindowContextHelpButtonHint, false);
    dlg.setWindowTitle(tr("About PANDATA iSCSI Target Server"));
    dlg.setMinimumWidth(500);
    dlg.setMaximumWidth(560);

    auto *layout = new QVBoxLayout(&dlg);
    layout->setSpacing(12);

    // Header
    auto *titleLabel = new QLabel(tr("<h2>PANDATA iSCSI Target Server</h2>Version %1")
                                      .arg(QStringLiteral(ISCSI_VERSION_STR)));
    titleLabel->setAlignment(Qt::AlignCenter);
    layout->addWidget(titleLabel);

    auto *devLabel = new QLabel(
        tr("<p style='text-align:center;'>"
           "Developed by <b>Pandata Sp. z o.o.</b><br>"
           "<a href='https://pandata.com.pl' style='color:#5bc8f5;'>https://pandata.com.pl</a><br>"
           "<a href='mailto:info@pandata.com.pl' style='color:#5bc8f5;'>info@pandata.com.pl</a>"
           "</p>"
           "<p style='text-align:center;'>Copyright &copy; 2026 Pandata Sp. z o.o.<br>"
           "Free software under the GNU General Public License, version 3 or later, "
           "without any warranty.<br>Source code is offered where the program is downloaded: "
           "<a href='https://pandata.com.pl' style='color:#5bc8f5;'>pandata.com.pl</a>.</p>"));
    devLabel->setWordWrap(true);
    devLabel->setAlignment(Qt::AlignCenter);
    devLabel->setOpenExternalLinks(true);
    devLabel->setTextFormat(Qt::RichText);
    layout->addWidget(devLabel);

    // Separator
    auto *line = new QFrame;
    line->setFrameShape(QFrame::HLine);
    line->setFrameShadow(QFrame::Sunken);
    layout->addWidget(line);

    // Components & licenses
    auto *compLabel = new QLabel(tr("<b>Components &amp; Licenses</b>"));
    layout->addWidget(compLabel);

    auto *text = new QTextBrowser;
    text->setOpenExternalLinks(true);
    text->setFrameShape(QFrame::StyledPanel);
    text->setFixedHeight(200);
    text->setHtml(
        "<table width='100%' cellspacing='4'>"
        "<tr><td><b>PANDATA iSCSI Target Server</b></td>"
        "<td>GNU GPL v3 or later &mdash; "
        "<a href='https://www.gnu.org/licenses/gpl-3.0.html'>gnu.org/licenses/gpl-3.0</a></td></tr>"
        "<tr><td><b>Qt Framework 5.14.2</b></td>"
        "<td>GNU LGPL v3 &mdash; "
        "<a href='https://www.gnu.org/licenses/lgpl-3.0.html'>gnu.org/licenses/lgpl-3.0</a>"
        " | <a href='https://download.qt.io/archive/qt/5.14/5.14.2/'>source</a></td></tr>"
        "<tr><td>&nbsp;&nbsp;Qt Core, GUI, Widgets, Network, Concurrent, Svg</td>"
        "<td>GNU LGPL v3, dynamically linked</td></tr>"
        "<tr><td><b>MinGW-w64 GCC 7.3.0 runtime</b></td>"
        "<td>GPL v3 + GCC Runtime Library Exception; winpthreads: MIT</td></tr>"
        "<tr><td><b>Windows APIs</b></td>"
        "<td>VirtDisk, kernel32, advapi32 &mdash; part of Windows, not distributed</td></tr>"
        "</table>"
        "<p>Full license texts: <b>Help &rarr; Licenses</b>.</p>"
    );
    layout->addWidget(text);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok);
    QPushButton *lic = buttons->addButton(tr("Licenses..."), QDialogButtonBox::ActionRole);
    connect(lic, &QPushButton::clicked, &dlg, [&dlg]() { showLicensesDialog(&dlg); });
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    layout->addWidget(buttons);

    dlg.exec();
}

// ═══════════════════════════════════════════════
// CONFIG SAVE/LOAD
// ═══════════════════════════════════════════════
void MainWindow::onSaveConfig()
{
    QString path = QFileDialog::getSaveFileName(this, tr("Save Config"),
        QString(), tr("JSON Files (*.json)"));
    if (path.isEmpty()) return;

    QString err;
    if (!writeConfigFile(path, err)) {
        QMessageBox::warning(this, tr("Error"), tr("Could not save configuration:\n%1").arg(err));
        return;
    }
    appendLog("Configuration saved to " + path);
}

QJsonObject MainWindow::configToJson() const
{
    QJsonArray targetsArr;
    for (auto it = m_targets.cbegin(); it != m_targets.cend(); ++it)
        targetsArr.append(it.value().toJson());

    QJsonObject root;
    root["targets"] = targetsArr;
    // Save the actual IP, not the display text (which includes interface name)
    root["listenIP"] = m_ipEdit->currentData().toString();
    root["listenPort"] = m_portSpin->value();
    return root;
}

bool MainWindow::writeConfigFile(const QString &path, QString &errorMsg) const
{
    // QSaveFile writes to a temp file and renames on commit, so a failed or
    // interrupted save never leaves a truncated config behind.
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        errorMsg = f.errorString();
        return false;
    }
    f.write(QJsonDocument(configToJson()).toJson(QJsonDocument::Indented));
    if (!f.commit()) {
        errorMsg = f.errorString();
        return false;
    }
    return true;
}

bool MainWindow::readConfigFile(const QString &path, QString &errorMsg, QStringList &warnings)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        errorMsg = f.errorString();
        return false;
    }
    QJsonParseError parseError;
    QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &parseError);
    f.close();
    if (parseError.error != QJsonParseError::NoError) {
        errorMsg = tr("Invalid JSON at offset %1: %2")
                   .arg(parseError.offset).arg(parseError.errorString());
        return false;
    }
    if (!doc.isObject()) {
        errorMsg = tr("Root element is not a JSON object");
        return false;
    }

    // Parse into a temporary map: the current config is replaced only if the
    // whole file was read successfully.
    QJsonObject root = doc.object();
    QMap<QString, TargetConfig> loaded;
    for (const auto &v : root["targets"].toArray()) {
        TargetConfig cfg = TargetConfig::fromJson(v.toObject());
        if (cfg.iqn.isEmpty()) {
            warnings << tr("skipped a target with an empty IQN");
            continue;
        }
        if (cfg.chap.secretUnreadable) {
            warnings << tr("target %1: the CHAP secret was encrypted on another computer "
                           "and cannot be read here; enter it again in Edit Target")
                        .arg(cfg.iqn);
        }
        if (cfg.chap.mutualSecretUnreadable) {
            warnings << tr("target %1: the mutual CHAP (target) secret was encrypted on another "
                           "computer and cannot be read here; enter it again in Edit Target")
                        .arg(cfg.iqn);
        }
        if (loaded.contains(cfg.iqn)) {
            warnings << tr("duplicate target %1: only the last one is kept").arg(cfg.iqn);
        }
        QSet<uint64_t> ids;
        for (const auto &l : cfg.luns) {
            if (ids.contains(l.lunId))
                warnings << tr("target %1 has duplicate LUN %2").arg(cfg.iqn).arg(l.lunId);
            ids.insert(l.lunId);
        }
        loaded[cfg.iqn] = cfg;
    }

    QString overlap = findOverlap(loaded);
    if (!overlap.isEmpty())
        warnings << overlap;

    QString loadedIp = root["listenIP"].toString("0.0.0.0");
    int idx = m_ipEdit->findData(loadedIp);
    if (idx >= 0)
        m_ipEdit->setCurrentIndex(idx);
    else
        warnings << tr("listen IP %1 is not available on this machine").arg(loadedIp);
    m_portSpin->setValue(root["listenPort"].toInt(3260));

    m_targets = loaded;
    refreshTargetList();
    refreshLunTable();
    return true;
}

bool MainWindow::singleInstanceSetting()
{
    return QSettings().value(QStringLiteral("singleInstance"), true).toBool();
}

void MainWindow::bringToFront()
{
    show();
    setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    raise();
    activateWindow();
}

QString MainWindow::autosavePath()
{
    QString dir = QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation);
    return QDir(dir).filePath(QStringLiteral("config.json"));
}

void MainWindow::autosave()
{
    QString path = autosavePath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QString err;
    if (!writeConfigFile(path, err))
        appendLog(QString("Autosave to %1 failed: %2").arg(path, err));
}

bool MainWindow::commitChange(const QMap<QString, TargetConfig> &previous)
{
    if (m_server->isRunning()) {
        QString errorMsg;
        if (!m_server->applyTargets(m_targets, errorMsg)) {
            appendLog(QString("Hot-reload error: %1").arg(errorMsg));
            // Keep UI and server in sync: revert the edit and re-apply the
            // previous config (applyTargets may have applied part of it).
            m_targets = previous;
            QString rollbackErr;
            if (!m_server->applyTargets(m_targets, rollbackErr))
                appendLog(QString("Hot-reload rollback failed: %1").arg(rollbackErr));
            refreshTargetList();
            refreshLunTable();
            QMessageBox::warning(this, tr("Hot-reload failed"),
                tr("The change could not be applied to the running server and was reverted:\n%1")
                    .arg(errorMsg));
            return false;
        }
    }
    autosave();
    return true;
}

QString MainWindow::findOverlap(const QMap<QString, TargetConfig> &targets)
{
    struct Extent {
        QString  key;      // normalized source path
        QString  path;
        uint64_t begin;
        uint64_t end;      // exclusive; UINT64_MAX = to end of source
        bool     readOnly;
        QString  owner;
    };
    auto makeEnd = [](uint64_t off, uint64_t len) {
        if (len == 0 || len > UINT64_MAX - off) return UINT64_MAX;
        return off + len;
    };
    auto normalize = [](const QString &p) {
        return QDir::toNativeSeparators(QDir::cleanPath(p)).toLower();
    };

    QList<Extent> extents;
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
        for (const auto &l : it.value().luns) {
            QString owner = QString("%1 / LUN %2").arg(it.key()).arg(l.lunId);
            if (l.sourceType == LunSourceType::Raid) {
                for (int m = 0; m < l.raidConfig.members.size(); ++m) {
                    const auto &mc = l.raidConfig.members[m];
                    extents.append({normalize(mc.path), mc.path, mc.offsetBytes,
                                    makeEnd(mc.offsetBytes, mc.lengthBytes), l.readOnly,
                                    owner + QString(" (member %1)").arg(m)});
                }
            } else {
                extents.append({normalize(l.path), l.path, l.offsetBytes,
                                makeEnd(l.offsetBytes, l.lengthBytes), l.readOnly, owner});
            }
        }
    }

    for (int i = 0; i < extents.size(); ++i) {
        for (int j = i + 1; j < extents.size(); ++j) {
            const Extent &a = extents[i];
            const Extent &b = extents[j];
            if (a.key.isEmpty() || a.key != b.key) continue;
            if (a.readOnly && b.readOnly) continue;          // shared read-only is safe
            if (a.begin < b.end && b.begin < a.end) {
                return tr("%1 and %2 use overlapping ranges of the same source:\n%3\n\n"
                          "Writing through one of them would corrupt the other.")
                       .arg(a.owner, b.owner, a.path);
            }
        }
    }
    return QString();
}

void MainWindow::onLoadConfig()
{
    if (m_server->isRunning()) {
        QMessageBox::warning(this, tr("Error"), tr("Stop the server before loading config"));
        return;
    }

    QString path = QFileDialog::getOpenFileName(this, tr("Load Config"),
        QString(), tr("JSON Files (*.json)"));
    if (path.isEmpty()) return;

    // On any error the current configuration is left untouched (a broken
    // file used to silently wipe it).
    QString err;
    QStringList warnings;
    if (!readConfigFile(path, err, warnings)) {
        QMessageBox::warning(this, tr("Error"), tr("Could not load configuration:\n%1").arg(err));
        return;
    }
    appendLog("Configuration loaded from " + path);
    for (const QString &w : warnings)
        appendLog("Warning: " + w);
    if (!warnings.isEmpty())
        QMessageBox::warning(this, tr("Configuration warnings"), warnings.join("\n\n"));
    autosave();
}

// ═══════════════════════════════════════════════
// UI REFRESH
// ═══════════════════════════════════════════════
void MainWindow::refreshTargetList()
{
    QString selectedIqn = currentTargetIqn();

    // Iterate a copy: setCurrentItem() below emits itemSelectionChanged, and
    // its handlers must not be able to invalidate this loop.
    const QMap<QString, TargetConfig> targets = m_targets;
    m_targetTree->clear();
    for (auto it = targets.cbegin(); it != targets.cend(); ++it) {
        auto *item = new QTreeWidgetItem;
        item->setText(0, it.key());
        item->setText(1, it.value().chap.enabled ? "Yes" : "No");
        item->setText(2, QString::number(it.value().luns.size()));
        item->setData(0, Qt::UserRole, it.key());
        m_targetTree->addTopLevelItem(item);
        if (it.key() == selectedIqn)
            m_targetTree->setCurrentItem(item);
    }
}

void MainWindow::refreshLunTable()
{
    m_lunTable->setRowCount(0);
    m_editLunBtn->setEnabled(false);
    m_deleteLunBtn->setEnabled(false);

    QString iqn = currentTargetIqn();
    // Const lookup: a non-const m_targets[iqn] here detached the map while
    // refreshTargetList() was iterating it (this runs from the tree's
    // selection signal inside that loop), and the loop ran off the end.
    auto targetIt = m_targets.constFind(iqn);
    if (iqn.isEmpty() || targetIt == m_targets.cend()) return;

    const QList<LunConfig> luns = targetIt->luns;
    m_lunTable->setRowCount(luns.size());

    for (int i = 0; i < luns.size(); ++i) {
        const auto &l = luns[i];
        m_lunTable->setItem(i, 0, new QTableWidgetItem(QString::number(l.lunId)));
        m_lunTable->setItem(i, 1, new QTableWidgetItem(
            l.sourceType == LunSourceType::Raid
                ? QString("%1, %2 disks").arg(raidLevelShortName(l.raidConfig.level))
                                         .arg(l.raidConfig.members.size())
                : lunSourceTypeName(l.sourceType)));
        m_lunTable->setItem(i, 2, new QTableWidgetItem(l.path));
        m_lunTable->setItem(i, 3, new QTableWidgetItem(
            QString("%1 sec (%2)").arg(l.offsetBytes / 512)
            .arg(PartitionParser::formatSize(l.offsetBytes))));
        m_lunTable->setItem(i, 4, new QTableWidgetItem(
            l.lengthBytes == 0 ? "Auto" :
            QString("%1 sec (%2)").arg(l.lengthBytes / 512)
            .arg(PartitionParser::formatSize(l.lengthBytes))));
        m_lunTable->setItem(i, 5, new QTableWidgetItem(l.readOnly ? "Yes" : "No"));
        m_lunTable->setItem(i, 6, new QTableWidgetItem(lunHealthText(iqn, l)));
    }

    m_lunTable->resizeColumnsToContents();
}

QString MainWindow::currentTargetIqn() const
{
    auto items = m_targetTree->selectedItems();
    if (items.isEmpty()) return {};
    return items.first()->data(0, Qt::UserRole).toString();
}

// ═══════════════════════════════════════════════
// TRAY
// ═══════════════════════════════════════════════
void MainWindow::setupTray()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        return;

    m_trayIcon = new QSystemTrayIcon(QIcon(":/app.ico"), this);
    m_trayIcon->setToolTip(tr("PANDATA iSCSI Target Server"));

    auto *menu = new QMenu(this);
    auto *showAction = menu->addAction(tr("Show / Hide"), this, [this]() {
        if (isVisible()) hide(); else { show(); raise(); activateWindow(); }
    });
    Q_UNUSED(showAction);
    menu->addSeparator();
    menu->addAction(tr("Quit"), this, [this]() {
        m_forceQuit = true;
        close();
    });

    m_trayIcon->setContextMenu(menu);

    connect(m_trayIcon, &QSystemTrayIcon::activated,
            this, &MainWindow::onTrayActivated);

    m_trayIcon->show();
}

void MainWindow::onTrayActivated(QSystemTrayIcon::ActivationReason reason)
{
    if (reason == QSystemTrayIcon::DoubleClick) {
        if (isVisible()) { hide(); }
        else { show(); raise(); activateWindow(); }
    }
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (!m_forceQuit && m_trayIcon && m_trayIcon->isVisible()) {
        hide();
        m_trayIcon->showMessage(
            tr("PANDATA iSCSI Target Server"),
            tr("Application minimized to tray."),
            QSystemTrayIcon::Information, 2000);
        event->ignore();
        return;
    }

    if (m_server->isRunning() && m_server->sessionCount() > 0) {
        auto answer = QMessageBox::question(this, tr("Quit"),
            tr("%1 iSCSI session(s) are connected and will be dropped.\nQuit anyway?")
                .arg(m_server->sessionCount()));
        if (answer != QMessageBox::Yes) {
            m_forceQuit = false;
            event->ignore();
            return;
        }
    }

    // Stop before the final autosave: closing a RAID 5 array drains its row
    // cache, and a member that fails in that drain must be recorded as failed.
    stopServerForQuit();
    autosave();
    event->accept();
}

// Stops the server while the window still exists and delivers the RAID member
// failure reports that closing the arrays queued (raidMemberFailed is a queued
// call, and after the event loop ends nothing would deliver it: the member
// would stay Active in the config, with stale data, on the next start).
void MainWindow::stopServerForQuit()
{
    if (!m_server->isRunning()) return;
    m_server->stop();
    QCoreApplication::sendPostedEvents(m_server, QEvent::MetaCall);
}

// ═══════════════════════════════════════════════
// RAID HEALTH
// ═══════════════════════════════════════════════
QString MainWindow::lunHealthText(const QString &iqn, const LunConfig &l) const
{
    if (l.sourceType != LunSourceType::Raid) return QString();
    const QString live = m_lunHealth.value(QString("%1/%2").arg(iqn).arg(l.lunId));
    if (!live.isEmpty()) return live;
    // Server stopped: what the config says.
    QStringList parts;
    for (int m = 0; m < l.raidConfig.members.size(); ++m) {
        if (l.raidConfig.members[m].rebuild) parts << tr("member %1 to rebuild").arg(m);
        else if (l.raidConfig.members[m].failed) parts << tr("member %1 failed").arg(m);
    }
    return parts.isEmpty() ? QString() : tr("Degraded: %1").arg(parts.join(", "));
}

void MainWindow::onHealthTimer()
{
    if (!m_server->isRunning()) {
        if (!m_lunHealth.isEmpty()) {
            m_lunHealth.clear();
            refreshLunTable();
        }
        return;
    }

    bool configChanged = false;
    QMap<QString, QString> health;
    for (auto it = m_targets.begin(); it != m_targets.end(); ++it) {
        auto mgr = m_server->lunManager(it.key());
        if (!mgr) continue;
        for (LunConfig &l : it.value().luns) {
            if (l.sourceType != LunSourceType::Raid) continue;
            auto backend = mgr->backend(l.lunId);
            if (!backend) continue;
            const std::vector<int> st = backend->memberStates();
            if ((int)st.size() != l.raidConfig.members.size()) continue;

            QStringList parts;
            const int pct = backend->rebuildPercent();
            for (int m = 0; m < (int)st.size(); ++m) {
                RaidMemberConfig &mc = l.raidConfig.members[m];
                const QString where = QString("%1 / LUN %2 member %3 (%4)")
                                      .arg(it.key()).arg(l.lunId).arg(m).arg(mc.path);
                if (st[m] == IBackend::MemberFailed) {
                    parts << tr("member %1 FAILED").arg(m);
                    if (!mc.failed || mc.rebuild) {
                        mc.failed = true;
                        mc.rebuild = false;
                        configChanged = true;
                        appendLog(QString("RAID member failed: %1. The array runs degraded; "
                                          "replace the disk and mark it for rebuild.").arg(where));
                    }
                } else if (st[m] == IBackend::MemberRebuilding) {
                    parts << (pct >= 0 ? tr("member %1 rebuilding %2%").arg(m).arg(pct)
                                       : tr("member %1 rebuilding").arg(m));
                } else if (mc.failed || mc.rebuild) {
                    mc.failed = false;
                    mc.rebuild = false;
                    configChanged = true;
                    appendLog(QString("RAID member rebuilt: %1").arg(where));
                }
            }
            QString text = parts.isEmpty() ? tr("OK") : tr("Degraded: %1").arg(parts.join(", "));
            // After an unclean stop the parity / mirrors are being checked.
            const int rs = backend->resyncPercent();
            if (rs >= 0)
                text = (parts.isEmpty() ? QString() : text + QStringLiteral(", "))
                       + tr("resyncing %1%").arg(rs);
            health.insert(QString("%1/%2").arg(it.key()).arg(l.lunId), text);
        }
    }

    // The flags are bookkeeping for the next start: the running array already
    // knows, so nothing is applied to the server (a hot-reload ignores them).
    if (configChanged)
        autosave();
    if (configChanged || health != m_lunHealth) {
        m_lunHealth = health;
        // Only the status column changes: keep the selection.
        const QString iqn = currentTargetIqn();
        auto t = m_targets.constFind(iqn);
        if (t != m_targets.cend() && m_lunTable->rowCount() == t->luns.size()) {
            for (int i = 0; i < t->luns.size(); ++i) {
                auto *item = m_lunTable->item(i, 6);
                const QString text = lunHealthText(iqn, t->luns[i]);
                if (!item) m_lunTable->setItem(i, 6, new QTableWidgetItem(text));
                else if (item->text() != text) item->setText(text);
            }
        } else {
            refreshLunTable();
        }
    }
}