# SPDX-License-Identifier: GPL-3.0-or-later
# Local SQLite metadata store and on-disk thumbnail cache.
# Public headers live in store/ and are included as <store/xxx.h>.

add_library(store STATIC)

target_sources(store
    PRIVATE
        version.cpp
        types.cpp
        database.cpp
        library.cpp
        thumbnailcache.cpp
        downloadpaths.cpp
        sql_p.h
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            store/version.h
            store/types.h
            store/database.h
            store/library.h
            store/thumbnailcache.h
            store/downloadpaths.h
)

target_link_libraries(store
    PUBLIC
        Qt6::Core
        Qt6::Sql
        Qt6::Gui
)
