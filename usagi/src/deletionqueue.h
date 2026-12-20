#ifndef DELETIONQUEUE_H
#define DELETIONQUEUE_H

#include <QObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QTimer>
#include "deletioncandidate.h"
#include "grouppreferencemanager.h"

/**
 * @brief Description of the pending A vs B choice.
 *
 * target is:
 *   - a factor name       -> isolated single-factor weighted choice
 *   - "group_preference"  -> explicit same-episode group preference
 *   - empty               -> single confirmation with no training
 */
struct DeletionChoicePrompt {
    DeletionCandidate a;
    DeletionCandidate b;
    QString target;
    QString reason;

    bool hasSecond() const { return a.lid > 0 && b.lid > 0; }
    bool isWeightedFactor() const;
    bool isGroupPreference() const;
};

class HybridDeletionClassifier;
class DeletionLockManager;
class FactorWeightLearner;

/**
 * @brief Maintains the ranked list of deletion candidates and locked files.
 *
 * rebuild() classifies ALL local files and populates two disjoint lists:
 *   m_candidates  – deletable files (T0-T3), sorted by tier + score
 *   m_lockedFiles – locked files shown for visibility
 *
 * scheduleRebuild() coalesces rapid requests into a single deferred rebuild.
 */
class DeletionQueue : public QObject
{
    Q_OBJECT

public:
    explicit DeletionQueue(HybridDeletionClassifier &classifier,
                           DeletionLockManager &lockManager,
                           FactorWeightLearner &learner,
                           QObject *parent = nullptr);

    /// Re-classify every local file immediately.
    void rebuild();

    /// Schedule a deferred rebuild, coalescing rapid successive calls.
    void scheduleRebuild();

    /// Top candidate (nullptr if empty).
    const DeletionCandidate *next() const;

    /// Combined list: candidates + locked files. Locked entries have locked=true.
    QList<DeletionCandidate> allCandidates() const;

    /// Only unlocked candidates.
    const QList<DeletionCandidate> &candidates() const { return m_candidates; }

    /// Only locked files.
    const QList<DeletionCandidate> &lockedFiles() const { return m_lockedFiles; }

    /// Number of files classified as protected (not shown in candidates or locked lists).
    int protectedCount() const { return m_protectedCount; }

    /// Total number of local files classified in the last rebuild.
    int totalClassified() const { return m_totalClassified; }

    /// True if the top candidate requires user input (A vs B or confirmation).
    bool needsUserChoice() const;

    /// The current choice prompt (isolated A/B pair or single confirmation).
    DeletionChoicePrompt getChoice() const;

    /// Compatibility helper: returns the prompt's A/B candidates.
    QPair<DeletionCandidate, DeletionCandidate> getAvsBPair() const;

    // ── Lock actions (delegates + schedules rebuild) ──
    void lockAnime(int aid);
    void unlockAnime(int aid);
    void lockEpisode(int eid);
    void unlockEpisode(int eid);

    /// Normalized factor values for a lid (used for logging/learning).
    QMap<QString, double> factorsFor(int lid) const;

    /// Sort candidates for deletion order: tier, then learned score, while
    /// honoring explicit transitive group preferences within Tier 4. Files
    /// from a lower-ranked group are placed before files from a preferred
    /// group; unrelated groups still interleave by keep-score.
    static void sortCandidatesForDeletion(QList<DeletionCandidate> &candidates,
                                          const GroupPreferenceManager &prefs);

    /// Process an A vs B user choice for the given target.
    void recordChoice(int keptLid, int deletedLid, const QString &target);

    /// Record a group preference when both lids resolve to different valid groups.
    bool recordGroupPreferenceForLids(int keptLid, int deletedLid);

    /// Explicit pairwise group preferences (inspectable/manageable by the UI).
    GroupPreferenceManager &groupPreferences() { return m_groupPreferences; }
    const GroupPreferenceManager &groupPreferences() const { return m_groupPreferences; }

    /// Debounce interval in milliseconds for scheduleRebuild().
    static constexpr int DEBOUNCE_MS = 500;

signals:
    void queueRebuilt();
    void choiceNeeded();

private:
    QList<DeletionCandidate> m_candidates;
    QList<DeletionCandidate> m_lockedFiles;
    int m_protectedCount  = 0;
    int m_totalClassified = 0;
    HybridDeletionClassifier &m_classifier;
    DeletionLockManager &m_lockManager;
    FactorWeightLearner &m_learner;
    GroupPreferenceManager m_groupPreferences;
    QTimer m_rebuildTimer;
};

inline bool DeletionChoicePrompt::isWeightedFactor() const
{
    return !target.isEmpty() && target != QLatin1String("group_preference");
}

inline bool DeletionChoicePrompt::isGroupPreference() const
{
    return target == QLatin1String("group_preference");
}

#endif // DELETIONQUEUE_H
