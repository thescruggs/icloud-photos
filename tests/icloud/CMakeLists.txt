# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for the icloud library. Add with ecm_add_test(tst_foo.cpp LINK_LIBRARIES icloud Qt6::Test).

ecm_add_test(tst_srp.cpp testsrpserver.h
    TEST_NAME tst_icloud_srp
    LINK_LIBRARIES icloud Qt6::Test OpenSSL::Crypto)

ecm_add_test(tst_sessiondata.cpp
    TEST_NAME tst_icloud_sessiondata
    LINK_LIBRARIES icloud Qt6::Test)

ecm_add_test(tst_session.cpp fakeapple.h testsrpserver.h
    TEST_NAME tst_icloud_session
    LINK_LIBRARIES icloud Qt6::Test OpenSSL::Crypto)

ecm_add_test(tst_photosclient.cpp fakeapple.h fakephotos.h testsrpserver.h
    TEST_NAME tst_icloud_photosclient
    LINK_LIBRARIES icloud Qt6::Test OpenSSL::Crypto)
target_compile_definitions(tst_icloud_photosclient PRIVATE NIMBUS_TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/data")

ecm_add_test(tst_scrubber.cpp fakephotos.h
    TEST_NAME tst_icloud_scrubber
    LINK_LIBRARIES icloud Qt6::Test OpenSSL::Crypto)

ecm_add_test(tst_photoswrite.cpp fakeapple.h fakephotos.h testsrpserver.h
    TEST_NAME tst_icloud_photoswrite
    LINK_LIBRARIES icloud Qt6::Test OpenSSL::Crypto)
