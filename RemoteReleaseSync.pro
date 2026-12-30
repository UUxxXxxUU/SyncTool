QT += widgets network

CONFIG += c++17
TEMPLATE = app
TARGET = RemoteReleaseSync
INCLUDEPATH += third_party/spdlog/include
msvc:QMAKE_CXXFLAGS += /utf-8

SOURCES += \
    src/configmanager.cpp \
    src/diagnostics.cpp \
    src/remotedebugger.cpp \
    src/remotetroubleshoot.cpp \
    src/memmonitor.cpp \
    src/memagentclient.cpp \
    src/memsymbolizer.cpp \
    src/memreportgenerator.cpp \
    src/processpickerdialog.cpp \
    src/memmonitordialog.cpp \
    src/networkhostdialog.cpp \
    src/main.cpp \
    src/mainwindow.cpp \
    src/themes.cpp \
    src/feedbackdialog.cpp \
    src/feedbackdesk.cpp \
    src/shortcutmanager.cpp \
    src/synccompletiontoast.cpp \
    src/syncplan.cpp \
    src/syncworker.cpp \
    src/syncactivityindicator.cpp \
    src/processresources.cpp \
    src/resourceusagedialog.cpp \
    src/networkresources.cpp

HEADERS += \
    src/appearance.h \
    src/roundedwindow.h \
    src/downloadprogress.h \
    third_party/qt-frameless-window/FramelessWindow.hpp \
    src/appconfig.h \
    src/configmanager.h \
    src/diagnostics.h \
    src/dumpdialog.h \
    src/vsdebugdialog.h \
    src/remotedebugger.h \
    src/remotetroubleshoot.h \
    src/memmonitor.h \
    src/memagentclient.h \
    src/memsymbolizer.h \
    src/memreportgenerator.h \
    src/processpickerdialog.h \
    src/memmonitordialog.h \
    src/networkhostdialog.h \
    src/mainwindow.h \
    src/themes.h \
    src/feedbackdialog.h \
    src/feedbackdesk.h \
    src/shortcutmanager.h \
    src/synccompletiontoast.h \
    src/syncplan.h \
    src/syncworker.h \
    src/syncactivityindicator.h \
    src/processresources.h \
    src/resourceusagedialog.h \
    src/networkresources.h

RESOURCES += resources/app.qrc

FORMS += \
    src/mainwindow.ui \
    src/preferencesdialog.ui \
    src/remotedebugger.ui \
    src/synccompletiontoast.ui \
    src/syncruledialog.ui \
    src/usagetipsdialog.ui \
    src/recentcopypreview.ui \
    src/updatedialog.ui

win32:RC_FILE = resources/app.rc
win32:LIBS += -lMpr -lShell32 -lUser32 -lGdi32 -lOle32 -lVersion -lWintrust -lCrypt32 -lIphlpapi -lWs2_32 -lAdvapi32 -lPsapi
win32-g++:LIBS += -lbcrypt
