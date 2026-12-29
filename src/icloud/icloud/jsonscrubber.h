// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QJsonValue>
#include <QString>
#include <QUrl>

namespace icloud
{

/**
 * Removes personal data from CloudKit photos JSON so request and response
 * bodies can be shared as test fixtures.
 *
 * Whitelist based: a string survives only when it is a protocol word
 * (recordType, field types, comparators, filter names, error codes, UTIs,
 * index names, "PrimarySync"). Every other string becomes a same-shape
 * placeholder: each letter and digit is replaced by a keyed-hash-derived one
 * of the same class, punctuation is kept, so record names stay consistent
 * across files of one run and keep their UUID-like shape. *Enc fields are
 * decoded, scrambled and re-encoded (filenames keep their extension;
 * binary plists keep only the "bplist00" magic). Download URLs keep the
 * CDN host and the query parameter names. Numbers, booleans and timestamps
 * are kept. Shared streams answers are covered the same way: album names,
 * guids, ctags and owner ids become placeholders; albumlocation and publicurl
 * are scrubbed as URLs.
 */
class JsonScrubber
{
public:
    /// Empty \a key = a random key (placeholders differ between runs).
    explicit JsonScrubber(const QByteArray &key = {});

    QJsonValue scrub(const QJsonValue &value) const;
    /// Pretty-printed scrubbed JSON, or a short note for a non-JSON body.
    QByteArray scrubJson(const QByteArray &json) const;
    /// Scheme, host kept (CDN/iCloud hosts only), path segments and query values scrambled.
    QString scrubUrl(const QString &url) const;
    /// Same-shape keyed placeholder of \a value.
    QString placeholder(const QString &value) const;

private:
    QJsonValue scrubValue(const QJsonValue &value, const QString &key) const;
    QJsonValue scrubObject(const QJsonObject &object) const;
    QJsonValue scrubFields(const QJsonObject &fields) const;
    QJsonValue scrubField(const QString &name, const QJsonObject &field) const;
    QJsonValue scrubFilter(const QJsonObject &filter) const;
    QString scrubEncoded(const QString &fieldName, const QString &base64) const;
    QString scrubZoneName(const QString &name) const;
    QString scrubIndexId(const QString &id) const;

    QByteArray m_key;
};

} // namespace icloud
