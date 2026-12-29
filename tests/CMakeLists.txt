# SPDX-License-Identifier: GPL-3.0-or-later
# Add a test: drop tst_foo.cpp here and add it to ecm_add_tests below
# (or call ecm_add_test(tst_foo.cpp LINK_LIBRARIES ...) for different links).

ecm_add_tests(
    tst_smoke.cpp
    LINK_LIBRARIES
        icloud
        store
        Qt6::Test
)

add_subdirectory(icloud)
add_subdirectory(store)
add_subdirectory(sync)
add_subdirectory(app)
