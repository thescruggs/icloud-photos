// SPDX-License-Identifier: GPL-3.0-or-later
#include "fakemedia.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QImage>
#include <QImageWriter>
#include <QLinearGradient>
#include <QLoggingCategory>
#include <QMutex>
#include <QPainter>
#include <QPainterPath>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTransform>

#include <map>

using namespace Qt::StringLiterals;

Q_LOGGING_CATEGORY(lcFakeMedia, "nimbus.fake.media", QtInfoMsg)

namespace fakecloud
{
namespace
{

QMutex &mediaMutex()
{
    static QMutex m;
    return m;
}

std::map<int, QByteArray> &memo()
{
    static std::map<int, QByteArray> m;
    return m;
}

/// A recognisable test picture: a landscape scene with a caption and a red
/// corner mark (top-left), in hues derived from \a seed.
QImage scene(int width, int height, const QString &seed, const QString &caption)
{
    const QByteArray digest = QCryptographicHash::hash(seed.toUtf8(), QCryptographicHash::Sha1);
    auto byte = [&digest](int i) {
        return int(quint8(digest.at(i % digest.size())));
    };
    QImage image(width, height, QImage::Format_RGB32);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    const int hue = byte(0) * 360 / 256;
    QLinearGradient sky(0, 0, 0, height);
    sky.setColorAt(0, QColor::fromHsv(hue, 90 + byte(1) % 80, 235));
    sky.setColorAt(1, QColor::fromHsv((hue + 40) % 360, 120, 160));
    p.fillRect(image.rect(), sky);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor::fromHsv((hue + 180) % 360, 140, 210, 230));
    const int r = std::min(width, height) / 10 + byte(2) % (std::min(width, height) / 10 + 1);
    p.drawEllipse(QPoint(width / 5 + byte(3) * width / 400, height / 5 + byte(4) * height / 900), r, r);
    QPainterPath hills;
    hills.moveTo(0, height);
    for (int i = 0; i <= 8; ++i) {
        const int x = width * i / 8;
        hills.lineTo(x, height * 2 / 3 - (byte(5 + i) % 40) * height / 400);
    }
    hills.lineTo(width, height);
    p.setBrush(QColor::fromHsv((hue + 90) % 360, 160, 110));
    p.drawPath(hills);
    // Orientation mark: a red square in the top-left corner.
    const int mark = std::max(8, std::min(width, height) / 12);
    p.setBrush(QColor(220, 30, 30));
    p.drawRect(0, 0, mark, mark);
    // Caption.
    QFont font = p.font();
    font.setPixelSize(std::max(12, std::min(width, height) / 14));
    font.setBold(true);
    p.setFont(font);
    p.setPen(QColor(255, 255, 255, 235));
    p.drawText(QRect(0, height * 3 / 4, width, height / 4), Qt::AlignCenter, caption);
    p.end();
    return image;
}

QByteArray encode(const QImage &image, const char *format, int quality, QImageIOHandler::Transformations transform = QImageIOHandler::TransformationNone)
{
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    QImageWriter writer(&buffer, format);
    writer.setQuality(quality);
    if (transform != QImageIOHandler::TransformationNone) {
        writer.setTransformation(transform);
    }
    if (!writer.write(image)) {
        qCWarning(lcFakeMedia) << "cannot encode" << format << writer.errorString();
        return {};
    }
    return out;
}

QString fileNameFor(FakeMedia::Kind kind)
{
    switch (kind) {
    case FakeMedia::Kind::OriginalHeic:
        return u"original.heic"_s;
    case FakeMedia::Kind::LargeHeic:
        return u"large48mp.heic"_s;
    case FakeMedia::Kind::EditedJpeg:
        return u"edited.jpg"_s;
    case FakeMedia::Kind::VideoOriginal:
        return u"video-hevc.mov"_s;
    case FakeMedia::Kind::VideoStream:
        return u"video-h264.mov"_s;
    case FakeMedia::Kind::LiveVideo:
        return u"live-hevc.mov"_s;
    }
    return u"unknown"_s;
}

bool runFfmpeg(const QStringList &args, const QString &out)
{
    const QString ffmpeg = QStandardPaths::findExecutable(u"ffmpeg"_s);
    if (ffmpeg.isEmpty()) {
        return false;
    }
    QProcess proc;
    proc.setProcessChannelMode(QProcess::MergedChannels);
    proc.start(ffmpeg, QStringList{u"-v"_s, u"error"_s, u"-nostdin"_s, u"-y"_s} + args + QStringList{u"-f"_s, u"mov"_s, out});
    if (!proc.waitForFinished(120000) || proc.exitStatus() != QProcess::NormalExit || proc.exitCode() != 0) {
        qCWarning(lcFakeMedia) << "ffmpeg failed:" << proc.readAll().left(400);
        QFile::remove(out);
        return false;
    }
    return true;
}

QStringList movieArgs(const QString &size, int seconds, int hz, const QString &codec, const QString &label)
{
    const QString d = QString::number(seconds);
    QStringList args{u"-f"_s, u"lavfi"_s, u"-i"_s, u"testsrc2=size=%1:rate=30:duration=%2"_s.arg(size, d),
                     u"-f"_s, u"lavfi"_s, u"-i"_s, u"sine=frequency=%1:duration=%2"_s.arg(hz).arg(d),
                     u"-vf"_s, u"drawtext=text='%1':fontcolor=white:fontsize=h/10:x=(w-tw)/2:y=h-th-h/12:box=1:boxcolor=black@0.5"_s.arg(label),
                     u"-pix_fmt"_s, u"yuv420p"_s};
    if (codec == "hevc"_L1) {
        args << u"-c:v"_s << u"libx265"_s << u"-preset"_s << u"ultrafast"_s << u"-crf"_s << u"34"_s << u"-tag:v"_s << u"hvc1"_s
             << u"-x265-params"_s << u"log-level=error"_s;
    } else {
        args << u"-c:v"_s << u"libx264"_s << u"-preset"_s << u"veryfast"_s << u"-crf"_s << u"32"_s;
    }
    args << u"-c:a"_s << u"aac"_s << u"-b:a"_s << u"48k"_s << u"-movflags"_s << u"+faststart"_s << u"-shortest"_s;
    return args;
}

QByteArray generate(FakeMedia::Kind kind, const QString &tmp)
{
    switch (kind) {
    case FakeMedia::Kind::OriginalHeic:
        return encode(scene(4032, 3024, u"original"_s, u"Original 4032 × 3024 (HEIC)"_s), "heif", 40);
    case FakeMedia::Kind::LargeHeic:
        return encode(scene(8064, 6048, u"large"_s, u"Original 8064 × 6048, 48 MP (HEIC)"_s), "heif", 30);
    case FakeMedia::Kind::EditedJpeg:
        return encode(scene(4032, 3024, u"edited"_s, u"Edited 4032 × 3024 (JPEG)"_s), "jpeg", 70);
    case FakeMedia::Kind::VideoOriginal:
    case FakeMedia::Kind::VideoStream:
    case FakeMedia::Kind::LiveVideo: {
        QStringList args;
        if (kind == FakeMedia::Kind::VideoOriginal) {
            args = movieArgs(u"1280x720"_s, 4, 440, u"hevc"_s, u"Original HEVC"_s);
        } else if (kind == FakeMedia::Kind::VideoStream) {
            args = movieArgs(u"640x360"_s, 4, 330, u"h264"_s, u"Stream H.264"_s);
        } else {
            args = movieArgs(u"720x960"_s, 3, 520, u"hevc"_s, u"Live HEVC"_s);
        }
        if (!runFfmpeg(args, tmp)) {
            // ffmpeg built without drawtext (or no font): the same movie without the caption.
            const qsizetype vf = args.indexOf(u"-vf"_s);
            if (vf < 0) {
                return {};
            }
            args.remove(vf, 2);
            if (!runFfmpeg(args, tmp)) {
                return {};
            }
        }
        QFile f(tmp);
        QByteArray data = f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        f.close();
        QFile::remove(tmp);
        return data;
    }
    }
    return {};
}

} // namespace

QString FakeMedia::directory()
{
    return QDir::tempPath() + u"/nimbus-fake-media-v2"_s;
}

bool FakeMedia::canMakeVideo()
{
    static const bool ok = []() {
        const QString ffmpeg = QStandardPaths::findExecutable(u"ffmpeg"_s);
        if (ffmpeg.isEmpty()) {
            return false;
        }
        QProcess proc;
        proc.start(ffmpeg, {u"-hide_banner"_s, u"-encoders"_s});
        if (!proc.waitForFinished(20000)) {
            return false;
        }
        const QByteArray out = proc.readAllStandardOutput();
        return out.contains("libx264") && out.contains("libx265");
    }();
    return ok;
}

QByteArray FakeMedia::body(Kind kind)
{
    QMutexLocker lock(&mediaMutex());
    auto it = memo().find(int(kind));
    if (it != memo().end()) {
        return it->second;
    }
    const QString dir = directory();
    QDir().mkpath(dir);
    const QString path = dir + u'/' + fileNameFor(kind);
    QByteArray data;
    QFile existing(path);
    if (existing.open(QIODevice::ReadOnly)) {
        data = existing.readAll();
    }
    if (data.isEmpty()) {
        const bool video = kind == Kind::VideoOriginal || kind == Kind::VideoStream || kind == Kind::LiveVideo;
        if (video && !canMakeVideo()) {
            return {};
        }
        qCInfo(lcFakeMedia) << "generating" << fileNameFor(kind) << "in" << dir;
        data = generate(kind, path + u".%1.tmp.mov"_s.arg(QCoreApplication::applicationPid()));
        if (!data.isEmpty()) {
            QSaveFile out(path);
            if (!out.open(QIODevice::WriteOnly) || out.write(data) != data.size() || !out.commit()) {
                qCWarning(lcFakeMedia) << "cannot save" << path;
            }
        }
    }
    if (!data.isEmpty()) {
        memo()[int(kind)] = data;
    }
    return data;
}

int FakeMedia::assetNumber(const QString &master)
{
    static const QRegularExpression re(u"(\\d+)$"_s);
    const auto m = re.match(master);
    return m.hasMatch() ? m.captured(1).toInt() : -1;
}

bool FakeMedia::mediumIsLandscape(int number)
{
    return number >= 0 && number % 3 == 0;
}

bool FakeMedia::isLargeOriginal(int number)
{
    return number >= 0 && number % 10 == 7;
}

QByteArray FakeMedia::mediumJpeg(const QString &master, int number)
{
    const bool landscape = mediumIsLandscape(number);
    const int w = landscape ? 2048 : 1536;
    const int h = landscape ? 1536 : 2048;
    const QImage upright = scene(w, h, master, number >= 0 ? u"#%1"_s.arg(number) : master);
    if (number % 4 == 1) {
        // Stored as a camera would: pixels turned 90° counter-clockwise, with
        // EXIF orientation 6 ("rotate 90° clockwise to display").
        const QImage stored = upright.transformed(QTransform().rotate(-90));
        return encode(stored, "jpeg", 82, QImageIOHandler::TransformationRotate90);
    }
    return encode(upright, "jpeg", 82);
}

QByteArray FakeMedia::padTo(const QByteArray &data, qint64 size, bool isoBmff)
{
    const qint64 missing = size - data.size();
    if (data.isEmpty() || missing <= 0) {
        return data;
    }
    QByteArray out = data;
    if (isoBmff && missing >= 8) {
        QByteArray box(missing, '\0');
        const quint32 n = quint32(missing);
        box[0] = char((n >> 24) & 0xff);
        box[1] = char((n >> 16) & 0xff);
        box[2] = char((n >> 8) & 0xff);
        box[3] = char(n & 0xff);
        box[4] = 'f';
        box[5] = 'r';
        box[6] = 'e';
        box[7] = 'e';
        out.append(box);
    } else {
        out.append(QByteArray(missing, '\0'));
    }
    return out;
}

} // namespace fakecloud
