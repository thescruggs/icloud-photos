# SPDX-License-Identifier: GPL-3.0-or-later
# iCloud web API client (SRP auth, 2FA, CloudKit queries). No UI dependencies.
# Public headers live in icloud/ and are included as <icloud/xxx.h>.

add_library(icloud STATIC)

target_sources(icloud
    PRIVATE
        version.cpp
        srp.cpp
        transport.cpp
        sessiondata.cpp
        session.cpp
        authprotocol.cpp
        authprotocol_p.h
        photostypes.cpp
        photosparser.cpp
        photosclient.cpp
        photoswrite.cpp
        photosuploader.cpp
        jsonscrubber.cpp
        bplist.cpp
        bplist_p.h
    PUBLIC
        FILE_SET HEADERS
        BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}
        FILES
            icloud/version.h
            icloud/srp.h
            icloud/transport.h
            icloud/autherror.h
            icloud/sessiondata.h
            icloud/session.h
            icloud/photostypes.h
            icloud/photoserror.h
            icloud/photosparser.h
            icloud/photosclient.h
            icloud/photoswrite.h
            icloud/photosuploader.h
            icloud/jsonscrubber.h
)

set_target_properties(icloud PROPERTIES AUTOMOC ON)

target_link_libraries(icloud
    PUBLIC
        Qt6::Core
        Qt6::Network
    PRIVATE
        OpenSSL::Crypto
)
