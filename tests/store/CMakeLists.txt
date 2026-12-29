# SPDX-License-Identifier: GPL-3.0-or-later
# Tests for the store library. Add with ecm_add_test(tst_foo.cpp LINK_LIBRARIES store Qt6::Test).

foreach(test
        tst_database
        tst_library
        tst_bulk
        tst_thumbnailcache
        tst_downloadpaths
        tst_threading)
    ecm_add_test(${test}.cpp testdata.h TEST_NAME store-${test} LINK_LIBRARIES store Qt6::Test)
endforeach()
