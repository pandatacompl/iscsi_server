#pragma once
// Single source of the version: the program (About, QApplication), the exe version resource
// (iSCSITarget.rc includes this file) and the installer (build.ps1 -Installer reads it).

#define ISCSI_VERSION_MAJOR 0
#define ISCSI_VERSION_MINOR 0
#define ISCSI_VERSION_PATCH 3
#define ISCSI_VERSION_STR   "0.0.3"
