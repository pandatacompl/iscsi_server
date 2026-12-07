QT += core gui widgets network concurrent

TARGET = iSCSITarget
TEMPLATE = app
CONFIG += c++17

DEFINES += QT_DEPRECATED_WARNINGS
DEFINES += UNICODE _UNICODE

win32 {
    LIBS += -ladvapi32 -lkernel32 -lcrypt32
    # icon, version info and the UAC manifest (requireAdministrator); version from src/version.h
    RC_FILE = iSCSITarget.rc
    OTHER_FILES += iSCSITarget.manifest
}

SOURCES += \
    src/main.cpp \
    src/mainwindow.cpp \
    src/iscsiserver.cpp \
    src/iscsisession.cpp \
    src/iscsipdu.cpp \
    src/lunmanager.cpp \
    src/persistentreservation.cpp \
    src/backend_physical.cpp \
    src/backend_file.cpp \
    src/backend_vhdx.cpp \
    src/backend_raid.cpp \
    src/scsihandler.cpp \
    src/dialogs.cpp \
    src/partitionparser.cpp \
    src/winutil.cpp \
    src/licensesdialog.cpp

RESOURCES += resources.qrc

HEADERS += \
    src/mainwindow.h \
    src/iscsiserver.h \
    src/iscsisession.h \
    src/iscsipdu.h \
    src/lunmanager.h \
    src/persistentreservation.h \
    src/ibackend.h \
    src/backend_physical.h \
    src/backend_file.h \
    src/backend_vhdx.h \
    src/backend_raid.h \
    src/scsihandler.h \
    src/targetconfig.h \
    src/dialogs.h \
    src/partitionparser.h \
    src/raidstate.h \
    src/writebackcache.h \
    src/winutil.h \
    src/licensesdialog.h \
    src/version.h
