// SPDX-License-Identifier: GPL-3.0-or-later
// Internal helpers of the store library. Not installed, not public.
#pragma once

#include <QDateTime>
#include <QLoggingCategory>
#include <QTimeZone>
#include <QVariant>

namespace store::detail
{

Q_DECLARE_LOGGING_CATEGORY(lcStore)

inline QVariant toMs(const QDateTime &d)
{
    return d.isValid() ? QVariant(d.toMSecsSinceEpoch()) : QVariant(QMetaType::fromType<qint64>());
}

inline QDateTime fromMs(const QVariant &v)
{
    return v.isNull() ? QDateTime() : QDateTime::fromMSecsSinceEpoch(v.toLongLong(), QTimeZone::UTC);
}

/// A NULL value for an empty string, so optional text columns stay NULL.
inline QVariant textOrNull(const QString &s)
{
    return s.isEmpty() ? QVariant(QMetaType::fromType<QString>()) : QVariant(s);
}

} // namespace store::detail
