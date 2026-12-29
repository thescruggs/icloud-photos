// SPDX-License-Identifier: GPL-3.0-or-later
#include "bplist_p.h"

#include <QDateTime>
#include <QTimeZone>
#include <QVariantList>
#include <QVariantMap>
#include <QXmlStreamReader>

#include <cstring>

namespace icloud::detail
{
namespace
{

class Reader
{
public:
    explicit Reader(const QByteArray &data)
        : m_data(data)
    {
    }

    std::optional<QVariant> parse()
    {
        if (m_data.size() < 8 + 32 || !m_data.startsWith("bplist00")) {
            return std::nullopt;
        }
        const qsizetype t = m_data.size() - 32;
        m_offsetSize = byteAt(t + 6);
        m_refSize = byteAt(t + 7);
        const auto numObjects = readUInt(t + 8, 8);
        const auto top = readUInt(t + 16, 8);
        const auto tableOffset = readUInt(t + 24, 8);
        if (!numObjects || !top || !tableOffset || m_offsetSize < 1 || m_offsetSize > 8 || m_refSize < 1 || m_refSize > 8) {
            return std::nullopt;
        }
        if (*numObjects == 0 || *numObjects > 100000 || *top >= *numObjects) {
            return std::nullopt;
        }
        m_numObjects = *numObjects;
        m_tableOffset = *tableOffset;
        if (m_tableOffset + m_numObjects * quint64(m_offsetSize) > quint64(t)) {
            return std::nullopt;
        }
        return object(*top, 0);
    }

private:
    int byteAt(qsizetype pos) const
    {
        return (pos >= 0 && pos < m_data.size()) ? int(quint8(m_data.at(pos))) : -1;
    }

    std::optional<quint64> readUInt(quint64 pos, int size) const
    {
        if (size < 1 || size > 8 || pos + quint64(size) > quint64(m_data.size())) {
            return std::nullopt;
        }
        quint64 v = 0;
        for (int i = 0; i < size; ++i) {
            v = (v << 8) | quint8(m_data.at(qsizetype(pos) + i));
        }
        return v;
    }

    std::optional<quint64> offsetOf(quint64 ref) const
    {
        if (ref >= m_numObjects) {
            return std::nullopt;
        }
        return readUInt(m_tableOffset + ref * quint64(m_offsetSize), m_offsetSize);
    }

    /// Length from the marker's low nibble, or a following int object. Advances pos.
    std::optional<quint64> length(int marker, quint64 &pos) const
    {
        const int low = marker & 0x0F;
        if (low != 0x0F) {
            return quint64(low);
        }
        const int intMarker = byteAt(qsizetype(pos));
        if (intMarker < 0 || (intMarker & 0xF0) != 0x10) {
            return std::nullopt;
        }
        if ((intMarker & 0x0F) > 3) {
            return std::nullopt;
        }
        const int size = 1 << (intMarker & 0x0F);
        const auto v = readUInt(pos + 1, size);
        pos += 1 + quint64(size);
        return v;
    }

    std::optional<QVariant> object(quint64 ref, int depth)
    {
        if (depth > 32) {
            return std::nullopt;
        }
        const auto off = offsetOf(ref);
        if (!off || *off >= quint64(m_data.size())) {
            return std::nullopt;
        }
        quint64 pos = *off;
        const int marker = byteAt(qsizetype(pos));
        ++pos;
        const int type = marker >> 4;
        const int low = marker & 0x0F;
        switch (type) {
        case 0x0:
            if (marker == 0x08) {
                return QVariant(false);
            }
            if (marker == 0x09) {
                return QVariant(true);
            }
            if (marker == 0x00) {
                return QVariant();
            }
            return std::nullopt;
        case 0x1: {
            if (low > 3) {
                return std::nullopt;
            }
            const auto v = readUInt(pos, 1 << low);
            if (!v) {
                return std::nullopt;
            }
            return QVariant(qint64(*v));
        }
        case 0x2: {
            if (low > 3) {
                return std::nullopt;
            }
            const int size = 1 << low;
            const auto v = readUInt(pos, size);
            if (!v) {
                return std::nullopt;
            }
            if (size == 4) {
                const quint32 bits = quint32(*v);
                float f = 0;
                std::memcpy(&f, &bits, sizeof f);
                return QVariant(double(f));
            }
            if (size == 8) {
                const quint64 bits = *v;
                double d = 0;
                std::memcpy(&d, &bits, sizeof d);
                return QVariant(d);
            }
            return std::nullopt;
        }
        case 0x3: {
            if (marker != 0x33) {
                return std::nullopt;
            }
            const auto v = readUInt(pos, 8);
            if (!v) {
                return std::nullopt;
            }
            const quint64 bits = *v;
            double secs = 0;
            std::memcpy(&secs, &bits, sizeof secs);
            // Seconds since 2001-01-01T00:00:00Z.
            const QDateTime epoch(QDate(2001, 1, 1), QTime(0, 0), QTimeZone::UTC);
            return QVariant(epoch.addMSecs(qint64(secs * 1000.0)));
        }
        case 0x4: {
            const auto len = length(marker, pos);
            if (!len || pos + *len > quint64(m_data.size())) {
                return std::nullopt;
            }
            return QVariant(m_data.mid(qsizetype(pos), qsizetype(*len)));
        }
        case 0x5: {
            const auto len = length(marker, pos);
            if (!len || pos + *len > quint64(m_data.size())) {
                return std::nullopt;
            }
            return QVariant(QString::fromLatin1(m_data.constData() + pos, qsizetype(*len)));
        }
        case 0x6: {
            const auto len = length(marker, pos);
            if (!len || pos + *len * 2 > quint64(m_data.size())) {
                return std::nullopt;
            }
            QString s;
            s.reserve(qsizetype(*len));
            for (quint64 i = 0; i < *len; ++i) {
                const auto c = readUInt(pos + i * 2, 2);
                if (!c) {
                    return std::nullopt;
                }
                s.append(QChar(char16_t(*c)));
            }
            return QVariant(s);
        }
        case 0xA: {
            const auto len = length(marker, pos);
            if (!len || *len > m_numObjects) {
                return std::nullopt;
            }
            QVariantList list;
            for (quint64 i = 0; i < *len; ++i) {
                const auto r = readUInt(pos + i * quint64(m_refSize), m_refSize);
                if (!r) {
                    return std::nullopt;
                }
                auto v = object(*r, depth + 1);
                if (!v) {
                    return std::nullopt;
                }
                list.append(*v);
            }
            return QVariant(list);
        }
        case 0xD: {
            const auto len = length(marker, pos);
            if (!len || *len > m_numObjects) {
                return std::nullopt;
            }
            QVariantMap map;
            for (quint64 i = 0; i < *len; ++i) {
                const auto kr = readUInt(pos + i * quint64(m_refSize), m_refSize);
                const auto vr = readUInt(pos + (*len + i) * quint64(m_refSize), m_refSize);
                if (!kr || !vr) {
                    return std::nullopt;
                }
                const auto k = object(*kr, depth + 1);
                const auto v = object(*vr, depth + 1);
                if (!k || !v || k->typeId() != QMetaType::QString) {
                    return std::nullopt;
                }
                map.insert(k->toString(), *v);
            }
            return QVariant(map);
        }
        default:
            return std::nullopt;
        }
    }

    const QByteArray &m_data;
    int m_offsetSize = 0;
    int m_refSize = 0;
    quint64 m_numObjects = 0;
    quint64 m_tableOffset = 0;
};

/// Reads one value element of an XML plist; the reader stands on its start tag.
std::optional<QVariant> xmlValue(QXmlStreamReader &xml, int depth)
{
    if (depth > 32) {
        return std::nullopt;
    }
    const QStringView name = xml.name();
    if (name == u"dict") {
        QVariantMap map;
        while (xml.readNextStartElement()) {
            if (xml.name() != u"key") {
                return std::nullopt;
            }
            const QString key = xml.readElementText();
            if (xml.hasError() || !xml.readNextStartElement()) {
                return std::nullopt;
            }
            auto v = xmlValue(xml, depth + 1);
            if (!v) {
                return std::nullopt;
            }
            map.insert(key, *v);
        }
        return xml.hasError() ? std::nullopt : std::optional<QVariant>(map);
    }
    if (name == u"array") {
        QVariantList list;
        while (xml.readNextStartElement()) {
            auto v = xmlValue(xml, depth + 1);
            if (!v) {
                return std::nullopt;
            }
            list.append(*v);
        }
        return xml.hasError() ? std::nullopt : std::optional<QVariant>(list);
    }
    if (name == u"true" || name == u"false") {
        const bool b = name == u"true";
        xml.skipCurrentElement();
        return QVariant(b);
    }
    const QString text = xml.readElementText().trimmed();
    if (xml.hasError()) {
        return std::nullopt;
    }
    bool ok = false;
    if (name == u"real") {
        const double d = text.toDouble(&ok);
        return ok ? std::optional<QVariant>(d) : std::nullopt;
    }
    if (name == u"integer") {
        const qint64 n = text.toLongLong(&ok);
        return ok ? std::optional<QVariant>(n) : std::nullopt;
    }
    if (name == u"string") {
        return QVariant(text);
    }
    if (name == u"date") {
        QDateTime when = QDateTime::fromString(text, Qt::ISODate);
        if (!when.isValid()) {
            return std::nullopt;
        }
        return QVariant(when.toUTC());
    }
    if (name == u"data") {
        QString compact = text;
        compact.remove(u'\n').remove(u'\t').remove(u' ').remove(u'\r');
        const auto bytes = QByteArray::fromBase64Encoding(compact.toLatin1(), QByteArray::AbortOnBase64DecodingErrors);
        return bytes ? std::optional<QVariant>(QVariant(*bytes)) : std::nullopt;
    }
    return std::nullopt;
}

} // namespace

std::optional<QVariant> parseBinaryPlist(const QByteArray &data)
{
    return Reader(data).parse();
}

std::optional<QVariant> parseXmlPlist(const QByteArray &data)
{
    if (data.size() > 1024 * 1024) {
        return std::nullopt;
    }
    QXmlStreamReader xml(data);
    if (!xml.readNextStartElement() || xml.name() != u"plist") {
        return std::nullopt;
    }
    if (!xml.readNextStartElement()) {
        return std::nullopt;
    }
    auto v = xmlValue(xml, 0);
    if (!v) {
        return std::nullopt;
    }
    // Nothing but the end of <plist> may follow.
    if (xml.readNextStartElement() || xml.hasError()) {
        return std::nullopt;
    }
    return v;
}

} // namespace icloud::detail
