// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/version.h>

#include <QSqlDatabase>
#include <QString>

namespace store
{

bool Version::hasSqliteDriver()
{
    return QSqlDatabase::isDriverAvailable(QStringLiteral("QSQLITE"));
}

} // namespace store
