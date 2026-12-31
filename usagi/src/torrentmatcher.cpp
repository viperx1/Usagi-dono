#include "torrentmatcher.h"
#include "anidbapi.h"
#include "logger.h"
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QDateTime>
#include <QSet>
#include <QMap>
#include <QCryptographicHash>
#include <algorithm>

namespace {

struct V1Check
{
    bool ok = true;
    int verifiable = 0;
    bool allContained = true;
};

qint64 totalV1StreamLength(const TorrentMetadata &metadata)
{
    qint64 total = 0;
    for (const TorrentFileEntry &entry : metadata.files) {
        total += entry.length;
    }
    return total;
}

V1Check checkV1(const TorrentMetadata &metadata, const TorrentFileEntry &entry,
                const TorrentHashResult &result)
{
    V1Check check;
    if (entry.length <= 0) {
        check.ok = false;
        return check;
    }
    const qint64 pieceLength = metadata.pieceLength;
    const qint64 totalLength = totalV1StreamLength(metadata);
    const qint64 offset = entry.v1Offset;
    const qint64 end = offset + entry.length;
    if (pieceLength <= 0 || offset < 0 || end > totalLength) {
        check.ok = false;
        return check;
    }
    const qint64 firstPiece = offset / pieceLength;
    const qint64 lastPiece = (end - 1) / pieceLength;
    for (qint64 pieceIndex = firstPiece; pieceIndex <= lastPiece; ++pieceIndex) {
        const qint64 pieceStart = pieceIndex * pieceLength;
        const qint64 pieceEnd = qMin(pieceStart + pieceLength, totalLength);
        const bool contained = (pieceStart >= offset && pieceEnd <= end);
        if (!contained) {
            check.allContained = false;
            continue;
        }
        if (pieceIndex * 20 + 20 > metadata.v1Pieces.size()) {
            check.ok = false;
            return check;
        }
        const QByteArray expected = metadata.v1Pieces.mid(static_cast<int>(pieceIndex * 20), 20);
        const QByteArray actual = result.v1Piece(pieceLength, pieceStart - offset);
        if (actual.size() != 20 || actual != expected) {
            check.ok = false;
            return check;
        }
        ++check.verifiable;
    }
    return check;
}

enum class BoundaryCheckResult
{
    Verified,
    MissingNeighbor,
    Mismatch
};

QString normalizedSeparators(QString path)
{
    path.replace('\\', '/');
    return path;
}

bool resolveNeighborPath(const TorrentMetadata &metadata, const TorrentFileEntry &targetEntry,
                         const QString &localPath, const QString &memberPath,
                         QString &resolved)
{
    Q_UNUSED(metadata);
    const QString localAbs = normalizedSeparators(QFileInfo(localPath).absoluteFilePath());
    const QString localDir = normalizedSeparators(QFileInfo(localPath).absolutePath());
    const QString targetMember = normalizedSeparators(targetEntry.memberPath);
    const QString wantedMember = normalizedSeparators(memberPath);
    QStringList candidates;

    if (!targetMember.isEmpty() && localAbs.endsWith(targetMember, Qt::CaseInsensitive)) {
        const int pos = localAbs.size() - targetMember.size();
        if (pos == 0 || localAbs.at(pos - 1) == '/') {
            candidates.append(localAbs.left(pos) + wantedMember);
        }
    }

    const QString targetDir = QFileInfo(targetMember).path();
    if (targetDir != "." && !targetDir.isEmpty()
        && localDir.endsWith('/' + targetDir, Qt::CaseInsensitive)) {
        const int baseLen = localDir.size() - targetDir.size();
        if (baseLen >= 0) {
            candidates.append(localDir.left(baseLen) + wantedMember);
        }
    }

    candidates.append(localDir + '/' + wantedMember);
    candidates.append(localDir + '/' + QFileInfo(wantedMember).fileName());

    for (const QString &candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile()) {
            resolved = info.absoluteFilePath();
            return true;
        }
    }
    return false;
}

BoundaryCheckResult verifyV1BoundaryWithNeighbors(const TorrentMetadata &metadata,
                                                  const TorrentFileEntry &entry,
                                                  const TorrentHashResult &result,
                                                  const QString &localPath)
{
    const qint64 pieceLength = metadata.pieceLength;
    const qint64 totalLength = totalV1StreamLength(metadata);
    const qint64 offset = entry.v1Offset;
    const qint64 end = offset + entry.length;
    if (pieceLength <= 0 || end > totalLength) {
        return BoundaryCheckResult::MissingNeighbor;
    }
    const qint64 firstPiece = offset / pieceLength;
    const qint64 lastPiece = (end - 1) / pieceLength;
    bool anyMissing = false;

    for (qint64 pieceIndex = firstPiece; pieceIndex <= lastPiece; ++pieceIndex) {
        const qint64 pieceStart = pieceIndex * pieceLength;
        const qint64 pieceEnd = qMin(pieceStart + pieceLength, totalLength);
        const bool contained = (pieceStart >= offset && pieceEnd <= end);
        if (contained) {
            continue;
        }
        if (pieceIndex * 20 + 20 > metadata.v1Pieces.size()) {
            return BoundaryCheckResult::Mismatch;
        }

        QCryptographicHash hash(QCryptographicHash::Sha1);
        bool missing = false;
        qint64 fileStart = 0;
        for (const TorrentFileEntry &file : metadata.files) {
            const qint64 fileEnd = fileStart + file.length;
            const qint64 segStart = qMax(fileStart, pieceStart);
            const qint64 segEnd = qMin(fileEnd, pieceEnd);
            if (segEnd > segStart) {
                const qint64 segLength = segEnd - segStart;
                if (file.isPadding) {
                    qint64 remaining = segLength;
                    const QByteArray zeros(65536, '\0');
                    while (remaining > 0) {
                        const qsizetype chunk = static_cast<qsizetype>(
                            qMin<qint64>(remaining, zeros.size()));
                        hash.addData(QByteArrayView(zeros.constData(), chunk));
                        remaining -= chunk;
                    }
                } else if (file.memberPath == entry.memberPath
                           && file.v1Offset == entry.v1Offset) {
                    const QByteArray boundaryBytes =
                        result.v1Boundary(pieceLength, pieceStart - offset);
                    if (boundaryBytes.isEmpty()) {
                        missing = true;
                        break;
                    }
                    const qint64 localStartInMember =
                        qMax(pieceStart, offset) - offset;
                    const qint64 dataStart = (segStart - offset) - localStartInMember;
                    const qint64 dataEnd = dataStart + segLength;
                    if (dataStart < 0 || dataEnd > boundaryBytes.size()) {
                        missing = true;
                        break;
                    }
                    hash.addData(QByteArrayView(boundaryBytes.constData() + dataStart,
                                                static_cast<qsizetype>(segLength)));
                } else {
                    QString neighborPath;
                    if (!resolveNeighborPath(metadata, entry, localPath,
                                             file.memberPath, neighborPath)) {
                        missing = true;
                        break;
                    }
                    QFile neighborFile(neighborPath);
                    if (!neighborFile.open(QIODevice::ReadOnly)) {
                        missing = true;
                        break;
                    }
                    if (!neighborFile.seek(segStart - fileStart)) {
                        missing = true;
                        break;
                    }
                    const QByteArray bytes = neighborFile.read(segLength);
                    if (bytes.size() != segLength) {
                        missing = true;
                        break;
                    }
                    hash.addData(QByteArrayView(bytes.constData(),
                                                static_cast<qsizetype>(bytes.size())));
                }
            }
            fileStart = fileEnd;
        }

        if (missing) {
            anyMissing = true;
            continue;
        }
        const QByteArray expected = metadata.v1Pieces.mid(
            static_cast<int>(pieceIndex * 20), 20);
        if (hash.result() != expected) {
            return BoundaryCheckResult::Mismatch;
        }
    }

    return anyMissing ? BoundaryCheckResult::MissingNeighbor
                      : BoundaryCheckResult::Verified;
}

bool checkV2(const TorrentMetadata &metadata, const TorrentFileEntry &entry,
             const TorrentHashResult &result)
{
    if (entry.piecesRoot.size() != 32) {
        return false;
    }
    if (result.v2Root.size() != 32 || result.v2Root != entry.piecesRoot) {
        return false;
    }
    const QByteArray expectedLayer = metadata.pieceLayers.value(entry.piecesRoot);
    if (!expectedLayer.isEmpty()) {
        const QByteArray actualLayer = result.v2PieceLayers.value(metadata.pieceLength);
        if (actualLayer != expectedLayer) {
            return false;
        }
    }
    return true;
}

bool planSatisfiedByResult(const TorrentHashPlan &plan, const TorrentHashResult &result)
{
    for (const TorrentV1Schedule &schedule : plan.v1Schedules) {
        for (const TorrentV1PieceTask &task : schedule.pieces) {
            if (!result.hasV1Piece(schedule.pieceLength, task.pieceRelativeStart)) {
                return false;
            }
        }
        for (const TorrentV1PieceTask &task : schedule.boundaryPieces) {
            if (!result.hasV1Boundary(schedule.pieceLength, task.pieceRelativeStart)) {
                return false;
            }
        }
    }
    bool needsRoot = false;
    for (const TorrentV2Schedule &schedule : plan.v2Schedules) {
        if (schedule.needRoot) {
            needsRoot = true;
        }
        if (schedule.needLayer && !result.v2PieceLayers.contains(schedule.pieceLength)) {
            return false;
        }
    }
    if (needsRoot && result.v2Root.size() != 32) {
        return false;
    }
    return true;
}

} // namespace

TorrentMatcher::TorrentMatcher(AniDBApi *api)
    : m_api(api)
{
}

void TorrentMatcher::setTorrentSearchPaths(const QStringList &paths)
{
    QStringList normalized;
    for (const QString &path : paths) {
        if (path.trimmed().isEmpty()) {
            continue;
        }
        const QString absolute = QDir(path).absolutePath();
        if (!normalized.contains(absolute)) {
            normalized.append(absolute);
        }
    }
    m_searchPaths = normalized;
}

void TorrentMatcher::clearCache()
{
    m_cache.clear();
}

QStringList TorrentMatcher::discoverTorrentFiles(const QString &localPath) const
{
    QSet<QString> seen;
    QStringList result;

    auto addTorrentFile = [&](const QString &path) {
        const QString absolute = QFileInfo(path).absoluteFilePath();
        if (!seen.contains(absolute)) {
            seen.insert(absolute);
            result.append(absolute);
        }
    };

    auto scanDirectory = [&](const QString &directoryPath, bool recursive) {
        QDir dir(directoryPath);
        if (!dir.exists()) {
            return;
        }
        if (recursive) {
            QDirIterator it(directoryPath, QStringList() << "*.torrent",
                            QDir::Files, QDirIterator::Subdirectories);
            while (it.hasNext()) {
                addTorrentFile(it.next());
            }
        } else {
            const QFileInfoList entries = dir.entryInfoList(QStringList() << "*.torrent",
                                                            QDir::Files, QDir::Name);
            for (const QFileInfo &entry : entries) {
                addTorrentFile(entry.absoluteFilePath());
            }
        }
    };

    const QFileInfo localInfo(localPath);
    QString currentDir = localInfo.absolutePath();
    for (int level = 0; level < 4 && !currentDir.isEmpty(); ++level) {
        scanDirectory(currentDir, false);
        QDir dir(currentDir);
        const QString parent = dir.absolutePath();
        if (!dir.cdUp() || dir.absolutePath() == parent) {
            break;
        }
        currentDir = dir.absolutePath();
    }

    for (const QString &searchPath : m_searchPaths) {
        const QFileInfo info(searchPath);
        if (info.isFile()) {
            if (info.suffix().compare("torrent", Qt::CaseInsensitive) == 0) {
                addTorrentFile(info.absoluteFilePath());
            }
        } else if (info.isDir()) {
            scanDirectory(info.absoluteFilePath(), true);
        }
    }

    std::sort(result.begin(), result.end());
    return result;
}

const TorrentMatcher::CachedTorrent *TorrentMatcher::getCachedTorrent(const QString &torrentPath)
{
    const QFileInfo info(torrentPath);
    if (!info.exists() || !info.isFile()) {
        return nullptr;
    }
    const qint64 size = info.size();
    const qint64 mtimeMs = info.lastModified().toMSecsSinceEpoch();
    const auto existing = m_cache.constFind(torrentPath);
    if (existing != m_cache.constEnd()
        && existing->fileSize == size && existing->mtimeMs == mtimeMs) {
        return &existing.value();
    }

    CachedTorrent entry;
    entry.fileSize = size;
    entry.mtimeMs = mtimeMs;
    QFile file(torrentPath);
    if (!file.open(QIODevice::ReadOnly)) {
        LOG(QString("TorrentMatcher: cannot open torrent %1: %2")
            .arg(torrentPath, file.errorString()));
        m_cache.insert(torrentPath, entry);
        return nullptr;
    }
    entry.rawBytes = file.readAll();
    file.close();

    QString error;
    if (!TorrentMetadata::fromBytes(entry.rawBytes, entry.metadata, &error)) {
        LOG(QString("TorrentMatcher: skipping malformed torrent %1: %2")
            .arg(torrentPath, error));
        m_cache.insert(torrentPath, entry);
        return nullptr;
    }
    entry.valid = true;
    m_cache.insert(torrentPath, entry);
    const auto inserted = m_cache.constFind(torrentPath);
    return inserted == m_cache.constEnd() ? nullptr : &inserted.value();
}

QList<QString> TorrentMatcher::candidatePathsForFile(const QString &localPath, qint64 fileSize)
{
    QList<QString> candidates;
    const QStringList torrentFiles = discoverTorrentFiles(localPath);
    for (const QString &torrentPath : torrentFiles) {
        const CachedTorrent *cached = getCachedTorrent(torrentPath);
        if (!cached || !cached->valid) {
            continue;
        }
        if (!cached->metadata.filesWithLength(fileSize).isEmpty()) {
            candidates.append(torrentPath);
        }
    }
    LOG(QString("TorrentMatcher: indexed %1 torrent(s), %2 length candidate(s) for %3 (%4 bytes)")
        .arg(torrentFiles.size()).arg(candidates.size()).arg(localPath).arg(fileSize));
    return candidates;
}

TorrentHashPlan TorrentMatcher::resolveHashPlan(const QString &localPath, qint64 fileSize)
{
    TorrentHashPlan plan;
    const QList<QString> candidatePaths = candidatePathsForFile(localPath, fileSize);

    QMap<qint64, QMap<qint64, TorrentV1PieceTask>> v1Groups;
    QMap<qint64, QMap<QPair<qint64, qint64>, TorrentV1PieceTask>> v1BoundaryGroups;
    QMap<qint64, bool> v2Groups;

    for (const QString &torrentPath : candidatePaths) {
        const auto it = m_cache.constFind(torrentPath);
        if (it == m_cache.constEnd() || !it->valid) {
            continue;
        }
        const TorrentMetadata &metadata = it->metadata;
        const QList<const TorrentFileEntry *> entries = metadata.filesWithLength(fileSize);
        for (const TorrentFileEntry *entryPtr : entries) {
            const TorrentFileEntry &entry = *entryPtr;
            if (metadata.hasV1() && metadata.pieceLength > 0 && entry.length > 0) {
                const qint64 pieceLength = metadata.pieceLength;
                const qint64 totalLength = totalV1StreamLength(metadata);
                const qint64 offset = entry.v1Offset;
                const qint64 end = offset + entry.length;
                if (offset >= 0 && end <= totalLength) {
                    const qint64 firstPiece = offset / pieceLength;
                    const qint64 lastPiece = (end - 1) / pieceLength;
                    for (qint64 pieceIndex = firstPiece; pieceIndex <= lastPiece; ++pieceIndex) {
                        const qint64 pieceStart = pieceIndex * pieceLength;
                        const qint64 pieceEnd = qMin(pieceStart + pieceLength, totalLength);
                        if (pieceEnd <= pieceStart) {
                            continue;
                        }
                        if (pieceIndex * 20 + 20 > metadata.v1Pieces.size()) {
                            continue;
                        }
                        const bool contained = pieceStart >= offset && pieceEnd <= end;
                        if (contained) {
                            TorrentV1PieceTask task;
                            task.pieceIndex = pieceIndex;
                            task.relativeStart = pieceStart - offset;
                            task.pieceRelativeStart = task.relativeStart;
                            task.length = pieceEnd - pieceStart;
                            task.boundary = false;
                            v1Groups[pieceLength][task.relativeStart] = task;
                        } else if (!metadata.hasV2()) {
                            const qint64 localStart = qMax(pieceStart, offset) - offset;
                            const qint64 localEnd = qMin(pieceEnd, end) - offset;
                            if (localEnd > localStart) {
                                TorrentV1PieceTask task;
                                task.pieceIndex = pieceIndex;
                                task.relativeStart = localStart;
                                task.pieceRelativeStart = pieceStart - offset;
                                task.length = localEnd - localStart;
                                task.boundary = true;
                                v1BoundaryGroups[pieceLength][qMakePair(localStart, task.pieceRelativeStart)] = task;
                            }
                        }
                    }
                }
            }
            if (metadata.hasV2() && metadata.pieceLength > 0 && entry.piecesRoot.size() == 32) {
                v2Groups[metadata.pieceLength] = true;
            }
        }
    }

    QList<qint64> v1PieceLengths = v1Groups.keys();
    for (auto it = v1BoundaryGroups.constBegin(); it != v1BoundaryGroups.constEnd(); ++it) {
        if (!v1PieceLengths.contains(it.key())) {
            v1PieceLengths.append(it.key());
        }
    }
    std::sort(v1PieceLengths.begin(), v1PieceLengths.end());
    for (qint64 pieceLength : v1PieceLengths) {
        TorrentV1Schedule schedule;
        schedule.pieceLength = pieceLength;
        const QMap<qint64, TorrentV1PieceTask> &tasks = v1Groups.value(pieceLength);
        for (auto taskIt = tasks.constBegin(); taskIt != tasks.constEnd(); ++taskIt) {
            schedule.pieces.append(taskIt.value());
        }
        const QMap<QPair<qint64, qint64>, TorrentV1PieceTask> &boundaryTasks =
            v1BoundaryGroups.value(pieceLength);
        for (auto taskIt = boundaryTasks.constBegin(); taskIt != boundaryTasks.constEnd(); ++taskIt) {
            schedule.boundaryPieces.append(taskIt.value());
        }
        if (!schedule.pieces.isEmpty() || !schedule.boundaryPieces.isEmpty()) {
            plan.v1Schedules.append(schedule);
        }
    }
    for (auto v2It = v2Groups.constBegin(); v2It != v2Groups.constEnd(); ++v2It) {
        TorrentV2Schedule schedule;
        schedule.pieceLength = v2It.key();
        schedule.needRoot = true;
        schedule.needLayer = true;
        plan.v2Schedules.append(schedule);
    }
    return plan;
}

QList<TorrentMatchInfo> TorrentMatcher::evaluate(const QString &localPath,
                                                 qint64 fileSize,
                                                 const TorrentHashResult &result,
                                                 HashFileSource *fallbackSource,
                                                 bool *usedFallback)
{
    if (usedFallback) {
        *usedFallback = false;
    }
    const QList<QString> candidatePaths = candidatePathsForFile(localPath, fileSize);
    TorrentHashResult effectiveResult = result;
    const TorrentHashPlan plan = resolveHashPlan(localPath, fileSize);
    bool fallbackUsed = false;

    if (!candidatePaths.isEmpty() && !plan.isEmpty()
        && !planSatisfiedByResult(plan, effectiveResult)) {
        fallbackUsed = true;
        LOG(QString("TorrentMatcher: fallback second-pass verification for %1").arg(localPath));
        const FileHashSessionResult fallbackResult =
            FileHashSession::run(localPath, plan, fallbackSource);
        if (fallbackResult.status != 1) {
            LOG(QString("TorrentMatcher: fallback verification failed for %1 (status %2)")
                .arg(localPath).arg(fallbackResult.status));
            return {};
        }
        effectiveResult = fallbackResult.torrent;
    }
    if (usedFallback) {
        *usedFallback = fallbackUsed;
    }

    QList<TorrentMatchInfo> matches;
    for (const QString &torrentPath : candidatePaths) {
        const auto it = m_cache.constFind(torrentPath);
        if (it == m_cache.constEnd() || !it->valid) {
            continue;
        }
        const CachedTorrent &cached = it.value();
        const TorrentMetadata &metadata = cached.metadata;
        const QList<const TorrentFileEntry *> entries = metadata.filesWithLength(fileSize);
        for (const TorrentFileEntry *entryPtr : entries) {
            const TorrentFileEntry &entry = *entryPtr;
            V1Check v1;
            bool hasV1 = metadata.hasV1();
            if (hasV1) {
                v1 = checkV1(metadata, entry, effectiveResult);
                if (!v1.ok) {
                    LOG(QString("TorrentMatcher: v1 verification failed for %1 in %2")
                        .arg(localPath, torrentPath));
                    continue;
                }
                if (!metadata.hasV2() && v1.verifiable > 0 && !v1.allContained) {
                    const BoundaryCheckResult boundaryCheck =
                        verifyV1BoundaryWithNeighbors(metadata, entry, effectiveResult,
                                                      localPath);
                    if (boundaryCheck == BoundaryCheckResult::Mismatch) {
                        LOG(QString("TorrentMatcher: v1 boundary verification mismatch for %1 in %2")
                            .arg(localPath, torrentPath));
                        continue;
                    }
                    if (boundaryCheck == BoundaryCheckResult::Verified) {
                        v1.allContained = true;
                    }
                }
            }

            bool hasV2 = metadata.hasV2() && entry.piecesRoot.size() == 32;
            if (hasV2) {
                if (!checkV2(metadata, entry, effectiveResult)) {
                    LOG(QString("TorrentMatcher: v2 verification failed for %1 in %2")
                        .arg(localPath, torrentPath));
                    continue;
                }
            }

            int matchStatus = 0;
            if (hasV2) {
                matchStatus = 2; // exact_v2 (also covers hybrid v1+v2)
            } else if (hasV1 && v1.verifiable > 0) {
                if (v1.allContained) {
                    matchStatus = 1;
                } else {
                    matchStatus = 3;
                    LOG(QString("TorrentMatcher: assumed_v1 boundary pieces unverifiable for %1 in %2")
                        .arg(localPath, torrentPath));
                }
            } else {
                continue;
            }

            TorrentMatchInfo match;
            match.torrentPath = torrentPath;
            match.infohashV1 = metadata.infohashV1;
            match.infohashV2 = metadata.infohashV2;
            match.memberPath = entry.memberPath;
            match.memberOffset = entry.offset;
            match.matchStatus = matchStatus;
            match.torrentBlob = cached.rawBytes;
            match.matchedAt = QDateTime::currentSecsSinceEpoch();
            matches.append(match);
        }
    }

    std::sort(matches.begin(), matches.end(), [](const TorrentMatchInfo &a, const TorrentMatchInfo &b) {
        if (a.torrentPath != b.torrentPath) {
            return a.torrentPath < b.torrentPath;
        }
        return a.memberPath < b.memberPath;
    });

    for (const TorrentMatchInfo &match : matches) {
        LOG(QString("TorrentMatcher: matched %1 -> torrent=%2 status=%3 infohash_v1=%4 infohash_v2=%5 member=%6 offset=%7 mode=%8")
            .arg(localPath, match.torrentPath).arg(match.matchStatus)
            .arg(match.infohashV1, match.infohashV2, match.memberPath)
            .arg(match.memberOffset).arg(fallbackUsed ? "fallback" : "single-pass"));
    }
    return matches;
}

QList<TorrentMatchInfo> TorrentMatcher::evaluateAndStore(const QString &localPath,
                                                         qint64 fileSize,
                                                         const TorrentHashResult &result,
                                                         HashFileSource *fallbackSource)
{
    const QList<TorrentMatchInfo> matches = evaluate(localPath, fileSize, result,
                                                    fallbackSource);
    if (m_api) {
        m_api->replaceLocalFileTorrentMatches(localPath, matches);
    }
    return matches;
}
