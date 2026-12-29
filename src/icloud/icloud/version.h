// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>

namespace icloud
{

/// Build information for the iCloud client library.
class Version
{
public:
    /// Version string of the linked OpenSSL library, e.g. "OpenSSL 3.x.y ...".
    static QString openSslVersion();
};

} // namespace icloud
