// SPDX-License-Identifier: GPL-3.0-or-later
#include <store/downloadpaths.h>

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QStandardPaths>

using namespace Qt::StringLiterals;

namespace store
{

namespace
{
constexpr int MaxNameBytes = 255;

// Drop whole code points from the end until the UTF-8 form fits.
QString truncateUtf8(QString s, int maxBytes)
{
    while (!s.isEmpty() && s.toUtf8().size() > maxBytes) {
        s.chop(s.size() >= 2 && s.at(s.size() - 1).isLowSurrogate() && s.at(s.size() - 2).isHighSurrogate() ? 2 : 1);
    }
    return s;
}

bool isReservedWindowsName(const QString &stem)
{
    static const QStringList reserved{u"CON"_s, u"PRN"_s, u"AUX"_s, u"NUL"_s};
    const QString upper = stem.toUpper();
    if (reserved.contains(upper)) {
        return true;
    }
    return upper.size() == 4 && (upper.startsWith(u"COM"_s) || upper.startsWith(u"LPT"_s)) && upper.at(3) >= u'1' && upper.at(3) <= u'9';
}

// Split "name.ext" into ("name", "ext"); short alphanumeric suffixes only.
std::pair<QString, QString> splitName(const QString &name)
{
    const qsizetype dot = name.lastIndexOf(u'.');
    if (dot <= 0 || dot == name.size() - 1) {
        return {name, QString()};
    }
    const QString ext = name.mid(dot + 1);
    if (ext.size() > 16) {
        return {name, QString()};
    }
    for (QChar c : ext) {
        if (!c.isLetterOrNumber()) {
            return {name, QString()};
        }
    }
    return {name.left(dot), ext};
}

QString joinName(const QString &stem, const QString &ext)
{
    return ext.isEmpty() ? stem : stem + u'.' + ext;
}

// stem + suffix + "." + ext within MaxNameBytes, shortening the stem.
QString buildName(const QString &stem, const QString &suffix, const QString &ext)
{
    const int reserve = int((suffix + (ext.isEmpty() ? QString() : u"."_s + ext)).toUtf8().size());
    return joinName(truncateUtf8(stem, MaxNameBytes - reserve) + suffix, ext);
}

/// Whether an existing file is this asset's own download: only when it is the
/// path recorded for the asset. A file of the same name and size may belong to
/// another photo (two cameras both name files IMG_0001.JPG), so size alone is
/// never taken as proof.
bool isSameFile(const QString &candidate, const QString &recordedPath)
{
    const QFileInfo fi(candidate);
    if (!fi.exists()) {
        return false;
    }
    return !recordedPath.isEmpty() && QFileInfo(recordedPath).absoluteFilePath() == fi.absoluteFilePath();
}

enum class Slot {
    Free,
    Same,
    Taken,
};

/// "JPEG" → "JPG", "TIF" → "TIFF"; otherwise upper case.
QString canonicalExtension(const QString &ext)
{
    const QString up = ext.toUpper();
    if (up == u"JPEG"_s || up == u"JPE"_s) {
        return u"JPG"_s;
    }
    if (up == u"TIF"_s) {
        return u"TIFF"_s;
    }
    return up;
}

/// Formats whose extension says what the content is (unlike raw formats).
bool isCommonFormat(const QString &ext)
{
    static const QStringList common{u"JPG"_s, u"HEIC"_s, u"HEIF"_s, u"PNG"_s, u"GIF"_s, u"TIFF"_s, u"BMP"_s, u"WEBP"_s, u"MOV"_s, u"MP4"_s};
    return common.contains(canonicalExtension(ext));
}

Slot classify(const QString &candidate, const QString &recordedPath)
{
    if (!QFileInfo::exists(candidate)) {
        return Slot::Free;
    }
    return isSameFile(candidate, recordedPath) ? Slot::Same : Slot::Taken;
}

/// The Live Photo video next to a still: ours when the still is ours (its
/// recorded path) and the video has the expected size.
Slot classifyPairedVideo(const QString &videoPath, Slot stillSlot, qint64 expectedSize)
{
    const QFileInfo fi(videoPath);
    if (!fi.exists()) {
        return Slot::Free;
    }
    return stillSlot == Slot::Same && fi.isFile() && (expectedSize <= 0 || fi.size() == expectedSize) ? Slot::Same : Slot::Taken;
}
} // namespace

QString DownloadPaths::defaultBaseDirectory()
{
    return QStandardPaths::writableLocation(QStandardPaths::PicturesLocation) + u"/iCloud"_s;
}

QString DownloadPaths::folderFor(const QDateTime &assetDate)
{
    const int key = localMonthKey(assetDate);
    if (key == 0) {
        return u"unknown"_s;
    }
    return u"%1/%2"_s.arg(key / 100, 4, 10, QChar(u'0')).arg(key % 100, 2, 10, QChar(u'0'));
}

QString DownloadPaths::extensionForType(const QString &uti)
{
    static const QHash<QString, QString> map{
        {u"public.jpeg"_s, u"JPG"_s},
        {u"public.heic"_s, u"HEIC"_s},
        {u"public.heif"_s, u"HEIF"_s},
        {u"public.png"_s, u"PNG"_s},
        {u"com.compuserve.gif"_s, u"GIF"_s},
        {u"public.tiff"_s, u"TIFF"_s},
        {u"com.microsoft.bmp"_s, u"BMP"_s},
        {u"org.webmproject.webp"_s, u"WEBP"_s},
        {u"com.apple.quicktime-movie"_s, u"MOV"_s},
        {u"public.mpeg-4"_s, u"MP4"_s},
        {u"public.avi"_s, u"AVI"_s},
        {u"com.adobe.raw-image"_s, u"DNG"_s},
        {u"com.canon.cr2-raw-image"_s, u"CR2"_s},
        {u"com.canon.cr3-raw-image"_s, u"CR3"_s},
        {u"com.nikon.raw-image"_s, u"NEF"_s},
        {u"com.sony.arw-raw-image"_s, u"ARW"_s},
        {u"com.fuji.raw-image"_s, u"RAF"_s},
        {u"com.olympus.raw-image"_s, u"ORF"_s},
        {u"com.panasonic.rw2-raw-image"_s, u"RW2"_s},
    };
    return map.value(uti);
}

QString DownloadPaths::sanitizeFileName(const QString &name, const QString &fallback)
{
    QString s = name.normalized(QString::NormalizationForm_C);
    static const QString forbidden = u"/\\:*?\"<>|"_s;
    for (QChar &c : s) {
        if (c.unicode() < 0x20 || c.unicode() == 0x7f || forbidden.contains(c)) {
            c = u'_';
        }
    }
    s = s.trimmed();
    while (s.startsWith(u'.') || s.startsWith(u' ')) {
        s.remove(0, 1);
    }
    while (s.endsWith(u'.') || s.endsWith(u' ')) {
        s.chop(1);
    }
    if (s.isEmpty()) {
        return fallback.isEmpty() ? u"file"_s : sanitizeFileName(fallback);
    }
    auto [stem, ext] = splitName(s);
    if (isReservedWindowsName(stem)) {
        stem.prepend(u'_');
    }
    return buildName(stem, QString(), ext);
}

QString DownloadPaths::sharedAlbumFolder(const QString &albumName)
{
    return u"Shared Albums/"_s + sanitizeFileName(albumName, u"Shared Album"_s);
}

DownloadPaths::Target DownloadPaths::target(const Asset &asset, const QString &baseDirectory, CollisionPolicy policy, ResourceKind primary, const QString &folder)
{
    const QDateTime date = asset.assetDate.isValid() ? asset.assetDate : asset.addedDate;
    const QString dir = QDir::cleanPath(baseDirectory + u'/' + (folder.isEmpty() ? folderFor(date) : folder));

    const QString fallback = asset.recordName.isEmpty() ? u"IMG"_s : asset.recordName;
    auto [stem, ext] = splitName(sanitizeFileName(asset.filename, fallback));

    const Resource *res = asset.resource(primary);
    const QString resExt = extensionForType(res ? res->fileType : (primary == ResourceKind::Original ? asset.itemType : QString()));
    if (ext.isEmpty()) {
        ext = resExt;
    } else if (primary != ResourceKind::Original && !resExt.isEmpty() && ext.compare(resExt, Qt::CaseInsensitive) != 0) {
        ext = resExt; // e.g. an edited HEIC rendered as JPEG
    } else if (primary == ResourceKind::Original && res && isCommonFormat(resExt) && isCommonFormat(ext) && canonicalExtension(ext) != resExt) {
        // The "original" of a shared album is iCloud's copy: IMG_0001.HEIC
        // arrives as a JPEG and is saved as IMG_0001.JPG. Raw formats keep
        // their own names (one raw type can carry several extensions).
        ext = resExt;
    }

    const Resource *video = asset.resource(ResourceKind::LiveVideo);
    const bool live = asset.mediaKind == MediaKind::LivePhoto || video;
    QString videoExt;
    qint64 videoExpected = 0;
    if (live) {
        videoExt = video ? extensionForType(video->fileType) : QString();
        if (videoExt.isEmpty()) {
            videoExt = u"MOV"_s;
        }
        videoExpected = video ? video->size : 0;
    }

    Target t;
    for (int n = 0;; ++n) {
        const QString suffix = n == 0 ? QString() : u" (%1)"_s.arg(n);
        const QString path = dir + u'/' + buildName(stem, suffix, ext);
        const QString videoPath = live ? dir + u'/' + buildName(stem, suffix, videoExt) : QString();
        const Slot slot = classify(path, asset.local.path);
        const Slot videoSlot = live ? classifyPairedVideo(videoPath, slot, videoExpected) : Slot::Free;
        if (policy == CollisionPolicy::Overwrite || n >= 10000 || (slot != Slot::Taken && videoSlot != Slot::Taken)) {
            t.path = path;
            t.pairedVideoPath = videoPath;
            t.alreadyPresent = slot == Slot::Same;
            t.pairedAlreadyPresent = live && videoSlot == Slot::Same;
            return t;
        }
    }
}

} // namespace store
