#include "deletionqueue.h"
#include "hybriddeletionclassifier.h"
#include "deletionlockmanager.h"
#include "factorweightlearner.h"
#include "logger.h"
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QThread>
#include <algorithm>
#include <cmath>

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

    LOG(QString("DeletionQueue::rebuild() db connection='%1' driver='%2'")
        .arg(db.connectionName(), db.driverName()));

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

    std::sort(m_candidates.begin(), m_candidates.end(),
              [this](const DeletionCandidate &a, const DeletionCandidate &b) {
        if (a.tier != b.tier) return a.tier < b.tier;
        if (std::abs(a.learnedScore - b.learnedScore) > 1e-9) {
            return a.learnedScore < b.learnedScore;
        }
        // Same-episode explicit group preference breaks exact score ties:
        // the lower-ranked group's file is deleted first.
        if (a.eid == b.eid && a.gid > 0 && b.gid > 0 && a.gid != b.gid) {
            if (m_groupPreferences.isHigher(a.gid, b.gid)) return false;
            if (m_groupPreferences.isHigher(b.gid, a.gid)) return true;
        }
        return a.lid < b.lid;
    });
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
    if (factor == QLatin1String("storage_cost")) {
        return QStringLiteral("Only storage_cost differs (file size). "
                              "This choice updates only the storage_cost weight.");
    }
    if (factor == QLatin1String("watch_recency")) {
        return QStringLiteral("Only watch_recency differs (last watched). "
                              "This choice updates only the watch_recency weight.");
    }
    if (factor == QLatin1String("view_percentage")) {
        return QStringLiteral("Only view_percentage differs (watch progress). "
                              "This choice updates only the view_percentage weight.");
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

void DeletionQueue::recordChoice(int keptLid, int deletedLid, const QString &target)
{
    if (target == QLatin1String("group_preference")) {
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
        } else {
            LOG(QString("DeletionQueue: invalid group preference keptGid=%1 deletedGid=%2")
                .arg(keptGid).arg(deletedGid));
        }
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
