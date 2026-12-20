#include "hybriddeletionclassifier.h"
#include "deletionlockmanager.h"
#include "factorweightlearner.h"
#include "watchsessionmanager.h"
#include "logger.h"
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QRegularExpression>
#include <cmath>

HybridDeletionClassifier::HybridDeletionClassifier(
        const DeletionLockManager &lockManager,
        const FactorWeightLearner &learner,
        const WatchSessionManager &sessionManager,
        QObject *parent)
    : QObject(parent)
    , m_lockManager(lockManager)
    , m_learner(learner)
    , m_sessionManager(sessionManager)
{
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

namespace {
int fileVersionFromState(int state)
{
    if (state & 32) return 5;
    if (state & 16) return 4;
    if (state & 8) return 3;
    if (state & 4) return 2;
    return 1;
}

int parseEpisodeNumber(const QString &epno)
{
    static const QRegularExpression numericEp("(\\d+)");
    const QRegularExpressionMatch match = numericEp.match(epno);
    if (!match.hasMatch()) return 0;
    return match.captured(1).toInt();
}
}

void HybridDeletionClassifier::refreshCaches() const
{
    m_sessionManager.refreshPreferredLanguageCache();

    // Preload all local files once so tier checks can look up alternatives in
    // memory instead of issuing several queries per classified file.
    m_episodeAlternatives.clear();
    m_watchDistanceRows.clear();
    m_watchAverageBySession.clear();
    m_bulkCacheValid = true;

    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return;
    }
    QSqlQuery q(db);
    if (!q.exec("SELECT m.lid, m.eid, lf.path, f.state, f.quality, f.lang_dub, f.lang_sub "
                "FROM mylist m "
                "JOIN local_files lf ON lf.id = m.local_file "
                "LEFT JOIN file f ON f.fid = m.fid "
                "WHERE lf.path IS NOT NULL")) {
        return;
    }
    while (q.next()) {
        EpisodeAlternative alt;
        alt.lid       = q.value(0).toInt();
        alt.path      = q.value(2).toString();
        alt.state     = q.value(3).toInt();
        alt.quality   = q.value(4).toString();
        alt.audioLang = q.value(5).toString();
        alt.subLang   = q.value(6).toString();
        m_episodeAlternatives[q.value(1).toInt()].append(alt);
    }

    // Preload all local file episode positions for per-chain watch-distance averages.
    QSqlQuery posQ(db);
    if (posQ.exec("SELECT m.aid, e.epno "
                  "FROM mylist m "
                  "JOIN local_files lf ON lf.id = m.local_file "
                  "LEFT JOIN episode e ON e.eid = m.eid "
                  "WHERE lf.path IS NOT NULL AND lf.path != '' AND m.state != 3")) {
        while (posQ.next()) {
            const int aid = posQ.value(0).toInt();
            const int episode = parseEpisodeNumber(posQ.value(1).toString());
            if (aid > 0 && episode > 0) {
                m_watchDistanceRows.append(qMakePair(aid, episode));
            }
        }
    }
}

DeletionCandidate HybridDeletionClassifier::classify(int lid) const
{
    if (!m_bulkCacheValid) {
        refreshCaches();
    }

    DeletionCandidate c;
    c.lid = lid;

    // Fetch all metadata needed for classification in a single query.
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid()) {
        LOG(QString("HybridDeletionClassifier::classify() ERROR: default db connection INVALID for lid=%1").arg(lid));
        c.tier = DeletionTier::PROTECTED;
        c.reason = "Database connection invalid";
        return c;
    }
    if (!db.isOpen()) {
        LOG(QString("HybridDeletionClassifier::classify() ERROR: default db connection NOT OPEN for lid=%1").arg(lid));
        c.tier = DeletionTier::PROTECTED;
        c.reason = "Database connection not open";
        return c;
    }

    QSqlQuery q(db);
    q.prepare("SELECT m.aid, m.eid, lf.path, a.nameromaji, "
              "m.deletion_locked, a.hidden, m.viewed, "
              "f.fid, f.state, f.quality, f.lang_dub, f.lang_sub, "
              "f.gid, g.name, f.size, e.epno "
              "FROM mylist m "
              "LEFT JOIN local_files lf ON lf.id = m.local_file "
              "LEFT JOIN anime a ON a.aid = m.aid "
              "LEFT JOIN file f ON f.fid = m.fid "
              "LEFT JOIN `group` g ON g.gid = f.gid "
              "LEFT JOIN episode e ON e.eid = m.eid "
              "WHERE m.lid = :lid");
    q.bindValue(":lid", lid);
    if (!q.exec() || !q.next()) {
        LOG(QString("HybridDeletionClassifier: classify query failed for lid=%1: %2")
            .arg(lid).arg(q.lastError().text()));
        c.tier = DeletionTier::PROTECTED;
        c.reason = "File not found in database";
        return c;
    }
    c.aid       = q.value(0).toInt();
    c.eid       = q.value(1).toInt();
    c.filePath  = q.value(2).toString();
    c.animeName = q.value(3).toString();
    const int deletionLocked = q.value(4).toInt();
    const int hidden         = q.value(5).toInt();
    const int viewed         = q.value(6).toInt();
    const bool hasFile       = !q.value(7).isNull();
    const int state          = q.value(8).toInt();
    const QString quality    = q.value(9).toString();
    const QString audioLang  = q.value(10).toString();
    const QString subLang    = q.value(11).toString();
    const int gid            = q.value(12).toInt();
    const QString groupName  = q.value(13).toString();
    const qint64 fileSize    = q.value(14).toLongLong();
    const QString epno       = q.value(15).toString();

    c.gid        = gid;
    c.groupName  = groupName;
    c.quality    = quality;
    c.audioLang  = audioLang;
    c.subLang    = subLang;
    c.state      = state;
    c.fileSize   = fileSize;
    auto attachMeta = [&c](DeletionCandidate cand) {
        cand.aid       = c.aid;
        cand.eid       = c.eid;
        cand.filePath  = c.filePath;
        cand.animeName = c.animeName;
        cand.gid       = c.gid;
        cand.groupName = c.groupName;
        cand.quality   = c.quality;
        cand.audioLang = c.audioLang;
        cand.subLang   = c.subLang;
        cand.state     = c.state;
        cand.fileSize  = c.fileSize;
        return cand;
    };

    // ── Absolute protections ──
    if (deletionLocked > 0) {
        c.tier   = DeletionTier::PROTECTED;
        c.locked = true;
        c.reason = m_lockManager.isAnimeLocked(c.aid)
                   ? "Anime locked (highest rated kept)"
                   : "Episode locked (highest rated kept)";
        return c;
    }

    // Gap protection delegated to WatchSessionManager's existing wouldCreateGap logic
    // (called externally by DeletionQueue before acting on a candidate)

    // ── Tier 0: hidden anime ──
    if (hidden == 1) {
        c.tier = DeletionTier::HIDDEN_ANIME;
        c.learnedScore = 0.0;
        c.reason = "Hidden anime";
        return c;
    }

    // ── Tier 1: superseded revision ──
    if (hasFile) {
        DeletionCandidate t0 = classifyTier0(lid, c.eid, state);
        if (t0.tier == DeletionTier::SUPERSEDED_REVISION) {
            return attachMeta(t0);
        }
    }

    // ── Tier 2: low-quality duplicate ──
    if (hasFile) {
        DeletionCandidate t1 = classifyTier1(lid, c.eid, viewed, quality);
        if (t1.tier == DeletionTier::LOW_QUALITY_DUPLICATE) {
            return attachMeta(t1);
        }
    }

    // ── Tier 3: language mismatch ──
    DeletionCandidate t2 = classifyTier2(lid, c.eid, audioLang, subLang);
    if (t2.tier == DeletionTier::LANGUAGE_MISMATCH) {
        return attachMeta(t2);
    }

    // ── Tier 4: learned preference (plus procedural score contributions) ──
    if (viewed > 0) {
        DeletionCandidate t3 = classifyTier3(
            lid,
            computeStorageCost(fileSize),
            computeWatchDistanceInfo(c.aid, epno));
        return attachMeta(t3);
    }

    // ── Protected ──
    c.tier   = DeletionTier::PROTECTED;
    c.reason = "Protected (not eligible for deletion)";
    return c;
}

HybridDeletionClassifier::WatchDistanceInfo
HybridDeletionClassifier::computeWatchDistanceInfo(int aid, const QString &epno) const
{
    WatchDistanceInfo info;
    if (aid <= 0 || epno.isEmpty()) {
        return info;
    }
    const int episodeNumber = parseEpisodeNumber(epno);
    if (episodeNumber <= 0) {
        return info;
    }

    const auto [sessionAid, requestedOffset, sessionOffset] =
        m_sessionManager.findActiveSessionInSeriesChain(aid);
    if (sessionAid <= 0) {
        return info;
    }
    const int currentEpisode = m_sessionManager.getCurrentSessionEpisode(sessionAid);
    if (currentEpisode <= 0) {
        return info;
    }

    if (!m_watchAverageBySession.contains(sessionAid)) {
        const QList<int> chain = m_sessionManager.getSeriesChain(sessionAid);
        QHash<int, int> offsets;
        int offset = 0;
        for (int chainAid : chain) {
            offsets.insert(chainAid, offset);
            offset += m_sessionManager.getTotalEpisodesForAnime(chainAid);
        }

        const int sessionGlobalEpisode = offsets.value(sessionAid, sessionOffset) + currentEpisode;
        double sum = 0.0;
        int count = 0;
        for (const auto &row : m_watchDistanceRows) {
            if (!offsets.contains(row.first)) continue;
            const int fileGlobalEpisode = offsets.value(row.first) + row.second;
            sum += std::abs(fileGlobalEpisode - sessionGlobalEpisode);
            ++count;
        }
        m_watchAverageBySession.insert(sessionAid, count > 0 ? (sum / count) : 0.0);
    }

    const double average = m_watchAverageBySession.value(sessionAid, 0.0);
    const int fileGlobalEpisode = requestedOffset + episodeNumber;
    const int sessionGlobalEpisode = sessionOffset + currentEpisode;
    const int distance = std::abs(fileGlobalEpisode - sessionGlobalEpisode);
    const double excess = qMax(0.0, static_cast<double>(distance) - average);
    const double normalizedExcess =
        qMin(1.0, excess / qMax(1.0, average));

    info.known = true;
    info.distance = distance;
    info.average = average;
    info.penalty = WATCH_DISTANCE_FIXED_WEIGHT * normalizedExcess;
    return info;
}

double HybridDeletionClassifier::computeStorageCost(qint64 fileSize) const
{
    if (fileSize <= 0) {
        return NEUTRAL_FACTOR_VALUE;
    }
    // Log-scale size relative to a fixed global reference, inverted so the
    // factor follows the common convention: higher = cheaper to keep.
    const double normalizedSize =
        std::log1p(static_cast<double>(fileSize)) /
        std::log1p(static_cast<double>(STORAGE_COST_REFERENCE_BYTES));
    return qBound(0.0, 1.0 - normalizedSize, 1.0);
}

QMap<QString, double> HybridDeletionClassifier::buildFactors(double storageCost) const
{
    QMap<QString, double> factors;

    // storage_cost: inverted global log-size scale, higher = smaller file
    // (cheaper to keep); 0.5 when size is unknown.
    factors["storage_cost"] = qBound(0.0, storageCost, 1.0);

    // watch_recency: placeholder 0.5 (full implementation needs watch timestamps)
    factors["watch_recency"] = 0.5;

    // view_percentage: default 0.5 for no-session anime (Q5/Q11)
    factors["view_percentage"] = 0.5;

    return factors;
}

QMap<QString, double> HybridDeletionClassifier::normalizeFactors(int lid) const
{
    QSqlDatabase db = QSqlDatabase::database();
    QSqlQuery q(db);
    q.prepare("SELECT f.size FROM mylist m "
              "LEFT JOIN file f ON f.fid = m.fid "
              "WHERE m.lid = :lid");
    q.bindValue(":lid", lid);
    if (q.exec() && q.next()) {
        const qint64 fileSize = q.value(0).toLongLong();
        return buildFactors(computeStorageCost(fileSize));
    }
    return buildFactors(NEUTRAL_FACTOR_VALUE);
}

// ---------------------------------------------------------------------------
// Tier 1: superseded revision
// ---------------------------------------------------------------------------

DeletionCandidate HybridDeletionClassifier::classifyTier0(int lid, int eid, int state) const
{
    DeletionCandidate c;
    c.lid = lid;

    const int version = fileVersionFromState(state);
    const auto alternatives = m_episodeAlternatives.value(eid);
    for (const EpisodeAlternative &alt : alternatives) {
        if (alt.lid == lid) {
            continue;
        }
        if (fileVersionFromState(alt.state) > version) {
            c.tier = DeletionTier::SUPERSEDED_REVISION;
            c.replacementLid  = alt.lid;
            c.replacementPath = alt.path;
            c.reason = "Superseded by newer local revision";
            c.learnedScore = 0.0;
            return c;
        }
    }
    return c;
}

// ---------------------------------------------------------------------------
// Tier 2: low-quality duplicate
// ---------------------------------------------------------------------------

DeletionCandidate HybridDeletionClassifier::classifyTier1(int lid, int eid, int viewed,
                                                          const QString &quality) const
{
    DeletionCandidate c;
    c.lid = lid;

    if (viewed > 0) return c;  // Watched files don't qualify for T1

    // Check for higher-quality local file for the same episode
    const auto alternatives = m_episodeAlternatives.value(eid);
    for (const EpisodeAlternative &alt : alternatives) {
        if (alt.lid == lid) {
            continue;
        }
        if (alt.quality > quality) {
            c.tier = DeletionTier::LOW_QUALITY_DUPLICATE;
            c.replacementLid  = alt.lid;
            c.replacementPath = alt.path;
            c.reason = QString("Lower quality duplicate (quality: %1)").arg(quality);
            c.learnedScore = 0.0;
            return c;
        }
    }
    return c;
}

// ---------------------------------------------------------------------------
// Tier 3: language mismatch
// ---------------------------------------------------------------------------

DeletionCandidate HybridDeletionClassifier::classifyTier2(int lid, int eid,
                                                          const QString &audioLang,
                                                          const QString &subLang) const
{
    DeletionCandidate c;
    c.lid = lid;

    // Check if file doesn't match audio/subtitle preferences AND a better alternative exists.
    bool audioMatch = m_sessionManager.matchesPreferredAudioLanguageValue(audioLang);
    bool subMatch   = m_sessionManager.matchesPreferredSubtitleLanguageValue(subLang);

    if (audioMatch && subMatch) return c;

    LOG(QString("[T2] lid=%1 audioMatch=%2 subMatch=%3 dub='%4' sub='%5'")
        .arg(lid).arg(audioMatch).arg(subMatch).arg(audioLang, subLang));

    // Check if a better-matching alternative exists for the same episode
    const auto alternatives = m_episodeAlternatives.value(eid);
    for (const EpisodeAlternative &alt : alternatives) {
        if (alt.lid == lid) {
            continue;
        }
        const QString &altAudioLang = alt.audioLang;
        const QString &altSubLang   = alt.subLang;
        bool altAudio = m_sessionManager.matchesPreferredAudioLanguageValue(altAudioLang);
        bool altSub   = m_sessionManager.matchesPreferredSubtitleLanguageValue(altSubLang);
        // Alternative is better if it matches at least as well and better on at least one
        if ((altAudio || !audioMatch) && (altSub || !subMatch)
            && (altAudio > audioMatch || altSub > subMatch)) {
            c.tier = DeletionTier::LANGUAGE_MISMATCH;
            c.replacementLid  = alt.lid;
            c.replacementPath = alt.path;
            c.learnedScore = 0.0;

            QStringList parts;
            if (!audioMatch)
                parts << QString("dub: %1 → %2").arg(audioLang.isEmpty() ? "none" : audioLang,
                                                       altAudioLang.isEmpty() ? "none" : altAudioLang);
            if (!subMatch)
                parts << QString("sub: %1 → %2").arg(subLang.isEmpty() ? "none" : subLang,
                                                       altSubLang.isEmpty() ? "none" : altSubLang);
            c.reason = QString("Language mismatch (%1)").arg(parts.join(", "));
            return c;
        }
    }
    return c;
}

// ---------------------------------------------------------------------------
// Tier 4: learned preference
// ---------------------------------------------------------------------------

DeletionCandidate HybridDeletionClassifier::classifyTier3(
        int lid,
        double storageCost,
        const WatchDistanceInfo &watchInfo) const
{
    DeletionCandidate c;
    c.lid = lid;
    c.tier = DeletionTier::LEARNED_PREFERENCE;
    c.factorValues = buildFactors(storageCost);
    const double learnedScore = m_learner.computeScore(c.factorValues);
    c.learnedScore = learnedScore - watchInfo.penalty;
    if (watchInfo.known) {
        c.reason = QString("Score: %1 (watch distance: %2 eps, chain avg %3, penalty -%4)")
            .arg(c.learnedScore, 0, 'f', 2)
            .arg(watchInfo.distance)
            .arg(watchInfo.average, 0, 'f', 1)
            .arg(watchInfo.penalty, 0, 'f', 2);
    } else {
        c.reason = QString("Score: %1").arg(c.learnedScore, 0, 'f', 2);
    }
    return c;
}
