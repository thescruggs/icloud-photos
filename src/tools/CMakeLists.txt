# SPDX-License-Identifier: GPL-3.0-or-later
# Developer tools. nimbus-auth-cli: try the iCloud sign-in from a terminal.

add_executable(nimbus-auth-cli nimbus-auth-cli.cpp)
target_link_libraries(nimbus-auth-cli PRIVATE icloud Qt6::Core)

# nimbus-sync-cli: read-only sync of your own library into a scratch database,
# using the session nimbus-auth-cli saved. Prints what came back.
add_executable(nimbus-sync-cli nimbus-sync-cli.cpp)
target_link_libraries(nimbus-sync-cli PRIVATE sync icloud store Qt6::Core Qt6::Network)
