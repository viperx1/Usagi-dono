#ifndef HYBRIDDELETIONCLASSIFIER_H
#define HYBRIDDELETIONCLASSIFIER_H

#include <QObject>
#include <QHash>
#include <QSet>
#include <QList>
#include <QPair>
#include <QStringList>
#include "deletioncandidate.h"
#include "grouppreferencemanager.h"

class DeletionLockManager;
class FactorWeightLearner;
class WatchSessionManager;

/**
 * @brief Assigns a tier + score to a file using procedural rules
 *        (tiers 0-2) and learned weights (tier 3).
 *
 * Absolute protections (gap, and the highest-rated file of a locked
 * episode/anime) are checked first. Lower-rated duplicates of a locked
 * episode remain deletable.
 */
class HybridDeletionClassifier : public QObject
{
    Q_OBJECT

public:
    explicit HybridDeletionClassifier(const DeletionLockManager &lockManager,
                                      const FactorWeightLearner &learner,
                                      const WatchSessionManager &sessionManager,
                                      QObject *parent = nullptr);

    /**
     * @brief Classify a single file.
     * @param lid  MyList ID of the file.
     * @return     DeletionCandidate with tier and score filled in.
     */
    DeletionCandidate classify(int lid) const;

    /**
     * @brief Compute normalized learnable factors for a file.
     */
    QMap<QString, double> normalizeFactors(int lid) const;

    /**
     * @brief Refresh cached settings used during a bulk classification pass.
     */
    void refreshCaches() const;

private:
    struct EpisodeAlternative {
        int lid = 0;
        QString path;
        int state = 0;
        QString quality;
        QString source;
        QString audioLang;
        QString subLang;
        int gid = 0;
        QString groupName;
        qint64 fileSize = 0;
        int videoBitrate = 0;
        QString resolution;
        QString videoCodec;
        qint64 length = 0;
        int languageTier = 0;
        int subtitleRank = 0;
        int audioRank = 0;
        double compositeQuality = 0.0;
    };

    DeletionCandidate classifyTier0(int lid, int eid, int state, int gid) const;
    DeletionCandidate classifyTier1(int lid, int eid, int viewed, const QString &quality, int gid) const;
    DeletionCandidate classifyTier2(int lid, int eid, const QString &audioLang, const QString &subLang,
                                    int gid) const;
    DeletionCandidate classifyGroupPreferenceDuplicate(int lid, int eid, int gid,
                                                       const QString &groupName) const;
    bool isHigherPreferredGroup(int higherGid, int lowerGid) const;
    bool isPreferredOverAlternative(int ownGid, int altGid) const;
    int preferredLanguageRank(const QString &langValue, const QStringList &prefList) const;
    double computeCompositeQuality(const EpisodeAlternative &alt) const;
    bool isHigherRatedAlternative(const EpisodeAlternative &lhs,
                                  const EpisodeAlternative &rhs) const;
    bool isHighestRatedForEpisode(int lid, int eid) const;
    struct WatchDistanceInfo {
        bool known = false;
        int distance = 0;
        double penalty = 0.0;   ///< Fixed deduction from keepScore (higher = more deletable)
    };

    DeletionCandidate classifyTier3(int lid, double storageDensity,
                                    int aid, int eid,
                                    const WatchDistanceInfo &watchInfo) const;
    QMap<QString, double> buildFactors(double storageDensity, int aid, int eid) const;
    WatchDistanceInfo computeWatchDistanceInfo(int aid, const QString &epno) const;
    double computeStorageDensity(qint64 fileSize, int bitrateKbps,
                                 const QString &resolution, const QString &codec,
                                 qint64 lengthSeconds) const;
    double computeWatchRecency(int aid, int eid) const;
    double computeViewPercentage(int aid) const;

    static constexpr double WATCH_DISTANCE_PER_EPISODE = 0.05;
    static constexpr double VIEW_PERCENTAGE_FIXED_WEIGHT = 0.5;
    static constexpr double STORAGE_COST_FIXED_WEIGHT = 0.1;
    static constexpr double WATCH_RECENCY_TIME_CONSTANT_DAYS = 30.0;
    static constexpr double NEUTRAL_FACTOR_VALUE = 0.5;

    const DeletionLockManager &m_lockManager;
    const FactorWeightLearner &m_learner;
    const WatchSessionManager &m_sessionManager;

    mutable bool m_bulkCacheValid = false;
    mutable QHash<int, QList<EpisodeAlternative>> m_episodeAlternatives;
    mutable QHash<int, qint64> m_watchedAtByEid;        // eid -> watched_episodes.watched_at
    mutable QHash<int, qint64> m_viewDateByEid;         // eid -> max mylist.viewdate
    mutable QHash<int, qint64> m_lastWatchedByAid;      // aid -> latest timestamp (fallback)
    mutable QSet<int> m_episodeWatched;                 // eid -> watched at episode level

    mutable GroupPreferenceManager m_groupPreferences;
    mutable QList<QPair<int, int>> m_groupPreferenceEdges; // higher_gid -> lower_gid
    mutable double m_preferredBitrate = 3.5;
};

#endif // HYBRIDDELETIONCLASSIFIER_H
