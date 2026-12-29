# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for app-side C++ (models, controllers).

ecm_add_test(tst_photomodel.cpp
    TEST_NAME app-tst_photomodel
    LINK_LIBRARIES nimbusapp_core Qt6::Test)

# Drives the AccountController against the scripted Apple of tests/icloud (read-only include).
ecm_add_test(tst_accountcontroller.cpp
    TEST_NAME app-tst_accountcontroller
    LINK_LIBRARIES nimbusapp_core Qt6::Test OpenSSL::Crypto)
target_include_directories(app-tst_accountcontroller PRIVATE ${CMAKE_SOURCE_DIR}/tests/icloud)

ecm_add_test(tst_thumbnails.cpp
    TEST_NAME app-tst_thumbnails
    LINK_LIBRARIES nimbusapp_core Qt6::Test)

# The whole pipeline (sign-in restore, sync, thumbnails, sign-out, account
# switch, offline start) against the scripted iCloud of src/app/dev.
ecm_add_test(tst_integration.cpp
    TEST_NAME app-tst_integration
    LINK_LIBRARIES nimbusapp_core nimbusapp_fake Qt6::Test OpenSSL::Crypto)
target_include_directories(app-tst_integration PRIVATE ${CMAKE_SOURCE_DIR}/tests/icloud)

# Viewer, download queue, streaming and settings against the scripted iCloud
# with real media bodies (FakeMedia needs ffmpeg for the video bodies).
ecm_add_test(tst_viewerdownloads.cpp
    TEST_NAME app-tst_viewerdownloads
    LINK_LIBRARIES nimbusapp_core nimbusapp_fake Qt6::Test Qt6::Network KF6::ConfigCore KF6::CoreAddons OpenSSL::Crypto)
target_include_directories(app-tst_viewerdownloads PRIVATE ${CMAKE_SOURCE_DIR}/tests/icloud)

# Write actions (favorite, albums, membership, uploads, refusals) against the
# scripted iCloud of src/app/dev.
ecm_add_test(tst_writes.cpp
    TEST_NAME app-tst_writes
    LINK_LIBRARIES nimbusapp_core nimbusapp_fake Qt6::Test Qt6::Gui KF6::ConfigCore OpenSSL::Crypto)
target_include_directories(app-tst_writes PRIVATE ${CMAKE_SOURCE_DIR}/tests/icloud)

# Never put a window on the desktop of whoever runs the tests.
get_property(_app_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${_app_tests} PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
