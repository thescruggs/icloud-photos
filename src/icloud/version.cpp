// SPDX-License-Identifier: GPL-3.0-or-later
#include <icloud/version.h>

#include <openssl/crypto.h>

namespace icloud
{

QString Version::openSslVersion()
{
    return QString::fromLatin1(OpenSSL_version(OPENSSL_VERSION));
}

} // namespace icloud
