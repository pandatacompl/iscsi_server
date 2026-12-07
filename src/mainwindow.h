#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QMainWindow>
#include <QTreeWidget>
#include <QTableWidget>
#include <QPlainTextEdit>
#include <QComboBox>
#include <QSpinBox>
#include <QPushButton>
#include <QLabel>
#include <QSplitter>
#include <QSystemTrayIcon>
#include <QJsonObject>
#include <QTimer>
#include "iscsiserver.h"
#include "targetconfig.h"

class MainWindow : public QMainWindow {
    Q_OBJECT
public:
    explicit MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

    // Settings → "Allow only one instance" (QSettings, default on). Read at
    // startup by main(); a change takes effect at the next start.
    static bool singleInstanceSetting();

    // Shows the window, also from the tray (a second instance asks for it).
    void bringToFront();

private slots:
    // Target management
    void onAddTarget();
    void onEditTarget();
    void onDeleteTarget();
    void onTargetSelectionChanged();

    // LUN management
    void onAddLun();
    void onEditLun();
    void onDeleteLun();

    // Server
    void onStartStop();
    void onServerStarted();
    void onServerStopped();

    // Log
    void appendLog(const QString &msg);
    void onClearLog();

    // Config
    void onSaveConfig();
    void onLoadConfig();

    // About
    void onAbout();

    // Tray
    void onTrayActivated(QSystemTrayIcon::ActivationReason reason);

    // RAID health: polls running arrays, records failed / rebuilt members in
    // the config and shows the state in the LUN table.
    void onHealthTimer();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void stopServerForQuit();
    void setupUi();
    void setupTray();
    void refreshTargetList();
    void refreshLunTable();
    QString currentTargetIqn() const;

    // Call after m_targets was modified. Applies it to the running server;
    // on failure restores `previous` (UI and, best effort, server) and
    // returns false. On success the config is autosaved.
    bool commitChange(const QMap<QString, TargetConfig> &previous);

    // Returns a description of the first pair of LUNs / RAID members that use
    // overlapping ranges of the same source (writable on at least one side),
    // or an empty string if there is none.
    static QString findOverlap(const QMap<QString, TargetConfig> &targets);

    // Config persistence
    QJsonObject configToJson() const;
    bool writeConfigFile(const QString &path, QString &errorMsg) const;
    bool readConfigFile(const QString &path, QString &errorMsg, QStringList &warnings);
    static QString autosavePath();
    void autosave();

    // Server
    iSCSIServer *m_server;

    // Config
    QMap<QString, TargetConfig> m_targets;

    // UI elements
    QTreeWidget *m_targetTree;
    QPushButton *m_addTargetBtn;
    QPushButton *m_editTargetBtn;
    QPushButton *m_deleteTargetBtn;

    QTableWidget *m_lunTable;
    QPushButton *m_addLunBtn;
    QPushButton *m_editLunBtn;
    QPushButton *m_deleteLunBtn;

    QComboBox *m_ipEdit;
    QSpinBox *m_portSpin;
    QPushButton *m_startStopBtn;
    QLabel *m_statusLabel;
    QLabel *m_sessionsLabel;

    QPlainTextEdit *m_logView;
    QPushButton *m_clearLogBtn;

    QTimer *m_healthTimer = nullptr;
    QMap<QString, QString> m_lunHealth;   // "iqn/lunId" -> status text for the LUN table
    QString lunHealthText(const QString &iqn, const LunConfig &l) const;

    QSystemTrayIcon *m_trayIcon = nullptr;
    bool m_forceQuit = false;
};

#endif // MAINWINDOW_H
