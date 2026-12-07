#include <QApplication>
#include <QDir>
#include <QStandardPaths>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageBox>
#include <QSettings>
#include "mainwindow.h"
#include "raidstate.h"
#include "version.h"

#ifdef Q_OS_WIN
#include <windows.h>
#endif

// Name of the pipe a second instance uses to bring the running one forward.
static const char kInstancePipe[] = "PANDATA_iSCSITargetServer";

// True if another instance of the program is running. Every instance holds
// the mutex (also one that allows several), so a later one always sees it.
static bool anotherInstanceRunning()
{
#ifdef Q_OS_WIN
    // Global\: also instances started in other sessions (RDP, another user),
    // which would compete for the same disks and port. Creating a Global
    // object needs a privilege admins have; fall back to the session.
    HANDLE h = CreateMutexW(nullptr, FALSE, L"Global\\PANDATA_iSCSITargetServer");
    if (!h)
        h = CreateMutexW(nullptr, FALSE, L"Local\\PANDATA_iSCSITargetServer");
    // The handle is kept open until the process exits.
    return h && GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return false;
#endif
}

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    app.setApplicationName("iSCSI Target Server");
    app.setApplicationVersion(ISCSI_VERSION_STR);
    app.setOrganizationName("iSCSI-Target");

    // Unclean-stop flags of RAID 1 / 5 arrays, next to the configuration
    // (same folder as config.json, see MainWindow::autosavePath).
    RaidState::setPath(QDir(QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation))
                           .filePath(QStringLiteral("raid_state.json")));

    const bool another = anotherInstanceRunning();
    if (another && MainWindow::singleInstanceSetting()) {
#ifdef Q_OS_WIN
        AllowSetForegroundWindow(ASFW_ANY);   // let the running one take the focus
#endif
        QLocalSocket s;
        s.connectToServer(kInstancePipe);
        // The connection itself is the request; nothing is written (a write
        // the other side never reads can block this process at exit).
        if (s.waitForConnected(2000)) {
            s.abort();
        } else {
            QMessageBox::information(nullptr, QObject::tr("iSCSI Target Server"),
                QObject::tr("iSCSI Target Server is already running."));
        }
        return 0;
    }

    // Apply dark style
    app.setStyleSheet(R"(
        QMainWindow, QDialog {
            background-color: #2b2b2b;
            color: #d4d4d4;
        }
        QGroupBox {
            border: 1px solid #555;
            border-radius: 4px;
            margin-top: 8px;
            padding-top: 16px;
            font-weight: bold;
            color: #d4d4d4;
        }
        QGroupBox::title {
            subcontrol-origin: margin;
            left: 10px;
            padding: 0 3px;
        }
        QTreeWidget, QTableWidget {
            background-color: #1e1e1e;
            color: #d4d4d4;
            border: 1px solid #444;
            alternate-background-color: #252525;
            selection-background-color: #264f78;
            gridline-color: #333;
        }
        QHeaderView::section {
            background-color: #333;
            color: #d4d4d4;
            padding: 4px;
            border: 1px solid #444;
        }
        /* Header strip to the right of the last column (when columns do not
           fill the width) and the top-left corner button of tables. */
        QHeaderView {
            background-color: #333;
            border: none;
        }
        QTableCornerButton::section {
            background-color: #333;
            border: 1px solid #444;
        }
        QPushButton {
            background-color: #3c3c3c;
            color: #d4d4d4;
            border: 1px solid #555;
            border-radius: 3px;
            padding: 5px 15px;
            min-width: 60px;
        }
        QPushButton:hover {
            background-color: #505050;
        }
        QPushButton:pressed {
            background-color: #264f78;
        }
        QPushButton:disabled {
            color: #666;
            background-color: #2b2b2b;
        }
        QLineEdit, QSpinBox, QComboBox {
            background-color: #1e1e1e;
            color: #d4d4d4;
            border: 1px solid #444;
            border-radius: 3px;
            padding: 4px;
        }
        QComboBox::drop-down {
            subcontrol-origin: padding;
            subcontrol-position: top right;
            width: 20px;
            border-left: 1px solid #444;
            border-top-right-radius: 3px;
            border-bottom-right-radius: 3px;
        }
        QComboBox::down-arrow {
            image: url(:/resources/arrow_down.svg);
            width: 10px;
            height: 6px;
        }
        QComboBox QAbstractItemView {
            background-color: #1e1e1e;
            color: #d4d4d4;
            selection-background-color: #264f78;
        }
        QLabel {
            color: #d4d4d4;
        }
        QCheckBox {
            color: #d4d4d4;
        }
        QCheckBox::indicator {
            width: 16px;
            height: 16px;
        }
        QMenuBar {
            background-color: #333;
            color: #d4d4d4;
        }
        QMenuBar::item:selected {
            background-color: #264f78;
        }
        QMenu {
            background-color: #2b2b2b;
            color: #d4d4d4;
            border: 1px solid #555;
        }
        QMenu::item:selected {
            background-color: #264f78;
        }
        QSplitter::handle {
            background-color: #444;
        }
        QScrollBar:vertical {
            background-color: #1e1e1e;
            width: 12px;
        }
        QScrollBar::handle:vertical {
            background-color: #555;
            min-height: 20px;
            border-radius: 3px;
        }
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {
            height: 0px;
        }
        QScrollBar:horizontal {
            background-color: #1e1e1e;
            height: 12px;
        }
        QScrollBar::handle:horizontal {
            background-color: #555;
            min-width: 20px;
            border-radius: 3px;
        }
        QScrollBar::add-line:horizontal, QScrollBar::sub-line:horizontal {
            width: 0px;
        }
        QScrollBar::add-page, QScrollBar::sub-page {
            background: none;
        }
        QAbstractScrollArea::corner {
            background-color: #1e1e1e;
            border: none;
        }
    )");

    MainWindow w;
    w.show();

    // The first instance answers later ones by showing its window (it may be
    // hidden in the tray).
    QLocalServer instanceServer;
    if (!another) {
        QLocalServer::removeServer(kInstancePipe);
        if (instanceServer.listen(kInstancePipe)) {
            QObject::connect(&instanceServer, &QLocalServer::newConnection, &w, [&]() {
                while (QLocalSocket *c = instanceServer.nextPendingConnection()) {
                    c->abort();
                    c->deleteLater();
                    w.bringToFront();
                }
            });
        }
    }

    return app.exec();
}
