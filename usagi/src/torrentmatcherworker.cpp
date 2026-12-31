#include "torrentmatcherworker.h"

TorrentMatcherWorker::TorrentMatcherWorker(const QStringList &searchPaths)
    : m_matcher(nullptr)
{
    m_matcher.setTorrentSearchPaths(searchPaths);
}

void TorrentMatcherWorker::setSearchPaths(const QStringList &paths)
{
    m_matcher.setTorrentSearchPaths(paths);
}

void TorrentMatcherWorker::requestHashPlan(quint64 requestId, const QString &localPath,
                                          qint64 fileSize)
{
    const TorrentHashPlan plan = m_matcher.resolveHashPlan(localPath, fileSize);
    emit hashPlanReady(requestId, localPath, plan);
}

void TorrentMatcherWorker::requestEvaluate(quint64 requestId, int row,
                                           const QString &localPath, qint64 fileSize,
                                           const TorrentHashResult &result)
{
    bool usedFallback = false;
    const QList<TorrentMatchInfo> matches = m_matcher.evaluate(
        localPath, fileSize, result, nullptr, &usedFallback);
    emit evaluationReady(requestId, row, localPath, fileSize, matches, usedFallback);
}
