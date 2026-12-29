# SPDX-License-Identifier: GPL-3.0-or-later
# The nimbusphotos executable. It also backs the QML module
# org.thescruggs.nimbusphotos (QML files are compiled into the binary).
# App logic that unit tests need lives in the nimbusapp_core static library.

add_library(nimbusapp_core STATIC)

target_sources(nimbusapp_core
    PRIVATE
        core/accountcontroller.cpp
        core/accountcontroller.h
        core/accountstorage.cpp
        core/accountstorage.h
        core/albumsmodel.cpp
        core/albumsmodel.h
        core/appsettings.cpp
        core/appsettings.h
        core/appcontroller.cpp
        core/appcontroller.h
        core/demolibrary.cpp
        core/demolibrary.h
        core/downloadmanager.cpp
        core/downloadmanager.h
        core/gridrowsmodel.cpp
        core/gridrowsmodel.h
        core/photomodel.cpp
        core/photomodel.h
        core/secretstore.cpp
        core/secretstore.h
        core/streamresolver.cpp
        core/streamresolver.h
        core/syncadapters.cpp
        core/syncadapters.h
        core/syncstatus.cpp
        core/syncstatus.h
        core/thumbnailprovider.cpp
        core/thumbnailprovider.h
        core/thumbnailsource.cpp
        core/thumbnailsource.h
        core/uploadqueue.cpp
        core/uploadqueue.h
        core/viewercontroller.cpp
        core/viewercontroller.h
        core/writecontroller.cpp
        core/writecontroller.h
)

target_include_directories(nimbusapp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/core)
set_target_properties(nimbusapp_core PROPERTIES AUTOMOC ON)
# Lets the QML module's QML_FOREIGN declarations (qmltypes.h) see these types.
qt_extract_metatypes(nimbusapp_core)

target_compile_definitions(nimbusapp_core
    PRIVATE
        TRANSLATION_DOMAIN="nimbusphotos"
)

target_link_libraries(nimbusapp_core
    PUBLIC
        icloud
        store
        sync
        Qt6::Core
        Qt6::Gui
        Qt6::Quick
        KF6::I18n
        KF6::ConfigCore
        KF6::CoreAddons
    PRIVATE
        Qt6Keychain::Qt6Keychain
        KF6::Notifications
        KF6::KIOCore
        KF6::KIOGui
)

# Developer mode --fake-icloud: a scripted iCloud and CDN built on the test
# fakes in tests/icloud (no network). Off by default so release builds and
# packages never contain it; scripts/build.sh turns it on. The integration
# test uses the same environment, so the library is built for tests too.
option(NIMBUS_FAKE_ICLOUD "Build the developer --fake-icloud mode into nimbusphotos" OFF)
if(NIMBUS_FAKE_ICLOUD OR BUILD_TESTING)
    add_library(nimbusapp_fake STATIC
        dev/fakeicloud.cpp
        dev/fakeicloud.h
        dev/fakemedia.cpp
        dev/fakemedia.h
        dev/devscript.cpp
        dev/devscript.h
    )
    target_include_directories(nimbusapp_fake
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/dev
        PRIVATE ${CMAKE_SOURCE_DIR}/tests/icloud
    )
    set_target_properties(nimbusapp_fake PROPERTIES AUTOMOC ON)
    target_link_libraries(nimbusapp_fake
        PUBLIC icloud sync Qt6::Core Qt6::Network
        PRIVATE Qt6::Gui Qt6::Qml Qt6::Quick Qt6::Test OpenSSL::Crypto
    )
endif()

add_executable(nimbusphotos)

target_sources(nimbusphotos
    PRIVATE
        main.cpp
        qmltypes.h
)

ecm_add_qml_module(nimbusphotos
    URI org.thescruggs.nimbusphotos
)

ecm_target_qml_sources(nimbusphotos
    SOURCES
        qml/Main.qml
        qml/LoadingPage.qml
        qml/SignInPage.qml
        qml/TwoFactorPage.qml
        qml/LibraryPage.qml
        qml/PhotoGrid.qml
        qml/PhotoCell.qml
        qml/DateScrubber.qml
        qml/Sidebar.qml
        qml/SyncStatusBar.qml
        qml/ViewerPage.qml
        qml/ViewerItem.qml
        qml/VideoPlayer.qml
        qml/LivePlayer.qml
        qml/DetailsPanel.qml
        qml/DownloadsPage.qml
        qml/SettingsPage.qml
        qml/PhotoContextMenu.qml
        qml/FolderPicker.qml
        qml/AlbumDialogs.qml
)

target_compile_definitions(nimbusphotos
    PRIVATE
        TRANSLATION_DOMAIN="nimbusphotos"
        NIMBUSPHOTOS_VERSION_STRING="${PROJECT_VERSION}"
)

target_link_libraries(nimbusphotos
    PRIVATE
        nimbusapp_core
        Qt6::DBus
        Qt6::Widgets
        Qt6::Qml
        Qt6::Quick
        Qt6::QuickControls2
        KF6::I18n
        KF6::I18nQml
        KF6::CoreAddons
        KF6::Crash
        KF6::DBusAddons
        KF6::IconThemes
        KF6::KIOCore
        Qt6::Multimedia
)

if(NIMBUS_FAKE_ICLOUD)
    target_link_libraries(nimbusphotos PRIVATE nimbusapp_fake)
    target_compile_definitions(nimbusphotos PRIVATE NIMBUS_FAKE_ICLOUD=1 NIMBUS_NOTIFYRC_PATH="${CMAKE_SOURCE_DIR}/nimbusphotos.notifyrc")
endif()

install(TARGETS nimbusphotos ${KDE_INSTALL_TARGETS_DEFAULT_ARGS})
