// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <store/types.h>

#include <QString>

namespace store
{

/**
 * Where a downloaded original goes: base/YYYY/MM/filename, using the asset
 * date in local time ("unknown" when there is none). Items of a shared album
 * go to base/"Shared Albums"/<album name>/filename instead (see
 * sharedAlbumFolder()), so they never mix with the personal library's
 * year/month folders.
 *
 * Pure apart from reading the file system to detect collisions; creates
 * nothing. Call it right before writing and write with QSaveFile; two
 * concurrent downloads of different assets with the same name can still race,
 * so serialise path computation and file creation in the downloader.
 */
class DownloadPaths
{
public:
    enum class CollisionPolicy {
        Rename, ///< pick "name (1).ext", "name (2).ext", ... when a different file has the name
        Overwrite, ///< always use the plain name
    };

    struct Target {
        QString path; ///< where the primary resource goes
        QString pairedVideoPath; ///< Live Photo: the video, same folder and stem; empty otherwise
        bool alreadyPresent = false; ///< path already holds this asset's file
        bool pairedAlreadyPresent = false;
    };

    /// QStandardPaths::PicturesLocation + "/iCloud"
    static QString defaultBaseDirectory();

    /**
     * Compute the target. primary is the resource being downloaded (Original
     * or Edited); its file type picks the extension when it differs from the
     * filename's. An existing file counts as "this asset's file" only when
     * it is the asset's recorded local path (a file of the same name and
     * size may be another photo's); any other existing file is a collision.
     * For a Live Photo the still and the video share one stem, chosen so that
     * neither collides; the video next to the recorded still counts as ours
     * when it has the expected size. A non-empty
     * \a folder (relative to the base) replaces the year/month folder.
     */
    static Target target(const Asset &asset, const QString &baseDirectory, CollisionPolicy policy = CollisionPolicy::Rename,
                         ResourceKind primary = ResourceKind::Original, const QString &folder = {});

    /// "Shared Albums/<album name>" (the name made safe as one path component;
    /// "Shared Album" when nothing usable is left). Never a "YYYY" folder.
    static QString sharedAlbumFolder(const QString &albumName);

    /// "YYYY/MM" in local time, or "unknown".
    static QString folderFor(const QDateTime &assetDate);

    /// Make a single path component safe on Linux and on FAT/exFAT/NTFS
    /// media: no separators, control or reserved characters, no leading dots
    /// or trailing dots/spaces, at most 255 UTF-8 bytes (extension kept).
    /// Returns fallback (or "file") if nothing usable is left.
    static QString sanitizeFileName(const QString &name, const QString &fallback = {});

    /// File extension (without dot, upper case as Apple names files) for a UTI; empty if unknown.
    static QString extensionForType(const QString &uti);
};

} // namespace store
