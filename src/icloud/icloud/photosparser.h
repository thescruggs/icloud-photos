// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <icloud/photostypes.h>

#include <QJsonArray>
#include <QJsonObject>

#include <optional>

namespace icloud
{

/**
 * Pure functions turning CloudKit photos JSON into the typed records of
 * photostypes.h. Used by PhotosClient; public for tests and tools.
 *
 * Tolerant by design: a record that cannot be used is skipped and counted
 * in ParseStats (with a reason), unknown fields and resource prefixes are
 * counted, and the rest of the page is kept.
 */
namespace PhotosParser
{

/// zones/list response.
QList<PhotoZone> parseZones(const QJsonObject &response, PhotosDatabase database, ParseStats *stats = nullptr);

/// records/query response of CheckIndexingState.
std::optional<IndexingState> parseIndexingState(const QJsonObject &response);

/// records/query response of an asset list. Pairs every CPLAsset with its
/// CPLMaster (several assets may share one master); an asset whose master is
/// missing is skipped. \a previousMasters (by record name) are consulted when a
/// master arrived on the previous page, as icloudpd does.
AssetPage parseAssetPage(const QJsonObject &response, const QString &zoneName, int startRank,
                         const QHash<QString, QJsonObject> *previousMasters = nullptr);

/// Masters of a response by record name (for the next page's previousMasters).
QHash<QString, QJsonObject> mastersByName(const QJsonObject &response);

/// records/query response of CPLAlbumByPositionLive.
QList<AlbumRecord> parseAlbums(const QJsonObject &response, const QString &zoneName, ParseStats *stats = nullptr);

/// internal/records/query/batch response of HyperionIndexCountLookup. Entries
/// are keyed by their recordName, or by the requested id at the same position.
CountResult parseCounts(const QJsonObject &response, const QStringList &requested);

/// One zone entry of a changes/zone response (zones[i]).
ZoneChanges parseZoneChanges(const QJsonObject &zoneEntry, const ZoneId &zone);

/// records/lookup response.
LookupResult parseLookup(const QJsonObject &response, const QString &zoneName);

/// records/lookup response for "cloudkit.zoneshare": the share record's title.
ZoneShare parseZoneShare(const QJsonObject &response);

/// sharedstreams webgetalbumslist response ({"albums": [...]}). Entries without
/// an albumguid, or whose albumlocation is not an https URL on an iCloud host,
/// are counted as malformed and dropped (the client sends cookies there).
SharedStreamList parseSharedStreamAlbums(const QJsonObject &response);
/// True for https URLs on *.icloud.com (where shared stream requests may go).
bool isTrustedSharedStreamUrl(const QUrl &url);

// --- single records (exposed for tests) ----------------------------------

/// Build a PhotoRecord from an asset record, a master record, or both (pass an empty object for a missing one).
std::optional<PhotoRecord> parsePhoto(const QJsonObject &asset, const QJsonObject &master, const QString &zoneName, ParseStats *stats);
std::optional<AlbumRecord> parseAlbum(const QJsonObject &record, const QString &zoneName, ParseStats *stats);
std::optional<RelationRecord> parseRelation(const QJsonObject &record, const QString &zoneName, ParseStats *stats);

/// A record's "modified": {"timestamp": ms} (CloudKit record metadata), 0 when absent.
qint64 recordModifiedMs(const QJsonObject &record);
/// Decode a base64 text field (STRING or ENCRYPTED_BYTES); falls back to the raw text.
std::optional<QString> decodeTextField(const QJsonObject &fields, const QString &name);
/// What decoding one locationEnc value gave.
struct LocationDecode {
    std::optional<GeoLocation> location;
    /// "decoded (binary plist)", "decoded (XML plist)", or why not: "empty value",
    /// "not base64", "zero-length data", "<shape>: parse error", "<shape>: no
    /// lat/lon keys", "not a plist (binary, N bytes: encrypted-looking)", …
    /// Never contains coordinates.
    QString outcome;
    QStringList keys; ///< keys of the plist dictionary, when it parsed
};
/// Decode locationEnc: base64 of a binary or XML plist dictionary with lat/lon/alt.
LocationDecode decodeLocationDetailed(const QByteArray &base64);
/// The location only. nullopt if absent or not a plist with usable lat/lon.
std::optional<GeoLocation> decodeLocation(const QByteArray &base64, QStringList *keys = nullptr);
/// The prefix -> kind table.
VersionKind versionKindForPrefix(const QString &prefix);
QString prefixForVersionKind(VersionKind kind);
/// True for UTIs of movies (com.apple.quicktime-movie, public.mpeg-4, ...).
bool isMovieType(const QString &uti);
/// True for UTIs of still images (public.jpeg, public.heic, com.compuserve.gif, RAW types, ...).
bool isImageType(const QString &uti);

/// Field names this parser understands, per record type (for "unknown field" reports).
bool isKnownAssetField(const QString &name);
bool isKnownMasterField(const QString &name);

/// The desiredKeys list sent with asset queries (from pyicloud PHOTO_DESIRED_KEYS).
QJsonArray desiredKeys();

} // namespace PhotosParser
} // namespace icloud
