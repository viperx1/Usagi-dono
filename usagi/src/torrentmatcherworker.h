#ifndef TORRENTMATCHERWORKER_H
#define TORRENTMATCHERWORKER_H

#include <QObject>
#include <QStringList>
#include "torrentmatcher.h"

class TorrentMatcherWorker : public QObject
{
    Q_OBJECT
public:
    explicit TorrentMatcherWorker(const QStringList &searchPaths);

public slots:
    void setSearchPaths(const QStringList &paths);
    void requestHashPlan(quint64 requestId, const QString &localPath, qint64 fileSize);
    void requestEvaluate(quint64 requestId, int row, const QString &localPath,
                         qint64 fileSize, const TorrentHashResult &result);

signals:
    void hashPlanReady(quint64 requestId, QString localPath, TorrentHashPlan plan);
    void evaluationReady(quint64 requestId, int row, QString localPath, qint64 fileSize,
                         QList<TorrentMatchInfo> matches, bool usedFallback);

private:
    TorrentMatcher m_matcher;
};

#endif // TORRENTMATCHERWORKER_H
