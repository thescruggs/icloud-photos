# SPDX-License-Identifier: GPL-3.0-or-later
# Sync layer: maps CloudKit photo records onto the store, keeps the store in
# step with iCloud, fetches thumbnails and originals. No UI dependencies.
# Public headers live in sync/ and are included as <sync/xxx.h>.

add_library(sync STATIC)

target_sources(sync
    PRIVATE
        mapper.cpp
        syncengine.cpp
        storeworker_p.h
        downloader.cpp
        mediafetcher.cpp
        mutator.cpp
        uploader.cpp
        localedits_p.h
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            sync/mapper.h
            sync/syncengine.h
            sync/downloader.h
            sync/mediafetcher.h
            sync/mutator.h
            sync/uploader.h
)

set_target_properties(sync PROPERTIES AUTOMOC ON)

target_link_libraries(sync
    PUBLIC
        icloud
        store
        Qt6::Core
        Qt6::Network
)
