#include "torrentmetadata.h"
#include <QCryptographicHash>
#include <QSet>

namespace {

class BencodeParser
{
public:
    BencodeParser(const QByteArray &data, QString *error)
        : m_data(data), m_error(error)
    {
    }

    bool parse(Bencode::Value &value)
    {
        if (!parseValue(value, 0)) {
            return false;
        }
        if (m_pos != m_data.size()) {
            return fail("trailing data after bencode value");
        }
        return true;
    }

private:
    bool fail(const QString &message)
    {
        if (m_error) {
            *m_error = QString("bencode at byte %1: %2").arg(m_pos).arg(message);
        }
        return false;
    }

    bool parseValue(Bencode::Value &value, int depth)
    {
        if (depth > 64) {
            return fail("maximum nesting depth exceeded");
        }
        if (m_pos >= m_data.size()) {
            return fail("unexpected end of data");
        }
        const int start = m_pos;
        const char c = m_data.at(m_pos);
        if (c == 'i') {
            if (!parseInteger(value)) {
                return false;
            }
        } else if (c == 'l') {
            ++m_pos;
            value = Bencode::Value();
            value.type = Bencode::Value::List;
            while (true) {
                if (m_pos >= m_data.size()) {
                    return fail("unterminated list");
                }
                if (m_data.at(m_pos) == 'e') {
                    ++m_pos;
                    break;
                }
                Bencode::Value child;
                if (!parseValue(child, depth + 1)) {
                    return false;
                }
                value.list.append(child);
            }
        } else if (c == 'd') {
            ++m_pos;
            value = Bencode::Value();
            value.type = Bencode::Value::Dict;
            while (true) {
                if (m_pos >= m_data.size()) {
                    return fail("unterminated dictionary");
                }
                if (m_data.at(m_pos) == 'e') {
                    ++m_pos;
                    break;
                }
                QByteArray key;
                if (!parseString(key)) {
                    return false;
                }
                Bencode::Value child;
                if (!parseValue(child, depth + 1)) {
                    return false;
                }
                value.dict.insert(key, child);
            }
        } else if (c >= '0' && c <= '9') {
            QByteArray bytes;
            if (!parseString(bytes)) {
                return false;
            }
            value = Bencode::Value();
            value.type = Bencode::Value::ByteString;
            value.bytes = bytes;
        } else {
            return fail("invalid value prefix");
        }
        value.start = start;
        value.end = m_pos;
        return true;
    }

    bool parseInteger(Bencode::Value &value)
    {
        ++m_pos; // 'i'
        const int digitsStart = m_pos;
        bool negative = false;
        if (m_pos < m_data.size() && m_data.at(m_pos) == '-') {
            negative = true;
            ++m_pos;
        }
        const int numberStart = m_pos;
        while (m_pos < m_data.size() && m_data.at(m_pos) >= '0' && m_data.at(m_pos) <= '9') {
            ++m_pos;
        }
        if (m_pos == numberStart) {
            return fail("integer has no digits");
        }
        if (m_pos - numberStart > 1 && m_data.at(numberStart) == '0') {
            return fail("integer has leading zero");
        }
        if (negative && m_pos - numberStart == 1 && m_data.at(numberStart) == '0') {
            return fail("negative zero is not valid");
        }
        if (m_pos >= m_data.size() || m_data.at(m_pos) != 'e') {
            return fail("unterminated integer");
        }
        bool ok = false;
        const QByteArray number = m_data.mid(digitsStart, m_pos - digitsStart);
        const qint64 parsed = number.toLongLong(&ok);
        if (!ok) {
            return fail("integer overflow");
        }
        ++m_pos; // 'e'
        value = Bencode::Value();
        value.type = Bencode::Value::Integer;
        value.intValue = parsed;
        return true;
    }

    bool parseString(QByteArray &bytes)
    {
        const int lengthStart = m_pos;
        while (m_pos < m_data.size() && m_data.at(m_pos) >= '0' && m_data.at(m_pos) <= '9') {
            ++m_pos;
        }
        if (m_pos == lengthStart) {
            return fail("string missing length");
        }
        if (m_pos - lengthStart > 1 && m_data.at(lengthStart) == '0') {
            return fail("string length has leading zero");
        }
        if (m_pos >= m_data.size() || m_data.at(m_pos) != ':') {
            return fail("string length missing colon");
        }
        bool ok = false;
        const qint64 length = m_data.mid(lengthStart, m_pos - lengthStart).toLongLong(&ok);
        if (!ok || length < 0) {
            return fail("invalid string length");
        }
        ++m_pos; // ':'
        if (length > (qint64)(m_data.size() - m_pos)) {
            return fail("string extends past end of data");
        }
        bytes = m_data.mid(m_pos, static_cast<int>(length));
        m_pos += static_cast<int>(length);
        return true;
    }

    const QByteArray &m_data;
    QString *m_error;
    int m_pos = 0;
};

bool parseV2FileTree(const Bencode::Value &tree, const QStringList &prefix,
                     QList<TorrentFileEntry> &out, QString *error)
{
    if (!tree.isDict()) {
        if (error) {
            *error = "file tree node is not a dictionary";
        }
        return false;
    }

    if (tree.contains("")) {
        const Bencode::Value leaf = tree.value("");
        if (!leaf.isDict() || !leaf.contains("length") || !leaf.value("length").isInteger()) {
            if (error) {
                *error = "file tree leaf is missing length";
            }
            return false;
        }
        if (!leaf.contains("pieces root") || !leaf.value("pieces root").isString()) {
            if (error) {
                *error = "file tree leaf is missing pieces root";
            }
            return false;
        }
        const QByteArray root = leaf.value("pieces root").bytes;
        if (root.size() != 32) {
            if (error) {
                *error = "file tree pieces root is not 32 bytes";
            }
            return false;
        }
        TorrentFileEntry entry;
        entry.memberPath = prefix.join('/');
        entry.length = leaf.value("length").intValue;
        entry.piecesRoot = root;
        out.append(entry);
    }

    for (auto it = tree.dict.constBegin(); it != tree.dict.constEnd(); ++it) {
        if (it.key().isEmpty()) {
            continue;
        }
        QStringList childPrefix = prefix;
        childPrefix.append(QString::fromUtf8(it.key()));
        if (!parseV2FileTree(it.value(), childPrefix, out, error)) {
            return false;
        }
    }
    return true;
}

} // namespace

Bencode::Value Bencode::Value::integer(qint64 value)
{
    Value result;
    result.type = Integer;
    result.intValue = value;
    return result;
}

Bencode::Value Bencode::Value::string(const QByteArray &value)
{
    Value result;
    result.type = ByteString;
    result.bytes = value;
    return result;
}

Bencode::Value Bencode::Value::listValue(const QList<Value> &value)
{
    Value result;
    result.type = List;
    result.list = value;
    return result;
}

Bencode::Value Bencode::Value::dictValue(const QMap<QByteArray, Value> &value)
{
    Value result;
    result.type = Dict;
    result.dict = value;
    return result;
}

bool Bencode::decode(const QByteArray &data, Value &value, QString *error)
{
    BencodeParser parser(data, error);
    return parser.parse(value);
}

QByteArray Bencode::encode(const Value &value)
{
    switch (value.type) {
    case Value::Integer:
        return QByteArray("i") + QByteArray::number(value.intValue) + 'e';
    case Value::ByteString:
        return QByteArray::number(value.bytes.size()) + ':' + value.bytes;
    case Value::List: {
        QByteArray out("l");
        for (const Value &child : value.list) {
            out += encode(child);
        }
        out += 'e';
        return out;
    }
    case Value::Dict: {
        QByteArray out("d");
        for (auto it = value.dict.constBegin(); it != value.dict.constEnd(); ++it) {
            out += encode(Value::string(it.key()));
            out += encode(it.value());
        }
        out += 'e';
        return out;
    }
    case Value::Invalid:
        break;
    }
    return QByteArray();
}

bool TorrentMetadata::fromBytes(const QByteArray &torrentBytes, TorrentMetadata &metadata,
                                QString *error)
{
    Bencode::Value root;
    if (!Bencode::decode(torrentBytes, root, error)) {
        return false;
    }
    if (!root.isDict() || !root.contains("info") || !root.value("info").isDict()) {
        if (error) {
            *error = "torrent is missing info dictionary";
        }
        return false;
    }

    const Bencode::Value info = root.value("info");
    const QByteArray infoBytes = torrentBytes.mid(info.start, info.end - info.start);
    if (infoBytes.isEmpty()) {
        if (error) {
            *error = "empty info dictionary";
        }
        return false;
    }

    metadata = TorrentMetadata();
    metadata.infohashV1 = QString::fromLatin1(
        QCryptographicHash::hash(infoBytes, QCryptographicHash::Sha1).toHex());
    metadata.infohashV2 = QString::fromLatin1(
        QCryptographicHash::hash(infoBytes, QCryptographicHash::Sha256).toHex());

    if (info.contains("name") && info.value("name").isString()) {
        metadata.name = QString::fromUtf8(info.value("name").bytes);
    }
    if (!info.contains("piece length") || !info.value("piece length").isInteger()
        || info.value("piece length").intValue <= 0) {
        if (error) {
            *error = "torrent has invalid piece length";
        }
        return false;
    }
    metadata.pieceLength = info.value("piece length").intValue;

    if (info.contains("meta version") && info.value("meta version").isInteger()) {
        metadata.metaVersion = static_cast<int>(info.value("meta version").intValue);
    } else {
        metadata.metaVersion = 1;
    }

    const bool hasPieces = info.contains("pieces") && info.value("pieces").isString();
    if (hasPieces) {
        metadata.v1Pieces = info.value("pieces").bytes;
        if (metadata.v1Pieces.size() % 20 != 0) {
            if (error) {
                *error = "v1 pieces length is not a multiple of 20";
            }
            return false;
        }
        metadata.m_hasV1 = true;
    }

    QList<TorrentFileEntry> v1Files;
    if (info.contains("files")) {
        if (!info.value("files").isList()) {
            if (error) {
                *error = "info.files is not a list";
            }
            return false;
        }
        for (const Bencode::Value &fileValue : info.value("files").list) {
            if (!fileValue.isDict() || !fileValue.contains("length")
                || !fileValue.value("length").isInteger()
                || fileValue.value("length").intValue < 0) {
                if (error) {
                    *error = "invalid entry in info.files";
                }
                return false;
            }
            TorrentFileEntry entry;
            entry.length = fileValue.value("length").intValue;
            QStringList parts;
            if (fileValue.contains("path") && fileValue.value("path").isList()) {
                for (const Bencode::Value &part : fileValue.value("path").list) {
                    if (part.isString()) {
                        parts.append(QString::fromUtf8(part.bytes));
                    }
                }
            }
            entry.memberPath = parts.join('/');
            if (fileValue.contains("attr") && fileValue.value("attr").isString()
                && fileValue.value("attr").bytes.contains('p')) {
                entry.isPadding = true;
            }
            if (entry.memberPath.startsWith(".pad/")) {
                entry.isPadding = true;
            }
            v1Files.append(entry);
        }
    } else if (info.contains("length") && info.value("length").isInteger()
               && info.value("length").intValue >= 0) {
        TorrentFileEntry entry;
        entry.length = info.value("length").intValue;
        if (info.contains("pieces root") && info.value("pieces root").isString()) {
            entry.piecesRoot = info.value("pieces root").bytes;
            if (entry.piecesRoot.size() != 32) {
                if (error) {
                    *error = "single-file v2 pieces root is not 32 bytes";
                }
                return false;
            }
        }
        v1Files.append(entry);
    }

    QList<TorrentFileEntry> v2Files;
    const bool hasFileTree = info.contains("file tree") && info.value("file tree").isDict();
    if (hasFileTree) {
        QString treeError;
        if (!parseV2FileTree(info.value("file tree"), QStringList(), v2Files, &treeError)) {
            if (error) {
                *error = treeError;
            }
            return false;
        }
        if (v2Files.isEmpty()) {
            if (error) {
                *error = "file tree contains no files";
            }
            return false;
        }
        metadata.m_hasV2 = true;
    } else if (metadata.metaVersion == 2) {
        const bool singleFileV2 = info.contains("length") && info.value("length").isInteger()
            && info.contains("pieces root") && info.value("pieces root").isString();
        if (!singleFileV2) {
            if (error) {
                *error = "v2 torrent is missing file tree";
            }
            return false;
        }
    }

    if (!hasFileTree && info.contains("pieces root") && info.value("pieces root").isString()) {
        if (v1Files.size() == 1) {
            v1Files.first().piecesRoot = info.value("pieces root").bytes;
            if (v1Files.first().piecesRoot.size() == 32) {
                metadata.m_hasV2 = true;
            }
        }
    }

    QHash<QString, QByteArray> v2Roots;
    for (const TorrentFileEntry &entry : v2Files) {
        v2Roots.insert(entry.memberPath, entry.piecesRoot);
    }

    metadata.files = v1Files;
    if (hasFileTree) {
        if (metadata.files.isEmpty()) {
            metadata.files = v2Files;
        } else {
            QSet<QString> seen;
            for (TorrentFileEntry &entry : metadata.files) {
                if (entry.isPadding) {
                    continue;
                }
                const auto it = v2Roots.constFind(entry.memberPath);
                if (it != v2Roots.constEnd()) {
                    entry.piecesRoot = it.value();
                    seen.insert(entry.memberPath);
                }
            }
            for (const TorrentFileEntry &v2Entry : v2Files) {
                if (!seen.contains(v2Entry.memberPath)) {
                    metadata.files.append(v2Entry);
                }
            }
        }
    }

    if (!metadata.m_hasV1 && metadata.m_hasV2 && metadata.metaVersion == 1) {
        metadata.metaVersion = 2;
    }
    if (!metadata.m_hasV1 && !metadata.m_hasV2) {
        if (error) {
            *error = "torrent has neither v1 pieces nor v2 file tree";
        }
        return false;
    }

    if (root.contains("piece layers") && root.value("piece layers").isDict()) {
        const Bencode::Value layers = root.value("piece layers");
        for (auto it = layers.dict.constBegin(); it != layers.dict.constEnd(); ++it) {
            if (it.key().size() == 32 && it.value().isString()) {
                metadata.pieceLayers.insert(it.key(), it.value().bytes);
            }
        }
    }

    if (!metadata.m_hasV1) {
        metadata.infohashV1.clear();
    }
    if (!metadata.m_hasV2) {
        metadata.infohashV2.clear();
    }

    qint64 v1Offset = 0;
    qint64 v2Offset = 0;
    for (TorrentFileEntry &entry : metadata.files) {
        entry.v1Offset = v1Offset;
        v1Offset += entry.length;
        if (!entry.isPadding) {
            entry.v2Offset = v2Offset;
            const qint64 pieces = (entry.length + metadata.pieceLength - 1) / metadata.pieceLength;
            v2Offset += pieces * metadata.pieceLength;
        }
        entry.offset = metadata.m_hasV1 ? entry.v1Offset : entry.v2Offset;
    }

    return true;
}

QList<const TorrentFileEntry *> TorrentMetadata::filesWithLength(qint64 length) const
{
    QList<const TorrentFileEntry *> result;
    for (const TorrentFileEntry &entry : files) {
        if (!entry.isPadding && entry.length == length) {
            result.append(&entry);
        }
    }
    return result;
}
