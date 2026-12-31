cmake_minimum_required(VERSION 3.16)

project(RemoteReleaseSync VERSION 1.2.2 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)
if (MSVC)
    add_compile_options(/utf-8)
endif()

find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Widgets Network)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Widgets Network)

add_executable(RemoteReleaseSync WIN32
    src/appearance.h
    src/roundedwindow.h
    src/downloadprogress.h
    third_party/qt-frameless-window/FramelessWindow.hpp
    src/appconfig.h
    src/configmanager.cpp
    src/configmanager.h
    src/diagnostics.cpp
    src/diagnostics.h
    src/feedbackdialog.cpp src/feedbackdialog.h
    src/feedbackdesk.cpp src/feedbackdesk.h
    src/remotedebugger.cpp
    src/remotedebugger.h
    src/remotetroubleshoot.cpp
    src/remotetroubleshoot.h
    src/memmonitor.cpp
    src/memmonitor.h
    src/memagentclient.cpp
    src/memagentclient.h
    src/memsymbolizer.cpp
    src/memsymbolizer.h
    src/memreportgenerator.cpp
    src/memreportgenerator.h
    src/processpickerdialog.cpp
    src/processpickerdialog.h
    src/memmonitordialog.cpp
    src/memmonitordialog.h
    src/networkhostdialog.cpp
    src/networkhostdialog.h
    src/remotedebugger.ui
    src/main.cpp
    src/mainwindow.cpp
    src/themes.cpp src/themes.h
    src/shortcutmanager.cpp src/shortcutmanager.h
    src/mainwindow.h
    src/synccompletiontoast.cpp
    src/synccompletiontoast.h
    src/synccompletiontoast.ui
    src/syncplan.cpp
    src/syncplan.h
    src/mainwindow.ui
    src/preferencesdialog.ui
    src/syncruledialog.ui
    src/usagetipsdialog.ui
    src/recentcopypreview.ui
    src/updatedialog.ui
    src/syncworker.cpp
    src/syncworker.h
    src/syncactivityindicator.cpp
    src/syncactivityindicator.h
    src/processresources.cpp
    src/processresources.h
    src/resourceusagedialog.cpp
    src/resourceusagedialog.h
    src/networkresources.cpp
    src/networkresources.h
    resources/app.qrc
)

target_include_directories(RemoteReleaseSync PRIVATE src third_party/spdlog/include)

target_link_libraries(RemoteReleaseSync PRIVATE Qt${QT_VERSION_MAJOR}::Widgets Qt${QT_VERSION_MAJOR}::Network)

if (WIN32)
    target_sources(RemoteReleaseSync PRIVATE resources/app.rc)
    target_link_libraries(RemoteReleaseSync PRIVATE Mpr Shell32 User32 Gdi32 Ole32 Version Wintrust Crypt32 Iphlpapi Ws2_32 Advapi32 Psapi)
    if (TARGET Qt5::WinMain)
        target_link_libraries(RemoteReleaseSync PRIVATE Qt5::WinMain)
    endif()
endif()


if (WIN32)
    # 纯 C++17 静态无依赖原生探针（RrsMemAgent.exe + RrsMemHook64.dll），自动输出到主程序同目录
    add_executable(RrsMemAgent
        agent/RrsMemAgent/RrsMemAgent.cpp
        agent/common/agent_utils.h
    )
    target_link_libraries(RrsMemAgent PRIVATE Kernel32 User32 Psapi Advapi32)
    if (MSVC)
        target_compile_options(RrsMemAgent PRIVATE /utf-8 $<$<CONFIG:Debug>:/MTd> $<$<NOT:$<CONFIG:Debug>>:/MT>)
    endif()

    add_library(RrsMemHook64 SHARED
        agent/RrsMemHook/RrsMemHook64.cpp
        agent/common/agent_utils.h
    )
    target_link_libraries(RrsMemHook64 PRIVATE Kernel32 Psapi Ole32 Advapi32)
    if (MSVC)
        target_compile_options(RrsMemHook64 PRIVATE /utf-8 $<$<CONFIG:Debug>:/MTd> $<$<NOT:$<CONFIG:Debug>>:/MT>)
    endif()

    add_dependencies(RemoteReleaseSync RrsMemAgent RrsMemHook64)
endif()

if (QT_VERSION_MAJOR EQUAL 6)
    qt_finalize_executable(RemoteReleaseSync)
endif()

option(SYNC_BUILD_TESTS "Build synchronization and UI regression tests" OFF)
if (SYNC_BUILD_TESTS)
    enable_testing()
    find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Test)
    add_executable(SyncToolTests
        tests/project-checks.qrc
        tests/sync_tests.cpp
        src/configmanager.cpp src/configmanager.h src/appconfig.h src/appearance.h
        src/diagnostics.cpp src/diagnostics.h
        src/feedbackdialog.cpp src/feedbackdialog.h
        src/feedbackdesk.cpp src/feedbackdesk.h
        src/remotedebugger.cpp src/remotedebugger.h src/remotedebugger.ui
        src/remotetroubleshoot.cpp src/remotetroubleshoot.h
        src/memmonitor.cpp src/memmonitor.h
        src/memagentclient.cpp src/memagentclient.h
        src/memsymbolizer.cpp src/memsymbolizer.h
        src/memreportgenerator.cpp src/memreportgenerator.h
        src/processpickerdialog.cpp src/processpickerdialog.h
        src/memmonitordialog.cpp src/memmonitordialog.h
        src/networkhostdialog.cpp src/networkhostdialog.h
        src/syncplan.cpp src/syncplan.h
        src/syncworker.cpp src/syncworker.h
        src/mainwindow.cpp src/mainwindow.h
        src/themes.cpp src/themes.h
        src/syncactivityindicator.cpp src/syncactivityindicator.h
        src/processresources.cpp src/processresources.h
        src/resourceusagedialog.cpp src/resourceusagedialog.h
        src/networkresources.cpp src/networkresources.h
        src/shortcutmanager.cpp src/shortcutmanager.h
        src/synccompletiontoast.cpp src/synccompletiontoast.h src/synccompletiontoast.ui
        src/mainwindow.ui src/preferencesdialog.ui src/syncruledialog.ui src/usagetipsdialog.ui
        src/recentcopypreview.ui src/updatedialog.ui
        resources/app.qrc)
    target_include_directories(SyncToolTests PRIVATE src third_party/spdlog/include)
    target_link_libraries(SyncToolTests PRIVATE Qt${QT_VERSION_MAJOR}::Test
        Qt${QT_VERSION_MAJOR}::Widgets Qt${QT_VERSION_MAJOR}::Network)
    if (WIN32)
        target_link_libraries(SyncToolTests PRIVATE Mpr Shell32 User32 Gdi32 Ole32 Imm32 Version Wintrust Crypt32 Iphlpapi Ws2_32 Advapi32 Psapi)
    endif()
    if (MSVC)
        target_compile_options(SyncToolTests PRIVATE /bigobj)
    endif()
    add_test(NAME SyncToolTests COMMAND SyncToolTests
        -o "${CMAKE_CURRENT_BINARY_DIR}/SyncToolTests-$<CONFIG>.txt,txt"
        -o "${CMAKE_CURRENT_BINARY_DIR}/SyncToolTests-$<CONFIG>.xml,xunitxml")
    if (WIN32)
        # Qt 5.12 message boxes access native Windows resources when shown.
        set_tests_properties(SyncToolTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=windows")
    else()
        set_tests_properties(SyncToolTests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
    endif()
endif()
