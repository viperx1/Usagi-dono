#ifndef TORRENTFILEHASH_H
#define TORRENTFILEHASH_H

#include <QString>
#include <QList>
#include <QHash>
#include <QMetaType>

struct TorrentV1PieceTask
{
    qint64 pieceIndex = 0;
    // Byte range within the local file that this task consumes.
    qint64 relativeStart = 0;
    qint64 length = 0;
    // Offset of the piece start relative to the member start. Negative for
    // the first boundary piece when the member is not piece-aligned.
    qint64 pieceRelativeStart = 0;
    bool boundary = false;
};

struct TorrentV1Schedule
{
    qint64 pieceLength = 0;
    QList<TorrentV1PieceTask> pieces;
    QList<TorrentV1PieceTask> boundaryPieces;
};

struct TorrentV2Schedule
{
    qint64 pieceLength = 0;
    bool needRoot = true;
    bool needLayer = true;
};

struct TorrentHashPlan
{
    QList<TorrentV1Schedule> v1Schedules;
    QList<TorrentV2Schedule> v2Schedules;

    bool isEmpty() const
    {
        for (const TorrentV1Schedule &schedule : v1Schedules) {
            if (!schedule.pieces.isEmpty() || !schedule.boundaryPieces.isEmpty()) {
                return false;
            }
        }
        return v2Schedules.isEmpty();
    }
};

struct TorrentHashResult
{
    // Key is "pieceLength:relativeStart" as produced by v1PieceKey().
    QHash<QString, QByteArray> v1Pieces;
    // Partial local bytes for v1 boundary pieces, keyed by piece start relative
    // to the member start (may be negative for the first piece).
    QHash<QString, QByteArray> v1BoundaryPieces;
    QByteArray v2Root;
    // Key is the v2 piece length; value is concatenated 32-byte piece hashes.
    QHash<qint64, QByteArray> v2PieceLayers;

    static QString v1PieceKey(qint64 pieceLength, qint64 relativeStart)
    {
        return QString("%1:%2").arg(pieceLength).arg(relativeStart);
    }

    bool hasV1Piece(qint64 pieceLength, qint64 relativeStart) const
    {
        return v1Pieces.contains(v1PieceKey(pieceLength, relativeStart));
    }

    QByteArray v1Piece(qint64 pieceLength, qint64 relativeStart) const
    {
        return v1Pieces.value(v1PieceKey(pieceLength, relativeStart));
    }

    bool hasV1Boundary(qint64 pieceLength, qint64 pieceRelativeStart) const
    {
        return v1BoundaryPieces.contains(v1PieceKey(pieceLength, pieceRelativeStart));
    }

    QByteArray v1Boundary(qint64 pieceLength, qint64 pieceRelativeStart) const
    {
        return v1BoundaryPieces.value(v1PieceKey(pieceLength, pieceRelativeStart));
    }
};

Q_DECLARE_METATYPE(TorrentHashResult)
Q_DECLARE_METATYPE(TorrentHashPlan)

#endif // TORRENTFILEHASH_H
