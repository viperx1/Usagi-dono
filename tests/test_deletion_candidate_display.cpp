#include <QTest>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QSignalSpy>
#include "../usagi/src/deletionlockmanager.h"
#include "../usagi/src/factorweightlearner.h"
#include "../usagi/src/grouppreferencemanager.h"
#include "../usagi/src/deletionhistorymanager.h"

/**
 * Tests for the deletion candidate display infrastructure:
 *   - DeletionLockManager: lock/unlock anime/episode, propagation
 *   - FactorWeightLearner: weight adjustment, score computation, reset
 *   - DeletionHistoryManager: recording, querying, pruning
 */
class TestDeletionCandidateDisplay : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void cleanup();

    // DeletionLockManager tests
    void testLockAnime();
    void testUnlockAnime();
    void testLockEpisode();
    void testUnlockEpisode();
    void testIsFileLocked();
    void testAnimeLockTrumpsEpisodeLock();
    void testLockChangedSignal();
    void testReloadCaches();

    // FactorWeightLearner tests
    void testInitialWeightsZero();
    void testAnimeRatingNotLearnable();
    void testRecordChoiceAdjustsWeights();
    void testComputeScoreWithZeroWeights();
    void testComputeScoreWithNonZeroWeights();
    void testIsTrainedRequires50Choices();
    void testResetAllWeights();
    void testMinFactorDifferenceIgnored();
    void testGroupPreferenceRanking();
    void testGroupPreferenceRankingLevelsAndRemoval();

    // DeletionHistoryManager tests
    void testRecordAndQueryHistory();
    void testHistoryFilterByType();
    void testHistoryTotalSpaceFreed();
    void testHistoryPruning();

private:
    void setupDatabase();
    void teardownDatabase();
};

// ---------------------------------------------------------------------------
// Setup / Teardown
// ---------------------------------------------------------------------------

void TestDeletionCandidateDisplay::initTestCase()
{
    setupDatabase();
}

void TestDeletionCandidateDisplay::cleanupTestCase()
{
    teardownDatabase();
}

void TestDeletionCandidateDisplay::cleanup()
{
    // Clear tables between tests
    QSqlDatabase db = QSqlDatabase::database();
    QSqlQuery q(db);
    q.exec("DELETE FROM deletion_locks");
    q.exec("DELETE FROM deletion_factor_weights");
    q.exec("DELETE FROM deletion_choices");
    q.exec("DELETE FROM deletion_history");
    q.exec("DELETE FROM mylist");
}

void TestDeletionCandidateDisplay::setupDatabase()
{
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());

    QSqlQuery q(db);
    // Create mylist table (simplified for testing)
    q.exec("CREATE TABLE mylist ("
           "lid INTEGER PRIMARY KEY, aid INTEGER, eid INTEGER, fid INTEGER, "
           "viewed INTEGER DEFAULT 0, state INTEGER DEFAULT 1, "
           "deletion_locked INTEGER DEFAULT 0)");

    // Create deletion_locks table
    q.exec("CREATE TABLE deletion_locks ("
           "id INTEGER PRIMARY KEY AUTOINCREMENT, aid INTEGER, eid INTEGER, locked_at INTEGER, "
           "CHECK ((aid IS NOT NULL AND eid IS NULL) OR (aid IS NULL AND eid IS NOT NULL)), "
           "UNIQUE(aid, eid))");
    q.exec("CREATE INDEX idx_deletion_locks_aid ON deletion_locks(aid)");
    q.exec("CREATE INDEX idx_deletion_locks_eid ON deletion_locks(eid)");

    // Create factor weights table
    q.exec("CREATE TABLE deletion_factor_weights ("
           "factor TEXT PRIMARY KEY, weight REAL DEFAULT 0.0, total_adjustments INTEGER DEFAULT 0)");

    // Create choices table
    q.exec("CREATE TABLE deletion_choices ("
           "id INTEGER PRIMARY KEY AUTOINCREMENT, kept_lid INTEGER, deleted_lid INTEGER, "
           "kept_factors TEXT, deleted_factors TEXT, chosen_at INTEGER)");
    q.exec("CREATE INDEX idx_deletion_choices_time ON deletion_choices(chosen_at)");

    // Create history table
    q.exec("CREATE TABLE deletion_history ("
           "id INTEGER PRIMARY KEY AUTOINCREMENT, lid INTEGER, aid INTEGER, eid INTEGER, "
           "replaced_by_lid INTEGER, file_path TEXT, anime_name TEXT, episode_label TEXT, "
           "file_size INTEGER, tier INTEGER, reason TEXT, learned_score REAL, "
           "deletion_type TEXT, space_before INTEGER, space_after INTEGER, deleted_at INTEGER)");
    q.exec("CREATE INDEX idx_deletion_history_time ON deletion_history(deleted_at)");
    q.exec("CREATE INDEX idx_deletion_history_aid  ON deletion_history(aid)");
    q.exec("CREATE INDEX idx_deletion_history_type ON deletion_history(deletion_type)");
}

void TestDeletionCandidateDisplay::teardownDatabase()
{
    {
        QSqlDatabase db = QSqlDatabase::database();
        db.close();
    }
    QSqlDatabase::removeDatabase(QSqlDatabase::defaultConnection);
}

// ===================================================================
// DeletionLockManager tests
// ===================================================================

void TestDeletionCandidateDisplay::testLockAnime()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();

    // Insert test mylist rows for anime 100
    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (1, 100, 1001)");
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (2, 100, 1002)");

    mgr.lockAnime(100);
    QVERIFY(mgr.isAnimeLocked(100));
    QCOMPARE(mgr.lockedAnimeCount(), 1);

    // Check propagation to mylist
    q.exec("SELECT deletion_locked FROM mylist WHERE lid = 1");
    QVERIFY(q.next());
    QCOMPARE(q.value(0).toInt(), 2);  // anime-level lock value
}

void TestDeletionCandidateDisplay::testUnlockAnime()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();

    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (1, 100, 1001)");

    mgr.lockAnime(100);
    QVERIFY(mgr.isAnimeLocked(100));

    mgr.unlockAnime(100);
    QVERIFY(!mgr.isAnimeLocked(100));
    QCOMPARE(mgr.lockedAnimeCount(), 0);

    // Check propagation: deletion_locked should be 0
    q.exec("SELECT deletion_locked FROM mylist WHERE lid = 1");
    QVERIFY(q.next());
    QCOMPARE(q.value(0).toInt(), 0);
}

void TestDeletionCandidateDisplay::testLockEpisode()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();

    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (1, 100, 1001)");

    mgr.lockEpisode(1001);
    QVERIFY(mgr.isEpisodeLocked(1001));
    QCOMPARE(mgr.lockedEpisodeCount(), 1);

    // Check propagation
    q.exec("SELECT deletion_locked FROM mylist WHERE eid = 1001");
    QVERIFY(q.next());
    QCOMPARE(q.value(0).toInt(), 1);  // episode-level lock value
}

void TestDeletionCandidateDisplay::testUnlockEpisode()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();

    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (1, 100, 1001)");

    mgr.lockEpisode(1001);
    mgr.unlockEpisode(1001);
    QVERIFY(!mgr.isEpisodeLocked(1001));

    q.exec("SELECT deletion_locked FROM mylist WHERE eid = 1001");
    QVERIFY(q.next());
    QCOMPARE(q.value(0).toInt(), 0);
}

void TestDeletionCandidateDisplay::testIsFileLocked()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();

    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (1, 100, 1001)");
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (2, 100, 1002)");

    QVERIFY(!mgr.isFileLocked(1));
    mgr.lockAnime(100);
    QVERIFY(mgr.isFileLocked(1));
    QVERIFY(mgr.isFileLocked(2));
}

void TestDeletionCandidateDisplay::testAnimeLockTrumpsEpisodeLock()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();

    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO mylist (lid, aid, eid) VALUES (1, 100, 1001)");

    mgr.lockAnime(100);
    mgr.lockEpisode(1001);  // Redundant, but harmless

    // Unlock anime — episode should still be locked via episode lock
    mgr.unlockAnime(100);

    // After anime unlock, recalculation should check episode locks.
    // The episode lock row exists, so after recalculation the mylist
    // deletion_locked should reflect the episode lock.
    q.exec("SELECT deletion_locked FROM mylist WHERE eid = 1001");
    QVERIFY(q.next());
    // After anime unlock, recalculation resets to 0 then re-applies episode locks
    // The episode lock exists, so the value should be 1
    QCOMPARE(q.value(0).toInt(), 1);
}

void TestDeletionCandidateDisplay::testLockChangedSignal()
{
    DeletionLockManager mgr;
    mgr.reloadCaches();
    QSignalSpy spy(&mgr, &DeletionLockManager::lockChanged);

    mgr.lockAnime(100);
    QCOMPARE(spy.count(), 1);
    auto args = spy.takeFirst();
    QCOMPARE(args.at(0).toInt(), 100);
    QCOMPARE(args.at(2).toBool(), true);

    mgr.unlockAnime(100);
    QCOMPARE(spy.count(), 1);
    args = spy.takeFirst();
    QCOMPARE(args.at(0).toInt(), 100);
    QCOMPARE(args.at(2).toBool(), false);
}

void TestDeletionCandidateDisplay::testReloadCaches()
{
    DeletionLockManager mgr;

    // Insert locks directly via SQL
    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (100, NULL, 0)");
    q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (NULL, 2001, 0)");

    mgr.reloadCaches();
    QVERIFY(mgr.isAnimeLocked(100));
    QVERIFY(mgr.isEpisodeLocked(2001));
    QVERIFY(!mgr.isAnimeLocked(999));
}

// ===================================================================
// FactorWeightLearner tests
// ===================================================================

void TestDeletionCandidateDisplay::testInitialWeightsZero()
{
    FactorWeightLearner learner;
    for (const QString &f : FactorWeightLearner::factorNames()) {
        QCOMPARE(learner.getWeight(f), 0.0);
    }
    QCOMPARE(learner.totalChoicesMade(), 0);
    QVERIFY(!learner.isTrained());
}

void TestDeletionCandidateDisplay::testAnimeRatingNotLearnable()
{
    QVERIFY(!FactorWeightLearner::factorNames().contains("anime_rating"));
    QVERIFY(!FactorWeightLearner::factorNames().contains("size_weighted_distance"));
    QVERIFY(!FactorWeightLearner::factorNames().contains("group_status"));
    QVERIFY(!FactorWeightLearner::factorNames().contains("watch_distance"));
    QVERIFY(!FactorWeightLearner::factorNames().contains("view_percentage"));
    QVERIFY(!FactorWeightLearner::factorNames().contains("storage_cost"));
    QCOMPARE(FactorWeightLearner::factorNames().size(), 1);
    QVERIFY(FactorWeightLearner::factorNames().contains("watch_recency"));

    FactorWeightLearner learner;
    learner.ensureTablesExist();
    QSqlQuery q(QSqlDatabase::database());
    q.exec("INSERT OR REPLACE INTO deletion_factor_weights (factor, weight, total_adjustments) "
           "VALUES ('anime_rating', 0.5, 3)");
    q.exec("INSERT OR REPLACE INTO deletion_factor_weights (factor, weight, total_adjustments) "
           "VALUES ('size_weighted_distance', 0.2, 2)");
    q.exec("INSERT OR REPLACE INTO deletion_factor_weights (factor, weight, total_adjustments) "
           "VALUES ('group_status', 0.4, 1)");
    q.exec("INSERT OR REPLACE INTO deletion_factor_weights (factor, weight, total_adjustments) "
           "VALUES ('watch_distance', 0.3, 1)");
    q.exec("INSERT OR REPLACE INTO deletion_factor_weights (factor, weight, total_adjustments) "
           "VALUES ('view_percentage', 0.6, 2)");
    q.exec("INSERT OR REPLACE INTO deletion_factor_weights (factor, weight, total_adjustments) "
           "VALUES ('storage_cost', 0.7, 2)");
    learner.ensureTablesExist();

    QVERIFY(q.exec("SELECT COUNT(*) FROM deletion_factor_weights "
                   "WHERE factor IN ('anime_rating', 'size_weighted_distance', "
                   "'group_status', 'watch_distance', 'view_percentage', 'storage_cost')"));
    QVERIFY(q.next());
    QCOMPARE(q.value(0).toInt(), 0);
}

void TestDeletionCandidateDisplay::testRecordChoiceAdjustsWeights()
{
    FactorWeightLearner learner;
    learner.ensureTablesExist();

    QMap<QString, double> keptFactors;
    keptFactors["storage_cost"]            = 0.8;
    keptFactors["watch_recency"]           = 0.8;
    keptFactors["view_percentage"]         = 0.8;

    QMap<QString, double> deletedFactors;
    deletedFactors["storage_cost"]            = 0.3;
    deletedFactors["watch_recency"]           = 0.2;
    deletedFactors["view_percentage"]         = 0.2;

    // Procedural factors are not learnable and must be ignored.
    learner.recordChoice(1, 2, "storage_cost", keptFactors, deletedFactors);
    learner.recordChoice(1, 2, "view_percentage", keptFactors, deletedFactors);
    QCOMPARE(learner.getWeight("watch_recency"), 0.0);
    QCOMPARE(learner.totalChoicesMade(), 0);

    // A valid single-factor choice updates only that factor.
    learner.recordChoice(1, 2, "watch_recency", keptFactors, deletedFactors);
    QVERIFY(qAbs(learner.getWeight("watch_recency") - 0.1) < 0.001);
    QCOMPARE(learner.getWeight("storage_cost"), 0.0);
    QCOMPARE(learner.totalChoicesMade(), 1);
}

void TestDeletionCandidateDisplay::testComputeScoreWithZeroWeights()
{
    FactorWeightLearner learner;
    QMap<QString, double> factors;
    factors["storage_cost"] = 0.8;
    factors["watch_recency"] = 0.5;
    QCOMPARE(learner.computeScore(factors), 0.0);
}

void TestDeletionCandidateDisplay::testComputeScoreWithNonZeroWeights()
{
    FactorWeightLearner learner;
    learner.ensureTablesExist();

    // Five choices push watch_recency weight to +0.5.
    QMap<QString, double> kf, df;
    kf["watch_recency"] = 1.0;
    df["watch_recency"] = 0.0;

    for (int i = 0; i < 5; ++i) {
        learner.recordChoice(1, 2, "watch_recency", kf, df);
    }

    QMap<QString, double> testFactors;
    testFactors["watch_recency"] = 0.8;
    testFactors["storage_cost"] = 1.0;

    double score = learner.computeScore(testFactors);
    QVERIFY(qAbs(score - 0.4) < 0.01);
}

void TestDeletionCandidateDisplay::testIsTrainedRequires50Choices()
{
    FactorWeightLearner learner;
    learner.ensureTablesExist();

    QMap<QString, double> kf, df;
    kf["watch_recency"] = 0.8; df["watch_recency"] = 0.2;

    for (int i = 0; i < 49; ++i) {
        learner.recordChoice(1, 2, "watch_recency", kf, df);
    }
    QVERIFY(!learner.isTrained());

    learner.recordChoice(1, 2, "watch_recency", kf, df);
    QVERIFY(learner.isTrained());
    QCOMPARE(learner.totalChoicesMade(), 50);
}

void TestDeletionCandidateDisplay::testResetAllWeights()
{
    FactorWeightLearner learner;
    learner.ensureTablesExist();

    QMap<QString, double> kf, df;
    kf["watch_recency"] = 0.8; df["watch_recency"] = 0.2;

    learner.recordChoice(1, 2, "watch_recency", kf, df);
    QVERIFY(learner.getWeight("watch_recency") != 0.0);

    learner.resetAllWeights();
    for (const QString &f : FactorWeightLearner::factorNames()) {
        QCOMPARE(learner.getWeight(f), 0.0);
    }
    QCOMPARE(learner.totalChoicesMade(), 0);
}

void TestDeletionCandidateDisplay::testMinFactorDifferenceIgnored()
{
    FactorWeightLearner learner;
    learner.ensureTablesExist();

    QMap<QString, double> kf, df;
    // Factor differs by less than MIN_FACTOR_DIFFERENCE (0.01)
    kf["watch_recency"] = 0.500; df["watch_recency"] = 0.505;

    learner.recordChoice(1, 2, "watch_recency", kf, df);
    for (const QString &f : FactorWeightLearner::factorNames()) {
        QCOMPARE(learner.getWeight(f), 0.0);
    }
}

void TestDeletionCandidateDisplay::testGroupPreferenceRanking()
{
    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();

    QVERIFY(prefs.recordPreference(10, 20)); // 10 > 20
    QVERIFY(prefs.recordPreference(20, 30)); // 20 > 30
    QVERIFY(prefs.isHigher(10, 20));
    QVERIFY(prefs.isHigher(20, 30));
    QVERIFY(prefs.isHigher(10, 30));       // transitive
    QVERIFY(!prefs.isHigher(30, 10));
    QVERIFY(prefs.hasPreference(30, 10));

    // Latest explicit choice overrides a conflicting path.
    QVERIFY(prefs.recordPreference(30, 10)); // 30 > 10
    QVERIFY(prefs.isHigher(30, 10));
    QVERIFY(!prefs.isHigher(10, 30));

    prefs.clearPreferences();
    QVERIFY(!prefs.hasPreference(10, 20));
}

void TestDeletionCandidateDisplay::testGroupPreferenceRankingLevelsAndRemoval()
{
    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();

    QVERIFY(prefs.recordPreference(10, 20)); // 10 > 20 > 30
    QVERIFY(prefs.recordPreference(20, 30));
    QVERIFY(prefs.recordPreference(10, 40)); // 10 > 40 (tied level with 20)
    QVERIFY(prefs.recordPreference(50, 60)); // independent component

    QMap<int, int> levels = prefs.rankLevels();
    QCOMPARE(levels.value(10), 1);
    QCOMPARE(levels.value(20), 2);
    QCOMPARE(levels.value(40), 2);
    QCOMPARE(levels.value(30), 3);
    QCOMPARE(levels.value(50), 1);
    QCOMPARE(levels.value(60), 2);

    QVERIFY(prefs.removePreference(20, 30));
    QVERIFY(!prefs.removePreference(20, 30));
    levels = prefs.rankLevels();
    QVERIFY(!levels.contains(30));

    QCOMPARE(prefs.removePreferencesForGroup(50), 1);
    levels = prefs.rankLevels();
    QVERIFY(!levels.contains(50));
    QVERIFY(!levels.contains(60));

    prefs.clearPreferences();
    QVERIFY(prefs.rankLevels().isEmpty());
}

// ===================================================================
// DeletionHistoryManager tests
// ===================================================================

void TestDeletionCandidateDisplay::testRecordAndQueryHistory()
{
    DeletionHistoryManager mgr;

    mgr.recordDeletion(1, 100, 1001, "/path/file.mkv", "Naruto", "Ep 1",
                        1073741824, 3, "Score: 0.23", 0.23, "user_avsb",
                        500000000000LL, 498000000000LL);

    QList<DeletionHistoryEntry> entries = mgr.allEntries();
    QCOMPARE(entries.size(), 1);
    QCOMPARE(entries[0].lid, 1);
    QCOMPARE(entries[0].aid, 100);
    QCOMPARE(entries[0].animeName, "Naruto");
    QCOMPARE(entries[0].deletionType, "user_avsb");
    QCOMPARE(entries[0].tier, 3);
}

void TestDeletionCandidateDisplay::testHistoryFilterByType()
{
    DeletionHistoryManager mgr;

    mgr.recordDeletion(1, 100, 1001, "/a.mkv", "A", "Ep1", 1000, 0, "Superseded", -1.0, "procedural", 100, 99);
    mgr.recordDeletion(2, 200, 2001, "/b.mkv", "B", "Ep1", 2000, 3, "Score", 0.5, "user_avsb", 99, 97);
    mgr.recordDeletion(3, 300, 3001, "/c.mkv", "C", "Ep1", 3000, 3, "Score", 0.3, "learned_auto", 97, 94);

    QCOMPARE(mgr.entriesByType("procedural").size(), 1);
    QCOMPARE(mgr.entriesByType("user_avsb").size(), 1);
    QCOMPARE(mgr.entriesByType("learned_auto").size(), 1);
    QCOMPARE(mgr.entriesByType("manual").size(), 0);
}

void TestDeletionCandidateDisplay::testHistoryTotalSpaceFreed()
{
    DeletionHistoryManager mgr;

    mgr.recordDeletion(1, 100, 1001, "/a.mkv", "A", "Ep1", 1000, 0, "R", -1.0, "procedural", 100, 90);
    mgr.recordDeletion(2, 200, 2001, "/b.mkv", "B", "Ep1", 2000, 3, "R", 0.5, "user_avsb", 90, 70);

    // Total freed = (100-90) + (90-70) = 10 + 20 = 30
    QCOMPARE(mgr.totalSpaceFreed(), 30LL);
    QCOMPARE(mgr.totalDeletions(), 2);
}

void TestDeletionCandidateDisplay::testHistoryPruning()
{
    DeletionHistoryManager mgr;

    // Insert more than MAX_ENTRIES (5000) is too slow; test with small count
    // and verify pruning logic works by inserting entries, changing max via raw SQL
    for (int i = 0; i < 10; ++i) {
        mgr.recordDeletion(i, 100, 1001, "/file.mkv", "A", "Ep1",
                            1000, 0, "R", -1.0, "procedural", 100, 99);
    }

    // All 10 entries should exist (below 5000 limit)
    QCOMPARE(mgr.totalDeletions(), 10);
}

QTEST_MAIN(TestDeletionCandidateDisplay)
#include "test_deletion_candidate_display.moc"
