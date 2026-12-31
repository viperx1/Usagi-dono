#ifndef TORRENTMATCHER_H
#define TORRENTMATCHER_H

#include <QString>
#include <QStringList>
#include <QHash>
#include <QList>
#include "torrentfilehash.h"
#include "torrentmetadata.h"
#include "torrentmatchinfo.h"
#include "hash/filehashsession.h"

class AniDBApi;

class TorrentMatcher
{
public:
    explicit TorrentMatcher(AniDBApi *api);

    void setTorrentSearchPaths(const QStringList &paths);
    QStringList torrentSearchPaths() const { return m_searchPaths; }
    void clearCache();

    TorrentHashPlan resolveHashPlan(const QString &localPath, qint64 fileSize);

    QList<TorrentMatchInfo> evaluate(const QString &localPath,
                                     qint64 fileSize,
                                     const TorrentHashResult &result,
                                     HashFileSource *fallbackSource = nullptr,
                                     bool *usedFallback = nullptr);

    QList<TorrentMatchInfo> evaluateAndStore(const QString &localPath,
                                             qint64 fileSize,
                                             const TorrentHashResult &result,
                                             HashFileSource *fallbackSource = nullptr);

private:
    struct CachedTorrent
    {
        bool valid = false;
        qint64 fileSize = -1;
        qint64 mtimeMs = 0;
        QByteArray rawBytes;
        TorrentMetadata metadata;
    };

    QStringList discoverTorrentFiles(const QString &localPath) const;
    const CachedTorrent *getCachedTorrent(const QString &torrentPath);
    QList<QString> candidatePathsForFile(const QString &localPath, qint64 fileSize);

    AniDBApi *m_api = nullptr;
    QStringList m_searchPaths;
    QHash<QString, CachedTorrent> m_cache;
};

#endif // TORRENTMATCHER_H
