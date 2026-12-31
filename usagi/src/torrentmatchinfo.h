#ifndef TORRENTMATCHINFO_H
#define TORRENTMATCHINFO_H

#include <QString>
#include <QByteArray>
#include <QMetaType>

struct TorrentMatchInfo
{
    QString torrentPath;
    QString infohashV1;
    QString infohashV2;
    QString memberPath;
    qint64 memberOffset = 0;
    int matchStatus = 0; // 0=unmatched, 1=exact_v1, 2=exact_v2, 3=assumed_v1
    QByteArray torrentBlob;
    qint64 matchedAt = 0;
};

Q_DECLARE_METATYPE(TorrentMatchInfo)

#endif // TORRENTMATCHINFO_H
