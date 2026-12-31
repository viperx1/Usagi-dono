#ifndef TORRENTMETADATA_H
#define TORRENTMETADATA_H

#include <QByteArray>
#include <QList>
#include <QMap>
#include <QHash>
#include <QString>
#include "torrentfilehash.h"

class Bencode
{
public:
    struct Value
    {
        enum Type {
            Invalid,
            Integer,
            ByteString,
            List,
            Dict
        };

        Type type = Invalid;
        qint64 intValue = 0;
        QByteArray bytes;
        QList<Value> list;
        QMap<QByteArray, Value> dict;
        int start = 0;
        int end = 0;

        static Value integer(qint64 value);
        static Value string(const QByteArray &value);
        static Value listValue(const QList<Value> &value);
        static Value dictValue(const QMap<QByteArray, Value> &value);

        bool isDict() const { return type == Dict; }
        bool isList() const { return type == List; }
        bool isString() const { return type == ByteString; }
        bool isInteger() const { return type == Integer; }
        bool contains(const QByteArray &key) const { return isDict() && dict.contains(key); }
        const Value value(const QByteArray &key) const { return dict.value(key); }
    };

    static bool decode(const QByteArray &data, Value &value, QString *error = nullptr);
    static QByteArray encode(const Value &value);
};

struct TorrentFileEntry
{
    QString memberPath;
    qint64 length = 0;
    QByteArray piecesRoot;
    qint64 offset = 0;   // v1 stream offset when v1 exists, otherwise v2 piece-aligned offset
    qint64 v1Offset = 0;
    qint64 v2Offset = 0;
    bool isPadding = false;
};

struct TorrentMetadata
{
    QString name;
    qint64 pieceLength = 0;
    int metaVersion = 1;
    QList<TorrentFileEntry> files;
    QByteArray v1Pieces;
    QHash<QByteArray, QByteArray> pieceLayers;
    QString infohashV1;
    QString infohashV2;

    bool hasV1() const { return m_hasV1; }
    bool hasV2() const { return m_hasV2; }

    static bool fromBytes(const QByteArray &torrentBytes, TorrentMetadata &metadata,
                          QString *error = nullptr);

    QList<const TorrentFileEntry *> filesWithLength(qint64 length) const;

private:
    bool m_hasV1 = false;
    bool m_hasV2 = false;
};

#endif // TORRENTMETADATA_H
