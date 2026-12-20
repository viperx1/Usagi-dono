#include "deletionqueue.h"
#include "mainlooppping.h"
#include "hybriddeletionclassifier.h"
#include "deletionlockmanager.h"
#include "factorweightlearner.h"
#include "logger.h"
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QThread>
#include <QHash>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <queue>
#include <vector>

DeletionQueue::DeletionQueue(HybridDeletionClassifier &classifier,
                             DeletionLockManager &lockManager,
                             FactorWeightLearner &learner,
                             QObject *parent)
    : QObject(parent)
    , m_classifier(classifier)
    , m_lockManager(lockManager)
    , m_learner(learner)
{
    m_groupPreferences.ensureTablesExist();
    m_rebuildTimer.setSingleShot(true);
    m_rebuildTimer.setInterval(DEBOUNCE_MS);
    connect(&m_rebuildTimer, &QTimer::timeout, this, &DeletionQueue::rebuild);
}

// ---------------------------------------------------------------------------
// rebuild
// ---------------------------------------------------------------------------

void DeletionQueue::rebuild()
{
    m_rebuildTimer.stop();

    LOG(QString("DeletionQueue::rebuild() entered, thread=%1")
        .arg((quintptr)QThread::currentThreadId()));

    m_candidates.clear();
    const MainThreadPhaseGuard phaseGuard("DeletionQueue::rebuild");
    m_lockedFiles.clear();

    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid()) {
        LOG(QString("DeletionQueue::rebuild() ERROR: default database connection is INVALID"));
        return;
    }
    if (!db.isOpen()) {
        LOG(QString("DeletionQueue::rebuild() ERROR: default database connection is NOT OPEN"));
        return;
    }

    LOG(QString("DeletionQueue::rebuild() db connection='%1' driver='%2' path='%3'")
        .arg(db.connectionName(), db.driverName(), db.databaseName()));

    QSqlQuery q(db);
    // Fetch all local files with non-null paths (i.e. files that exist on disk)
    if (!q.exec("SELECT m.lid FROM mylist m "
           "JOIN local_files lf ON lf.id = m.local_file "
           "WHERE lf.path IS NOT NULL AND m.state != 3")) {
        LOG(QString("DeletionQueue::rebuild() ERROR: query failed: %1").arg(q.lastError().text()));
        return;
    }
    QList<int> lids;
    while (q.next()) {
        lids.append(q.value(0).toInt());
    }

    LOG(QString("DeletionQueue: found %1 local file(s) for classification").arg(lids.size()));

    // Load settings used by every classifier pass once instead of per file
    m_classifier.refreshCaches();
    m_groupPreferences.ensureTablesExist();

    m_protectedCount  = 0;
    m_totalClassified = lids.size();
    int classifiedCount = 0;
    int lastReportedLid = 0;
    for (int lid : lids) {
        lastReportedLid = lid;
        DeletionCandidate c = m_classifier.classify(lid);
        if (c.locked) {
            m_lockedFiles.append(c);
        } else if (c.tier != DeletionTier::PROTECTED) {
            m_candidates.append(c);
        } else {
            ++m_protectedCount;
        }
        ++classifiedCount;
        if (classifiedCount % 50 == 0) {
            LOG(QString("DeletionQueue: classified %1/%2 (last lid=%3, candidates=%4, locked=%5, protected=%6)")
                .arg(classifiedCount).arg(lids.size()).arg(lid)
                .arg(m_candidates.size()).arg(m_lockedFiles.size()).arg(m_protectedCount));
        }
    }
    if (classifiedCount % 50 != 0) {
        LOG(QString("DeletionQueue: classified %1/%2 (last lid=%3, candidates=%4, locked=%5, protected=%6)")
            .arg(classifiedCount).arg(lids.size()).arg(lastReportedLid)
            .arg(m_candidates.size()).arg(m_lockedFiles.size()).arg(m_protectedCount));
    }

    sortCandidatesForDeletion(m_candidates, m_groupPreferences);
    std::sort(m_lockedFiles.begin(), m_lockedFiles.end());

    LOG(QString("DeletionQueue: rebuilt — %1 candidates, %2 locked, %3 protected")
        .arg(m_candidates.size()).arg(m_lockedFiles.size()).arg(m_protectedCount));

    LOG(QString("DeletionQueue::rebuild() completed"));
    emit queueRebuilt();

    if (needsUserChoice()) {
        emit choiceNeeded();
    }
}

// ---------------------------------------------------------------------------
// scheduleRebuild  (debounced)
// ---------------------------------------------------------------------------

void DeletionQueue::scheduleRebuild()
{
    m_rebuildTimer.start();
}

// ---------------------------------------------------------------------------
// Accessors
// ---------------------------------------------------------------------------

const DeletionCandidate *DeletionQueue::next() const
{
    return m_candidates.isEmpty() ? nullptr : &m_candidates.first();
}

QList<DeletionCandidate> DeletionQueue::allCandidates() const
{
    QList<DeletionCandidate> combined;
    combined.reserve(m_candidates.size() + m_lockedFiles.size());
    combined.append(m_candidates);
    combined.append(m_lockedFiles);
    return combined;
}

bool DeletionQueue::needsUserChoice() const
{
    if (m_candidates.isEmpty()) return false;
    const auto &top = m_candidates.first();
    // Procedural tiers don't need user choice
    if (top.tier < DeletionTier::LEARNED_PREFERENCE) return false;
    // Not enough training — always ask
    if (!m_learner.isTrained()) return true;
    // Only one Tier-3 candidate — show single confirmation
    int tier3Count = 0;
    for (const auto &c : m_candidates) {
        if (c.tier == DeletionTier::LEARNED_PREFERENCE) ++tier3Count;
        if (tier3Count >= 2) break;
    }
    if (tier3Count < 2) return true;
    // Check confidence using the full score (learned + procedural contributions).
    return std::abs(m_candidates[0].learnedScore - m_candidates[1].learnedScore)
           < FactorWeightLearner::CONFIDENCE_THRESHOLD;
}

namespace {
int versionFromState(int state)
{
    if (state & 32) return 5;
    if (state & 16) return 4;
    if (state & 8) return 3;
    if (state & 4) return 2;
    return 1;
}

QString groupLabel(const DeletionCandidate &c)
{
    if (!c.groupName.trimmed().isEmpty()) return c.groupName.trimmed();
    if (c.gid > 0) return QStringLiteral("Group %1").arg(c.gid);
    return QStringLiteral("Unknown group");
}

bool sameObjectiveAttributes(const DeletionCandidate &a, const DeletionCandidate &b)
{
    return versionFromState(a.state) == versionFromState(b.state)
        && a.quality  == b.quality
        && a.audioLang == b.audioLang
        && a.subLang  == b.subLang;
}

QStringList differingFactors(const DeletionCandidate &a, const DeletionCandidate &b)
{
    QStringList diffs;
    for (const QString &f : FactorWeightLearner::factorNames()) {
        const double diff = a.factorValues.value(f, 0.0) - b.factorValues.value(f, 0.0);
        if (std::abs(diff) >= FactorWeightLearner::MIN_FACTOR_DIFFERENCE) {
            diffs.append(f);
        }
    }
    return diffs;
}

QString factorPromptReason(const QString &factor)
{
    if (factor == QLatin1String("watch_recency")) {
        return QStringLiteral("Only watch_recency differs (last watched). "
                              "This choice updates only the watch_recency weight.");
    }
    return QStringLiteral("Only %1 differs. This choice updates only that weight.").arg(factor);
}
}

DeletionChoicePrompt DeletionQueue::getChoice() const
{
    DeletionChoicePrompt prompt;
    if (m_candidates.isEmpty()) {
        return prompt;
    }

    const DeletionCandidate &top = m_candidates.first();
    prompt.a = top;
    if (top.tier != DeletionTier::LEARNED_PREFERENCE) {
        return prompt;
    }

    for (int i = 1; i < m_candidates.size(); ++i) {
        const DeletionCandidate &partner = m_candidates[i];
        if (partner.tier != DeletionTier::LEARNED_PREFERENCE) {
            continue;
        }
        if (!sameObjectiveAttributes(top, partner)) {
            continue;
        }

        const QStringList diffs = differingFactors(top, partner);
        if (diffs.isEmpty()) {
            const bool sameEpisodeGroupPair =
                top.eid == partner.eid
                && top.gid > 0 && partner.gid > 0
                && top.gid != partner.gid;
            if (sameEpisodeGroupPair) {
                LOG(QString("DeletionQueue: group_preference prompt eligible lid=%1 (gid=%2) vs lid=%3 (gid=%4) eid=%5")
                    .arg(top.lid).arg(top.gid).arg(partner.lid).arg(partner.gid).arg(top.eid));
                prompt.b = partner;
                prompt.target = QStringLiteral("group_preference");
                prompt.reason = QStringLiteral(
                    "Same episode, only group differs (A: %1, B: %2). "
                    "Deleting one records the kept group over the deleted group.")
                    .arg(groupLabel(top), groupLabel(partner));
                return prompt;
            }
            continue; // no isolated target
        }

        if (diffs.size() == 1) {
            prompt.b = partner;
            prompt.target = diffs.first();
            prompt.reason = factorPromptReason(prompt.target);
            return prompt;
        }
        // Multiple factors differ -> confounded; not allowed as a weighted choice.
    }

    // No isolated A/B partner: fall back to single confirmation (no learning).
    prompt.target.clear();
    prompt.reason = top.reason;
    return prompt;
}

QPair<DeletionCandidate, DeletionCandidate> DeletionQueue::getAvsBPair() const
{
    const DeletionChoicePrompt prompt = getChoice();
    return qMakePair(prompt.a, prompt.b);
}

// ---------------------------------------------------------------------------
// Lock actions
// ---------------------------------------------------------------------------

void DeletionQueue::lockAnime(int aid)
{
    m_lockManager.lockAnime(aid);
    scheduleRebuild();
}

void DeletionQueue::unlockAnime(int aid)
{
    m_lockManager.unlockAnime(aid);
    scheduleRebuild();
}

void DeletionQueue::lockEpisode(int eid)
{
    m_lockManager.lockEpisode(eid);
    scheduleRebuild();
}

void DeletionQueue::unlockEpisode(int eid)
{
    m_lockManager.unlockEpisode(eid);
    scheduleRebuild();
}

// ---------------------------------------------------------------------------
// A vs B choice
// ---------------------------------------------------------------------------

QMap<QString, double> DeletionQueue::factorsFor(int lid) const
{
    return m_classifier.normalizeFactors(lid);
}

void DeletionQueue::sortCandidatesForDeletion(QList<DeletionCandidate> &candidates,
                                              const GroupPreferenceManager &prefs)
{
    std::sort(candidates.begin(), candidates.end(),
              [](const DeletionCandidate &a, const DeletionCandidate &b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (a.learnedScore != b.learnedScore) return a.learnedScore < b.learnedScore;
        return a.lid < b.lid;
    });

    // Group preferences only change the intra-tier order of Tier 4 candidates.
    // Procedural tiers always run first and are not affected.
    int sliceStart = -1;
    int sliceEnd = candidates.size();
    for (int i = 0; i < candidates.size(); ++i) {
        if (candidates[i].tier == DeletionTier::LEARNED_PREFERENCE) {
            sliceStart = i;
            break;
        }
    }
    if (sliceStart < 0) return;
    for (int i = sliceStart; i < candidates.size(); ++i) {
        if (candidates[i].tier != DeletionTier::LEARNED_PREFERENCE) {
            sliceEnd = i;
            break;
        }
    }
    const int sliceSize = sliceEnd - sliceStart;
    if (sliceSize < 2) return;

    QHash<int, QList<int>> indicesByGid;
    for (int k = 0; k < sliceSize; ++k) {
        const int index = sliceStart + k;
        const int gid = candidates[index].gid;
        if (gid > 0) {
            indicesByGid[gid].append(index);
        }
    }
    if (indicesByGid.size() < 2) return;

    // Load direct preference edges once and compute reachability locally.
    QHash<int, QList<int>> lowerAdjacency;
    const QList<QPair<int, int>> edges = prefs.allPreferences();
    for (const auto &edge : edges) {
        if (edge.first > 0 && edge.second > 0 && edge.first != edge.second) {
            lowerAdjacency[edge.first].append(edge.second);
        }
    }
    auto isPreferredOver = [&lowerAdjacency](int higherGid, int lowerGid) {
        if (higherGid <= 0 || lowerGid <= 0 || higherGid == lowerGid) return false;
        QSet<int> visited;
        QList<int> queue;
        visited.insert(higherGid);
        queue.append(higherGid);
        while (!queue.isEmpty()) {
            const int node = queue.takeFirst();
            const QList<int> lowers = lowerAdjacency.value(node);
            for (int next : lowers) {
                if (next == lowerGid) return true;
                if (!visited.contains(next)) {
                    visited.insert(next);
                    queue.append(next);
                }
            }
        }
        return false;
    };

    // A file from a lower-ranked group must be deleted before any file from a
    // higher-ranked group. pending[gid] is the number of lower-ranked groups
    // (present in this tier) that must be fully emitted first.
    QHash<int, int> pending;
    QHash<int, QList<int>> unlocks;
    const QList<int> gids = indicesByGid.keys();
    for (int higherGid : gids) {
        for (int lowerGid : gids) {
            if (higherGid == lowerGid) continue;
            if (isPreferredOver(higherGid, lowerGid)) {
                pending[higherGid] += 1;
                unlocks[lowerGid].append(higherGid);
            }
        }
    }

    QHash<int, int> remaining;
    for (auto it = indicesByGid.constBegin(); it != indicesByGid.constEnd(); ++it) {
        remaining.insert(it.key(), it.value().size());
    }

    struct HeapEntry {
        int index;
    };
    auto lowerPriority = [&candidates](const HeapEntry &lhs, const HeapEntry &rhs) {
        const DeletionCandidate &a = candidates[lhs.index];
        const DeletionCandidate &b = candidates[rhs.index];
        if (a.learnedScore != b.learnedScore) return a.learnedScore > b.learnedScore;
        return a.lid > b.lid;
    };
    std::priority_queue<HeapEntry, std::vector<HeapEntry>, decltype(lowerPriority)>
        heap(lowerPriority);

    for (int k = 0; k < sliceSize; ++k) {
        const int index = sliceStart + k;
        if (candidates[index].gid <= 0) {
            heap.push({index});
        }
    }
    for (auto it = indicesByGid.constBegin(); it != indicesByGid.constEnd(); ++it) {
        if (pending.value(it.key(), 0) == 0) {
            for (int index : it.value()) {
                heap.push({index});
            }
        }
    }

    QList<int> orderedIndices;
    orderedIndices.reserve(sliceSize);
    std::vector<char> emitted(sliceSize, 0);
    while (!heap.empty()) {
        const HeapEntry entry = heap.top();
        heap.pop();
        orderedIndices.append(entry.index);
        emitted[entry.index - sliceStart] = 1;

        const int gid = candidates[entry.index].gid;
        if (gid <= 0 || !indicesByGid.contains(gid)) continue;
        const int left = remaining.value(gid, 0) - 1;
        remaining[gid] = left;
        if (left != 0) continue;
        for (int higherGid : unlocks.value(gid)) {
            const int stillPending = pending.value(higherGid, 0) - 1;
            pending[higherGid] = stillPending;
            if (stillPending == 0) {
                for (int index : indicesByGid.value(higherGid)) {
                    heap.push({index});
                }
            }
        }
    }

    // Defensive fallback for corrupt/cyclic preference data: append anything
    // left over in score order rather than dropping candidates.
    if (orderedIndices.size() < sliceSize) {
        QList<int> leftover;
        for (int k = 0; k < sliceSize; ++k) {
            if (!emitted[k]) leftover.append(sliceStart + k);
        }
        std::sort(leftover.begin(), leftover.end(), [&candidates](int lhs, int rhs) {
            const DeletionCandidate &a = candidates[lhs];
            const DeletionCandidate &b = candidates[rhs];
            if (a.learnedScore != b.learnedScore) return a.learnedScore < b.learnedScore;
            return a.lid < b.lid;
        });
        orderedIndices.append(leftover);
    }

    QList<DeletionCandidate> reordered;
    reordered.reserve(sliceSize);
    for (int index : orderedIndices) {
        reordered.append(candidates[index]);
    }
    for (int k = 0; k < sliceSize; ++k) {
        candidates[sliceStart + k] = reordered[k];
    }
}

bool DeletionQueue::recordGroupPreferenceForLids(int keptLid, int deletedLid)
{
    auto gidForLid = [this](int lid) {
        for (const DeletionCandidate &c : m_candidates) {
            if (c.lid == lid && c.gid > 0) return c.gid;
        }
        for (const DeletionCandidate &c : m_lockedFiles) {
            if (c.lid == lid && c.gid > 0) return c.gid;
        }
        QSqlDatabase db = QSqlDatabase::database();
        if (!db.isValid() || !db.isOpen()) return -1;
        QSqlQuery q(db);
        q.prepare("SELECT f.gid FROM mylist m "
                  "LEFT JOIN file f ON f.fid = m.fid WHERE m.lid = :lid");
        q.bindValue(":lid", lid);
        if (q.exec() && q.next()) return q.value(0).toInt();
        return -1;
    };

    const int keptGid = gidForLid(keptLid);
    const int deletedGid = gidForLid(deletedLid);
    if (keptGid > 0 && deletedGid > 0 && keptGid != deletedGid) {
        m_groupPreferences.recordPreference(keptGid, deletedGid);
        LOG(QString("DeletionQueue: group preference keptGid=%1 > deletedGid=%2")
            .arg(keptGid).arg(deletedGid));
        return true;
    }
    LOG(QString("DeletionQueue: invalid group preference keptGid=%1 deletedGid=%2")
        .arg(keptGid).arg(deletedGid));
    return false;
}

void DeletionQueue::recordChoice(int keptLid, int deletedLid, const QString &target)
{
    if (target == QLatin1String("group_preference")) {
        recordGroupPreferenceForLids(keptLid, deletedLid);
        scheduleRebuild();
        return;
    }

    if (target.isEmpty() || !FactorWeightLearner::factorNames().contains(target)) {
        LOG(QString("DeletionQueue: no weighted target for kept=%1 deleted=%2 target='%3'")
            .arg(keptLid).arg(deletedLid).arg(target));
        scheduleRebuild();
        return;
    }

    // Isolated single-factor weighted choice.
    QMap<QString, double> keptFactors   = m_classifier.normalizeFactors(keptLid);
    QMap<QString, double> deletedFactors = m_classifier.normalizeFactors(deletedLid);
    m_learner.recordChoice(keptLid, deletedLid, target, keptFactors, deletedFactors);
    scheduleRebuild();
}
