# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.25)

project(nimbusphotos VERSION 0.1.0 LANGUAGES CXX)

set(QT_MIN_VERSION "6.8.0")
set(KF_MIN_VERSION "6.8.0")

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(ECM ${KF_MIN_VERSION} REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})

include(KDEInstallDirs)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)
include(ECMQmlModule)
include(ECMAddTests)
include(FeatureSummary)

find_package(Qt6 ${QT_MIN_VERSION} REQUIRED COMPONENTS
    Core
    Gui
    Qml
    Quick
    QuickControls2
    Network
    Sql
    Multimedia
    Widgets
    Test
)

find_package(KF6 ${KF_MIN_VERSION} REQUIRED COMPONENTS
    Kirigami
    I18n
    CoreAddons
    Config
    Notifications
    KIO
    Crash
    DBusAddons
    IconThemes
)

find_package(Qt6Keychain REQUIRED)
set_package_properties(Qt6Keychain PROPERTIES
    DESCRIPTION "Secure credential storage (Secret Service / KWallet)"
    TYPE REQUIRED)

find_package(OpenSSL REQUIRED)
set_package_properties(OpenSSL PROPERTIES
    DESCRIPTION "Crypto primitives for SRP authentication"
    TYPE REQUIRED)

find_package(KF6KirigamiAddons QUIET)
set_package_properties(KF6KirigamiAddons PROPERTIES
    DESCRIPTION "Additional Kirigami components (runtime QML dependency)"
    TYPE RUNTIME)

add_subdirectory(src)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

install(PROGRAMS org.thescruggs.nimbusphotos.desktop DESTINATION ${KDE_INSTALL_APPDIR})
install(FILES org.thescruggs.nimbusphotos.metainfo.xml DESTINATION ${KDE_INSTALL_METAINFODIR})
install(FILES nimbusphotos.notifyrc DESTINATION ${KDE_INSTALL_KNOTIFYRCDIR})

feature_summary(WHAT ALL INCLUDE_QUIET_PACKAGES FATAL_ON_MISSING_REQUIRED_PACKAGES)
