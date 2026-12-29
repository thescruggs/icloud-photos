# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for the sync library. They reuse the scripted iCloud fakes of tests/icloud.

foreach(test mapper syncengine mediafetcher synccli mutator uploader)
    ecm_add_test(tst_${test}.cpp
        TEST_NAME sync-tst_${test}
        LINK_LIBRARIES sync Qt6::Test OpenSSL::Crypto)
    target_include_directories(sync-tst_${test} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../icloud)
    target_compile_definitions(sync-tst_${test} PRIVATE NIMBUS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/../icloud/data")
endforeach()
