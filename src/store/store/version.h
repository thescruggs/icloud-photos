// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace store
{

/// Build information for the local store library.
class Version
{
public:
    /// Whether the Qt SQLite driver (QSQLITE) is available at runtime.
    static bool hasSqliteDriver();
};

} // namespace store
