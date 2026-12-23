#include "hybriddeletionclassifier.h"
#include "deletionlockmanager.h"
#include "factorweightlearner.h"
#include "watchsessionmanager.h"
#include "logger.h"
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QRegularExpression>
#include <QDateTime>
#include <QSet>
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

// AniDB quality is an ordered enum, not a string to compare lexically.
// Returns -1 when the quality is unknown/missing so incomplete metadata is
// never treated as evidence that a file is lower quality than another.
int qualityScore(const QString &quality)
{
    const QString q = quality.toLower().trimmed();
    if (q == "very high") return 5;
    if (q == "high") return 4;
    if (q == "medium") return 3;
    if (q == "low") return 2;
    if (q == "very low") return 1;
    if (q == "corrupted" || q == "eyecancer") return 0;
    return -1;
}

// Source category ranking. Higher = better original source category.
// Unknown/unmapped sources return 0 and are treated as neutral rather than
// proof that a file is lower quality.
int sourceRank(const QString &source)
{
    const QString s = source.trimmed().toLower();
    if (s.isEmpty() || s == "unknown") return 0;
    if (s.contains("blu-ray") || s.contains("bluray")
        || s.contains("hd-dvd") || s.contains("hddvd")) return 90;
    if (s.contains("dvd")) return 80;
    if (s.contains("www") || s == "web" || s.contains("web-dl")
        || s.contains("webdl") || s.contains("webrip")) return 70;
    if (s.contains("hdtv")) return 60;
    if (s.contains("laserdisc") || s == "ld") return 50;
    if (s == "dtv" || s.contains("digital tv")) return 40;
    if (s == "tv" || s.contains("tvrip")) return 30;
    if (s.contains("vhs")) return 20;
    if (s.contains("vcd") || s.contains("svcd") || s.contains("camcorder")) return 10;
    return 0;
}

// Codec generation ranking. Higher = more efficient/newer codec generation.
int codecQualityRank(const QString &codec)
{
    const QString c = codec.trimmed().toLower();
    if (c.isEmpty() || c == "unknown") return 0;
    if (c.contains("av1") || c.contains("av01")) return 60;
    if (c.contains("hevc") || c.contains("h265") || c.contains("h.265")
        || c.contains("x265")) return 50;
    if (c.contains("vp9") || c.contains("vp09")) return 45;
    if (c.contains("h264") || c.contains("h.264") || c.contains("avc")
        || c.contains("x264")) return 40;
    if (c.contains("xvid") || c.contains("divx") || c.contains("mpeg4")
        || c.contains("h263")) return 20;
    if (c.contains("mpeg2") || c.contains("mpeg-2")) return 10;
    return 0;
}


QString episodeLabelFor(const QString &epnoRaw, const QString &nameRaw)
{
    const QString epno = epnoRaw.trimmed();
    const QString name = nameRaw.trimmed();
    if (!epno.isEmpty()) {
        return name.isEmpty() ? QString("Ep %1").arg(epno)
                              : QString("Ep %1 - %2").arg(epno, name);
    }
    return name;
}
}

void HybridDeletionClassifier::refreshCaches() const
{
    m_sessionManager.refreshPreferredLanguageCache();

    // Preload all local files once so tier checks can look up alternatives in
    // memory instead of issuing several queries per classified file.
    m_episodeAlternatives.clear();
    m_watchedAtByEid.clear();
    m_viewDateByEid.clear();
    m_lastWatchedByAid.clear();
    m_episodeWatched.clear();
    m_groupPreferenceEdges.clear();
    m_bulkCacheValid = true;

    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        return;
    }
    m_groupPreferences.ensureTablesExist();
    m_groupPreferenceEdges = m_groupPreferences.allPreferences();

    m_preferredBitrate = 3.5;
    {
        QSqlQuery bitrateQ(db);
        if (bitrateQ.exec("SELECT value FROM settings WHERE name = 'preferredBitrate'")
                && bitrateQ.next()) {
            const double configured = bitrateQ.value(0).toDouble();
            if (configured > 0.0) {
                m_preferredBitrate = configured;
            }
        }
    }

    QSqlQuery q(db);
    if (!q.exec("SELECT m.lid, m.eid, lf.path, f.state, f.quality, f.lang_dub, f.lang_sub, "
                "f.gid, g.name, f.size, f.bitrate_video, f.resolution, f.codec_video, f.length, "
                "f.source "
                "FROM mylist m "
                "JOIN local_files lf ON lf.id = m.local_file "
                "LEFT JOIN file f ON f.fid = m.fid "
                "LEFT JOIN `group` g ON g.gid = f.gid "
                "WHERE lf.path IS NOT NULL AND m.state != 3")) {
        return;
    }
    while (q.next()) {
        EpisodeAlternative alt;
        alt.lid          = q.value(0).toInt();
        alt.path         = q.value(2).toString();
        alt.state        = q.value(3).toInt();
        alt.quality      = q.value(4).toString();
        alt.audioLang    = q.value(5).toString();
        alt.subLang      = q.value(6).toString();
        alt.gid          = q.value(7).toInt();
        alt.groupName    = q.value(8).toString();
        alt.fileSize     = q.value(9).toLongLong();
        alt.videoBitrate = q.value(10).toInt();
        alt.resolution   = q.value(11).toString();
        alt.videoCodec   = q.value(12).toString();
        alt.length       = q.value(13).toLongLong();
        alt.source       = q.value(14).toString();

        // Q12/Q16/Q39/Q43: highest-rated under a lock uses subtitle
        // preference rank first, then audio preference rank, then the
        // composite technical quality score.
        alt.subtitleRank = preferredLanguageRank(alt.subLang, m_sessionManager.m_preferredSubList);
        alt.audioRank    = preferredLanguageRank(alt.audioLang, m_sessionManager.m_preferredAudioList);
        if (alt.subtitleRank > 0 && alt.audioRank > 0) {
            alt.languageTier = 3;  // both subtitle and audio match
        } else if (alt.subtitleRank > 0) {
            alt.languageTier = 2;  // subtitle only
        } else if (alt.audioRank > 0) {
            alt.languageTier = 1;  // audio only
        } else {
            alt.languageTier = 0;
        }
        alt.compositeQuality = computeCompositeQuality(alt);
        m_episodeAlternatives[q.value(1).toInt()].append(alt);
    }

    // Preload episode-level watch timestamps. The local watched_episodes
    // timestamp takes precedence; an episode's max viewdate is the fallback
    // when no local timestamp exists.
    QSqlQuery watchedQ(db);
    if (watchedQ.exec("SELECT eid, MAX(watched_at) FROM watched_episodes "
                      "WHERE eid > 0 AND watched_at > 0 GROUP BY eid")) {
        while (watchedQ.next()) {
            const int eid = watchedQ.value(0).toInt();
            const qint64 timestamp = watchedQ.value(1).toLongLong();
            if (eid > 0 && timestamp > 0) {
                m_watchedAtByEid.insert(eid, timestamp);
            }
        }
    }
    if (watchedQ.exec("SELECT eid FROM watched_episodes WHERE eid > 0")) {
        while (watchedQ.next()) {
            const int eid = watchedQ.value(0).toInt();
            if (eid > 0) m_episodeWatched.insert(eid);
        }
    }

    // Watch status is an episode property: any file of the episode marked
    // viewed (or with a viewdate) marks the whole episode watched, so
    // duplicate releases of the same episode are treated consistently.
    QSqlQuery viewedQ(db);
    if (viewedQ.exec("SELECT DISTINCT eid FROM mylist "
                     "WHERE eid > 0 AND (viewed > 0 OR COALESCE(viewdate, 0) > 0)")) {
        while (viewedQ.next()) {
            const int eid = viewedQ.value(0).toInt();
            if (eid > 0) m_episodeWatched.insert(eid);
        }
    }

    QSqlQuery viewQ(db);
    if (viewQ.exec("SELECT eid, MAX(COALESCE(viewdate, 0)) FROM mylist "
                   "WHERE aid > 0 AND eid > 0 GROUP BY eid")) {
        while (viewQ.next()) {
            const int eid = viewQ.value(0).toInt();
            const qint64 timestamp = viewQ.value(1).toLongLong();
            if (eid > 0 && timestamp > 0) {
                m_viewDateByEid.insert(eid, timestamp);
            }
        }
    }

    // Preload an anime-level fallback timestamp (latest activity across the
    // whole anime) for episodes that have no episode-level timestamp.
    QSqlQuery animeQ(db);
    if (animeQ.exec("SELECT m.aid, "
                    "MAX(COALESCE(NULLIF(we.watched_at, 0), "
                    "             NULLIF(m.viewdate, 0), "
                    "             NULLIF(m.last_played, 0), 0)) "
                    "FROM mylist m "
                    "LEFT JOIN watched_episodes we ON we.eid = m.eid "
                    "WHERE m.aid > 0 "
                    "GROUP BY m.aid")) {
        while (animeQ.next()) {
            const int aid = animeQ.value(0).toInt();
            const qint64 timestamp = animeQ.value(1).toLongLong();
            if (aid > 0 && timestamp > 0) {
                m_lastWatchedByAid.insert(aid, timestamp);
            }
        }
    }
}

int HybridDeletionClassifier::preferredLanguageRank(
        const QString &langValue, const QStringList &prefList) const
{
    if (langValue.trimmed().isEmpty() || prefList.isEmpty()) {
        return 0;
    }
    const QStringList fileLangs =
        langValue.toLower().trimmed().split('\'', Qt::SkipEmptyParts);
    int bestIndex = -1;
    for (const QString &rawLang : fileLangs) {
        const QString lang = rawLang.trimmed();
        if (lang.isEmpty()) continue;
        for (int i = 0; i < prefList.size(); ++i) {
            if (lang == prefList.at(i).trimmed()) {
                if (bestIndex < 0 || i < bestIndex) bestIndex = i;
                break;
            }
        }
    }
    if (bestIndex < 0) return 0;
    return prefList.size() - bestIndex;
}

double HybridDeletionClassifier::computeCompositeQuality(
        const EpisodeAlternative &alt) const
{
    const double megapixels = qMax(0.0, m_sessionManager.getResolutionMegapixels(alt.resolution));
    const double resolutionScore = std::log2(1.0 + megapixels);

    double actualMbps = 0.0;
    if (alt.videoBitrate > 0) {
        actualMbps = alt.videoBitrate / 1000.0;
    } else if (alt.fileSize > 0 && alt.length > 0) {
        actualMbps = (static_cast<double>(alt.fileSize) * 8.0 / alt.length) / 1000000.0;
    }
    const double resolutionScale = megapixels / 2.07;
    const double expectedMbps = m_preferredBitrate * resolutionScale;
    const double bitrateNorm = (actualMbps > 0.0 && expectedMbps > 0.0)
        ? qMin(2.0, actualMbps / expectedMbps)
        : 0.0;

    const int rank = qualityScore(alt.quality);
    // Unknown AniDB quality is neutral (medium-like) rather than treated as
    // proof that the file is worse than a known-quality duplicate.
    const double qualityComponent = (rank >= 0 ? rank : 3) * 0.5;

    // Source and codec generation are ranked separately before this score;
    // bitrate density here is resolution-normalized raw bitrate only.
    return resolutionScore + bitrateNorm + qualityComponent;
}

bool HybridDeletionClassifier::isHigherRatedAlternative(
        const EpisodeAlternative &lhs, const EpisodeAlternative &rhs) const
{
    // Explicit user group preference always wins within an episode: a file
    // from a preferred group must never become the deletable duplicate while
    // a lower-preferred group's file is kept.
    if (lhs.gid > 0 && rhs.gid > 0 && lhs.gid != rhs.gid) {
        const bool lhsPreferred = isHigherPreferredGroup(lhs.gid, rhs.gid);
        const bool rhsPreferred = isHigherPreferredGroup(rhs.gid, lhs.gid);
        if (lhsPreferred != rhsPreferred) {
            return lhsPreferred;
        }
    }
    // A newer file revision always supersedes an older revision of the same
    // episode (unless the older file belongs to a preferred group, handled
    // above). This ensures v2 is kept and v1 is the superseded candidate.
    const int lhsVersion = fileVersionFromState(lhs.state);
    const int rhsVersion = fileVersionFromState(rhs.state);
    if (lhsVersion != rhsVersion) {
        return lhsVersion > rhsVersion;
    }
    if (lhs.languageTier != rhs.languageTier) {
        return lhs.languageTier > rhs.languageTier;
    }
    if (lhs.subtitleRank != rhs.subtitleRank) {
        return lhs.subtitleRank > rhs.subtitleRank;
    }
    if (lhs.audioRank != rhs.audioRank) {
        return lhs.audioRank > rhs.audioRank;
    }
    const int lhsSourceRank = sourceRank(lhs.source);
    const int rhsSourceRank = sourceRank(rhs.source);
    if (lhsSourceRank > 0 && rhsSourceRank > 0
            && lhsSourceRank != rhsSourceRank) {
        return lhsSourceRank > rhsSourceRank;
    }
    const int lhsCodecRank = codecQualityRank(lhs.videoCodec);
    const int rhsCodecRank = codecQualityRank(rhs.videoCodec);
    if (lhsCodecRank != rhsCodecRank) {
        return lhsCodecRank > rhsCodecRank;
    }
    if (std::abs(lhs.compositeQuality - rhs.compositeQuality) > 1e-9) {
        return lhs.compositeQuality > rhs.compositeQuality;
    }
    // Same quality: keep the smaller file (prefer deleting the larger copy).
    if (lhs.fileSize != rhs.fileSize) {
        return lhs.fileSize < rhs.fileSize;
    }
    return lhs.lid < rhs.lid;
}

bool HybridDeletionClassifier::isHighestRatedForEpisode(int lid, int eid) const
{
    const auto it = m_episodeAlternatives.constFind(eid);
    if (it == m_episodeAlternatives.constEnd() || it.value().isEmpty()) {
        // Fail safe: if the active file set cannot be determined, keep locked
        // files protected rather than risking deletion of the last copy.
        return true;
    }
    const QList<EpisodeAlternative> &alts = it.value();
    const EpisodeAlternative *best = nullptr;
    bool foundCurrent = false;
    for (const EpisodeAlternative &alt : alts) {
        if (alt.lid == lid) foundCurrent = true;
        if (!best || isHigherRatedAlternative(alt, *best)) {
            best = &alt;
        }
    }
    if (!foundCurrent || !best) {
        return true;
    }
    return best->lid == lid;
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

    const QString animeTitleExpr = QStringLiteral(
        "COALESCE(NULLIF(a.nameromaji, ''), "
        "(SELECT t.title FROM anime_titles t WHERE t.aid = a.aid "
        "ORDER BY CASE WHEN t.type = 1 AND t.language = 'x-jat' THEN 0 "
        "WHEN t.type = 1 THEN 1 "
        "WHEN t.type = 4 AND t.language = 'en' THEN 2 "
        "WHEN t.type = 2 AND t.language = 'x-jat' THEN 3 "
        "WHEN t.type = 4 THEN 4 "
        "WHEN t.type = 2 THEN 5 ELSE 6 END, t.title LIMIT 1), '')");
    QSqlQuery q(db);
    q.prepare(QString("SELECT m.aid, m.eid, lf.path, %1, "
              "m.deletion_locked, a.hidden, m.viewed, "
              "f.fid, f.state, f.quality, f.lang_dub, f.lang_sub, "
              "f.gid, g.name, f.size, e.epno, "
              "f.bitrate_video, f.resolution, f.codec_video, f.length, m.state, "
              "f.source, f.codec_audio, f.bitrate_audio, e.name, e.nameromaji "
              "FROM mylist m "
              "LEFT JOIN local_files lf ON lf.id = m.local_file "
              "LEFT JOIN anime a ON a.aid = m.aid "
              "LEFT JOIN file f ON f.fid = m.fid "
              "LEFT JOIN `group` g ON g.gid = f.gid "
              "LEFT JOIN episode e ON e.eid = m.eid "
              "WHERE m.lid = :lid").arg(animeTitleExpr));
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
    const int fileViewed     = q.value(6).toInt();
    const bool hasFile       = !q.value(7).isNull();
    const int state          = q.value(8).toInt();
    const QString quality    = q.value(9).toString();
    const QString audioLang  = q.value(10).toString();
    const QString subLang    = q.value(11).toString();
    const int gid            = q.value(12).toInt();
    const QString groupName  = q.value(13).toString();
    const qint64 fileSize    = q.value(14).toLongLong();
    const QString epno       = q.value(15).toString();
    const int bitrateKbps    = q.value(16).toInt();
    const QString resolution = q.value(17).toString();
    const QString codec      = q.value(18).toString();
    const qint64 lengthSecs  = q.value(19).toLongLong();
    const int mylistState    = q.value(20).toInt();
    const QString source     = q.value(21).toString();
    const QString audioCodec = q.value(22).toString();
    const int audioBitrate   = q.value(23).toInt();
    QString episodeName      = q.value(24).toString().trimmed();
    if (episodeName.isEmpty()) episodeName = q.value(25).toString().trimmed();

    // Watched status comes from the episode, never from an individual file's
    // mylist.viewed flag (duplicate releases can have divergent flags).
    const bool viewed = c.eid > 0
        ? m_episodeWatched.contains(c.eid)
        : (fileViewed > 0);

    c.gid          = gid;
    c.groupName    = groupName;
    c.quality      = quality;
    c.source       = source;
    c.resolution   = resolution;
    c.videoCodec   = codec;
    c.videoBitrate = bitrateKbps;
    c.audioCodec   = audioCodec;
    c.audioBitrate = audioBitrate;
    c.length       = static_cast<int>(lengthSecs);
    c.audioLang    = audioLang;
    c.subLang      = subLang;
    c.state        = state;
    c.fileSize     = fileSize;
    c.episodeLabel = episodeLabelFor(epno, episodeName);
    auto attachMeta = [&c](DeletionCandidate cand) {
        cand.aid          = c.aid;
        cand.eid          = c.eid;
        cand.filePath     = c.filePath;
        cand.animeName    = c.animeName;
        cand.episodeLabel = c.episodeLabel;
        cand.gid          = c.gid;
        cand.groupName    = c.groupName;
        cand.quality      = c.quality;
        cand.source       = c.source;
        cand.resolution   = c.resolution;
        cand.videoCodec   = c.videoCodec;
        cand.videoBitrate = c.videoBitrate;
        cand.audioCodec   = c.audioCodec;
        cand.audioBitrate = c.audioBitrate;
        cand.length       = c.length;
        cand.audioLang    = c.audioLang;
        cand.subLang      = c.subLang;
        cand.state        = c.state;
        cand.fileSize     = c.fileSize;
        return cand;
    };

    // ── Absolute protections ──
    if (mylistState == 3) {
        c.tier   = DeletionTier::PROTECTED;
        c.reason = "Marked as deleted";
        return c;
    }
    const bool animeLocked = m_lockManager.isAnimeLocked(c.aid);
    const bool episodeLocked = m_lockManager.isEpisodeLocked(c.eid);
    const bool hasLock = deletionLocked > 0 || animeLocked || episodeLocked;
    bool lockedDuplicate = false;
    if (hasLock) {
        // A lock keeps exactly one file per locked episode: its highest-rated
        // local file. Lower-rated duplicates remain eligible for deletion.
        if (isHighestRatedForEpisode(lid, c.eid)) {
            c.tier   = DeletionTier::PROTECTED;
            c.locked = true;
            const bool reasonIsAnime = animeLocked || (!episodeLocked && deletionLocked == 2);
            c.reason = reasonIsAnime
                       ? "Anime locked (highest rated kept)"
                       : "Episode locked (highest rated kept)";
            return c;
        }
        lockedDuplicate = true;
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

    // ── Group-preference duplicate ──
    // For duplicate local files of the same episode, an explicit group
    // preference decides directly: the lower-ranked group's file is deleted
    // procedurally (Tier 2) instead of competing in the learned ranking.
    if (gid > 0) {
        DeletionCandidate dup = classifyGroupPreferenceDuplicate(lid, c.eid, gid, groupName);
        if (dup.tier == DeletionTier::LOW_QUALITY_DUPLICATE) {
            LOG(QString("[T2] group preference duplicate lid=%1 gid=%2 replacedBy lid=%3")
                .arg(lid).arg(gid).arg(dup.replacementLid));
            return attachMeta(dup);
        }
    }

    // ── Tier 1: superseded revision ──
    if (hasFile) {
        DeletionCandidate t0 = classifyTier0(lid, c.eid, state, gid);
        if (t0.tier == DeletionTier::SUPERSEDED_REVISION) {
            return attachMeta(t0);
        }
    }

    // ── Tier 2: low-quality duplicate ──
    if (hasFile) {
        DeletionCandidate t1 = classifyTier1(lid, c.eid, viewed, quality, gid);
        if (t1.tier == DeletionTier::LOW_QUALITY_DUPLICATE) {
            return attachMeta(t1);
        }
    }

    // ── Tier 3: language mismatch ──
    DeletionCandidate t2 = classifyTier2(lid, c.eid, audioLang, subLang, gid);
    if (t2.tier == DeletionTier::LANGUAGE_MISMATCH) {
        return attachMeta(t2);
    }

    // ── Tier 4: learned preference (plus procedural score contributions) ──
    // A non-best duplicate of a locked episode is redundant content even when
    // the episode is still unwatched: the lock already keeps its best copy.
    if (viewed > 0 || lockedDuplicate) {
        DeletionCandidate t3 = classifyTier3(
            lid,
            computeStorageDensity(fileSize, bitrateKbps, resolution, codec, lengthSecs),
            c.aid,
            c.eid,
            computeWatchDistanceInfo(c.aid, epno));
        if (lockedDuplicate && viewed <= 0) {
            t3.reason = QString("Duplicate in locked episode (highest rated kept). %1")
                .arg(t3.reason);
        }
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

    const int fileGlobalEpisode = requestedOffset + episodeNumber;
    const int sessionGlobalEpisode = sessionOffset + currentEpisode;
    const int distance = std::abs(fileGlobalEpisode - sessionGlobalEpisode);

    info.known = true;
    info.distance = distance;
    // Raw monotonic ranking: every episode of distance from the current
    // session position adds the same fixed penalty. No baseline or clamp.
    info.penalty = WATCH_DISTANCE_PER_EPISODE * distance;
    return info;
}

double HybridDeletionClassifier::computeStorageDensity(
        qint64 fileSize, int bitrateKbps, const QString &resolution,
        const QString &codec, qint64 lengthSeconds) const
{
    double bitrateMbps = 0.0;
    if (bitrateKbps > 0) {
        bitrateMbps = bitrateKbps / 1000.0;
    } else if (fileSize > 0 && lengthSeconds > 0) {
        bitrateMbps = (static_cast<double>(fileSize) * 8.0 / lengthSeconds) / 1000000.0;
    }
    if (bitrateMbps <= 0.0) {
        return 0.0;  // No known bitrate -> no storage penalty.
    }

    const double megapixels = m_sessionManager.getResolutionMegapixels(resolution);
    const double resolutionScale = megapixels / 2.07;
    const double codecEfficiency = m_sessionManager.getCodecEfficiency(codec);
    if (resolutionScale <= 0.0 || codecEfficiency <= 0.0) {
        return 0.0;
    }

    // Raw bitrate density in 1080p H.264-equivalent Mbps. No baseline or
    // threshold: higher = more bits per pixel per codec-efficiency unit.
    return qMax(0.0, bitrateMbps / (resolutionScale * codecEfficiency));
}

double HybridDeletionClassifier::computeWatchRecency(int aid, int eid) const
{
    qint64 timestamp = 0;
    if (eid > 0) {
        timestamp = m_watchedAtByEid.value(eid, 0);
        if (timestamp <= 0) {
            timestamp = m_viewDateByEid.value(eid, 0);
        }
    }
    if (timestamp <= 0 && aid > 0) {
        timestamp = m_lastWatchedByAid.value(aid, 0);
    }
    if (timestamp <= 0) {
        return NEUTRAL_FACTOR_VALUE;
    }

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    const double daysSince = qMax(0.0, static_cast<double>(now - timestamp) / 86400.0);
    return qBound(0.0, std::exp(-daysSince / WATCH_RECENCY_TIME_CONSTANT_DAYS), 1.0);
}

double HybridDeletionClassifier::computeViewPercentage(int aid) const
{
    if (aid <= 0) {
        return NEUTRAL_FACTOR_VALUE;
    }

    const QList<int> chain = m_sessionManager.getSeriesChain(aid);
    int watchedEpisodes = 0;
    int totalEpisodes = 0;
    bool hasSession = false;

    for (int chainAid : chain) {
        if (m_sessionManager.m_sessions.contains(chainAid)) {
            hasSession = true;
            watchedEpisodes += m_sessionManager.m_sessions.value(chainAid).watchedEpisodesCount();
        }
        totalEpisodes += m_sessionManager.getTotalEpisodesForAnime(chainAid);
    }

    if (!hasSession || totalEpisodes <= 0) {
        return NEUTRAL_FACTOR_VALUE;
    }
    return qBound(0.0, static_cast<double>(watchedEpisodes) / totalEpisodes, 1.0);
}

QMap<QString, double> HybridDeletionClassifier::buildFactors(double storageDensity,
                                                              int aid, int eid) const
{
    QMap<QString, double> factors;

    // storage_cost: procedural raw bitrate density (1080p H.264-equivalent
    // Mbps), higher = more deletable; 0 when bitrate is unknown.
    factors["storage_cost"] = qMax(0.0, storageDensity);

    // watch_recency: exponential decay with a 30-day time constant, higher =
    // watched more recently; 0.5 when no timestamp is known.
    factors["watch_recency"] = computeWatchRecency(aid, eid);

    // view_percentage: procedural fixed-coefficient factor (not learned).
    // Watched episodes across all chain sessions / total chain episodes;
    // 0.5 for no-session anime (Q5/Q11).
    factors["view_percentage"] = computeViewPercentage(aid);

    return factors;
}

QMap<QString, double> HybridDeletionClassifier::normalizeFactors(int lid) const
{
    if (!m_bulkCacheValid) {
        refreshCaches();
    }

    QSqlDatabase db = QSqlDatabase::database();
    QSqlQuery q(db);
    q.prepare("SELECT m.aid, m.eid, f.size, f.bitrate_video, f.resolution, "
              "f.codec_video, f.length FROM mylist m "
              "LEFT JOIN file f ON f.fid = m.fid "
              "WHERE m.lid = :lid");
    q.bindValue(":lid", lid);
    if (q.exec() && q.next()) {
        const int aid = q.value(0).toInt();
        const int eid = q.value(1).toInt();
        const qint64 fileSize = q.value(2).toLongLong();
        const int bitrateKbps = q.value(3).toInt();
        const QString resolution = q.value(4).toString();
        const QString codec = q.value(5).toString();
        const qint64 lengthSeconds = q.value(6).toLongLong();
        return buildFactors(
            computeStorageDensity(fileSize, bitrateKbps, resolution, codec, lengthSeconds),
            aid, eid);
    }
    return buildFactors(0.0, 0, 0);
}

bool HybridDeletionClassifier::isHigherPreferredGroup(int higherGid, int lowerGid) const
{
    if (higherGid <= 0 || lowerGid <= 0 || higherGid == lowerGid) {
        return false;
    }
    QHash<int, QList<int>> adjacency;
    for (const auto &edge : m_groupPreferenceEdges) {
        adjacency[edge.first].append(edge.second);
    }
    QSet<int> visited;
    visited.insert(higherGid);
    QList<int> queue;
    queue.append(higherGid);
    while (!queue.isEmpty()) {
        const int node = queue.takeFirst();
        for (int next : adjacency.value(node)) {
            if (next == lowerGid) return true;
            if (!visited.contains(next)) {
                visited.insert(next);
                queue.append(next);
            }
        }
    }
    return false;
}

bool HybridDeletionClassifier::isPreferredOverAlternative(int ownGid, int altGid) const
{
    return ownGid > 0 && altGid > 0 && ownGid != altGid
        && isHigherPreferredGroup(ownGid, altGid);
}

DeletionCandidate HybridDeletionClassifier::classifyGroupPreferenceDuplicate(
        int lid, int eid, int gid, const QString &groupName) const
{
    DeletionCandidate c;
    c.lid = lid;
    if (gid <= 0) return c;

    const auto alternatives = m_episodeAlternatives.value(eid);
    for (const EpisodeAlternative &alt : alternatives) {
        if (alt.lid == lid) continue;
        if (!isHigherPreferredGroup(alt.gid, gid)) continue;
        const QString ownName = !groupName.trimmed().isEmpty()
            ? groupName.trimmed() : QStringLiteral("Group %1").arg(gid);
        const QString altName = !alt.groupName.trimmed().isEmpty()
            ? alt.groupName.trimmed() : QStringLiteral("Group %1").arg(alt.gid);
        c.tier = DeletionTier::LOW_QUALITY_DUPLICATE;
        c.replacementLid  = alt.lid;
        c.replacementPath = alt.path;
        c.reason = QString("Lower group preference duplicate (%1 preferred over %2)")
            .arg(altName, ownName);
        c.learnedScore = 0.0;
        return c;
    }
    return c;
}

// ---------------------------------------------------------------------------
// Tier 1: superseded revision
// ---------------------------------------------------------------------------

DeletionCandidate HybridDeletionClassifier::classifyTier0(int lid, int eid, int state, int gid) const
{
    DeletionCandidate c;
    c.lid = lid;

    const int version = fileVersionFromState(state);
    const auto alternatives = m_episodeAlternatives.value(eid);
    for (const EpisodeAlternative &alt : alternatives) {
        if (alt.lid == lid) {
            continue;
        }
        // A file from a group the user prefers is not superseded by a
        // lower-preferred group's revision.
        if (isPreferredOverAlternative(gid, alt.gid)) {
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
                                                          const QString &quality, int gid) const
{
    DeletionCandidate c;
    c.lid = lid;

    if (viewed > 0) return c;  // Watched files don't qualify for T1

    const int ownQualityScore = qualityScore(quality);
    if (ownQualityScore < 0) {
        return c;  // Missing quality metadata is not proof of low quality
    }

    const auto ownIt = m_episodeAlternatives.constFind(eid);
    const EpisodeAlternative *ownAlt = nullptr;
    if (ownIt != m_episodeAlternatives.constEnd()) {
        for (const EpisodeAlternative &candidate : ownIt.value()) {
            if (candidate.lid == lid) {
                ownAlt = &candidate;
                break;
            }
        }
    }
    auto hasComparableVideoMetadata = [this](const EpisodeAlternative &alt) {
        if (alt.resolution.trimmed().isEmpty()) return false;
        if (m_sessionManager.getResolutionMegapixels(alt.resolution) <= 0.0) return false;
        const QString codec = alt.videoCodec.trimmed().toLower();
        if (codec.isEmpty() || codec == QLatin1String("unknown")) return false;
        if (alt.videoBitrate <= 0 && !(alt.fileSize > 0 && alt.length > 0)) return false;
        return true;
    };
    auto videoLabel = [](const EpisodeAlternative &alt) {
        const QString resolution = alt.resolution.trimmed().isEmpty()
            ? QStringLiteral("unknown resolution") : alt.resolution.trimmed();
        const QString codec = alt.videoCodec.trimmed().isEmpty()
            ? QStringLiteral("unknown codec") : alt.videoCodec.trimmed();
        if (alt.videoBitrate > 0) {
            return QString("%1 %2 %3 kbps").arg(resolution, codec).arg(alt.videoBitrate);
        }
        return QString("%1 %2").arg(resolution, codec);
    };
    auto sourceLabel = [](const EpisodeAlternative &alt) {
        return alt.source.trimmed().isEmpty()
            ? QStringLiteral("unknown") : alt.source.trimmed();
    };
    auto codecLabel = [](const EpisodeAlternative &alt) {
        return alt.videoCodec.trimmed().isEmpty()
            ? QStringLiteral("unknown codec") : alt.videoCodec.trimmed();
    };
    auto assignDuplicate = [&c](const EpisodeAlternative &alt, const QString &reason) {
        c.tier = DeletionTier::LOW_QUALITY_DUPLICATE;
        c.replacementLid  = alt.lid;
        c.replacementPath = alt.path;
        c.reason = reason;
        c.learnedScore = 0.0;
    };

    // Check for higher-quality local file for the same episode
    const auto alternatives = m_episodeAlternatives.value(eid);
    for (const EpisodeAlternative &alt : alternatives) {
        if (alt.lid == lid) {
            continue;
        }
        if (isPreferredOverAlternative(gid, alt.gid)) {
            continue;
        }
        const int altQualityScore = qualityScore(alt.quality);
        if (altQualityScore < 0) {
            // Missing quality metadata on the alternative is not proof it is better.
            continue;
        }
        // Source category first, then codec generation, before bitrate or
        // AniDB quality/file-size details. Require comparable video metadata
        // so incomplete metadata is never treated as proof of lower quality.
        const bool comparableVideo = ownAlt
            && hasComparableVideoMetadata(*ownAlt)
            && hasComparableVideoMetadata(alt);
        if (comparableVideo) {
            const int ownSourceRank = sourceRank(ownAlt->source);
            const int altSourceRank = sourceRank(alt.source);
            if (ownSourceRank > 0 && altSourceRank > 0
                    && ownSourceRank != altSourceRank) {
                if (altSourceRank > ownSourceRank) {
                    assignDuplicate(alt, QString("Lower quality duplicate (source: %1 -> %2)")
                        .arg(sourceLabel(*ownAlt), sourceLabel(alt)));
                    return c;
                }
                continue;
            }
            const int ownCodecRank = codecQualityRank(ownAlt->videoCodec);
            const int altCodecRank = codecQualityRank(alt.videoCodec);
            if (altCodecRank > ownCodecRank) {
                assignDuplicate(alt, QString("Lower quality duplicate (codec: %1 -> %2)")
                    .arg(codecLabel(*ownAlt), codecLabel(alt)));
                return c;
            }
            if (altCodecRank < ownCodecRank) {
                continue;
            }
        }
        if (altQualityScore > ownQualityScore) {
            assignDuplicate(alt, QString("Lower quality duplicate (quality: %1 -> %2)")
                .arg(quality, alt.quality));
            return c;
        }
        // Same source, codec, and AniDB quality: compare the remaining
        // resolution/raw-bitrate composite.
        if (altQualityScore == ownQualityScore && comparableVideo
                && alt.compositeQuality > ownAlt->compositeQuality + 1e-9) {
            assignDuplicate(alt, QString("Lower quality duplicate (video: %1 -> %2)")
                .arg(videoLabel(*ownAlt), videoLabel(alt)));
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
                                                          const QString &subLang,
                                                          int gid) const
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
        if (isPreferredOverAlternative(gid, alt.gid)) {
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
        double storageDensity,
        int aid,
        int eid,
        const WatchDistanceInfo &watchInfo) const
{
    DeletionCandidate c;
    c.lid = lid;
    c.tier = DeletionTier::LEARNED_PREFERENCE;
    c.factorValues = buildFactors(storageDensity, aid, eid);
    const double learnedScore = m_learner.computeScore(c.factorValues);
    const double viewPenalty = VIEW_PERCENTAGE_FIXED_WEIGHT
                             * c.factorValues.value("view_percentage", NEUTRAL_FACTOR_VALUE);
    const double storagePenalty = STORAGE_COST_FIXED_WEIGHT
                                * c.factorValues.value("storage_cost", 0.0);
    c.learnedScore = learnedScore - watchInfo.penalty - viewPenalty - storagePenalty;
    if (watchInfo.known) {
        c.reason = QString("Score: %1 (watch distance: %2 eps, penalty -%3)")
            .arg(c.learnedScore, 0, 'f', 2)
            .arg(watchInfo.distance)
            .arg(watchInfo.penalty, 0, 'f', 2);
    } else {
        c.reason = QString("Score: %1").arg(c.learnedScore, 0, 'f', 2);
    }
    return c;
}
