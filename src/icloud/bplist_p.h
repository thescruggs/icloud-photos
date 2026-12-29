// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QVariant>

#include <optional>

namespace icloud::detail
{

/// Minimal, bounds-checked reader for Apple binary property lists
/// ("bplist00"): dict, array, int, real, bool, date, data and strings.
/// Returns nullopt for anything malformed or unsupported. Dates become
/// QDateTime (UTC), data QByteArray, dicts QVariantMap, arrays QVariantList.
std::optional<QVariant> parseBinaryPlist(const QByteArray &data);

/// The same for XML property lists ("<?xml …"><plist>): dict, array, real,
/// integer, string, true/false, date (UTC) and data. No external entities are
/// read. Returns nullopt for anything malformed or unsupported.
std::optional<QVariant> parseXmlPlist(const QByteArray &data);

} // namespace icloud::detail
