// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <QString>

#include <memory>

namespace store
{
class Library;
class ThumbnailCache;
}

/**
 * Developer demo (--demo-library N): a throwaway library and thumbnail cache
 * in a fresh temporary directory, filled with generated assets. Never touches
 * the real library paths.
 */
struct DemoLibrary {
    std::shared_ptr<store::Library> library;
    std::shared_ptr<store::ThumbnailCache> cache;
    QString directory;

    struct Options {
        int assets = 2000;
        int thumbnails = 3000; ///< newest N assets get a generated JPEG thumbnail
        quint32 seed = 7;
        bool verbose = false;
    };

    /// Builds everything under \a directory (must exist and be empty). Returns false and sets error on failure.
    static bool create(const QString &directory, const Options &options, DemoLibrary *out, QString *error);

    /// --demo-live-inserts: add \a count assets dated now (and delete a few older ones every third round).
    static void addRecentAssets(store::Library &library, int round, int count);

    /// Zone names used by the demo.
    static QString privateZone();
    static QString sharedLibraryZone();
};
