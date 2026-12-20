#include <QTest>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include "../usagi/src/deletionqueue.h"
#include "../usagi/src/hybriddeletionclassifier.h"
#include "../usagi/src/deletionlockmanager.h"
#include "../usagi/src/factorweightlearner.h"
#include "../usagi/src/watchsessionmanager.h"

/**
 * Tests that DeletionQueue::scheduleRebuild() debounces rapid calls
 * into a single rebuild, while rebuild() fires immediately.
 */
class TestDeletionQueueDebounce : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void cleanup();

    void testScheduleRebuildCoalesces();
    void testRebuildFiresImmediately();
    void testRebuildCancelsPendingSchedule();
    void testDebounceConstant();
    void testRecordGroupPreferenceForLids();
    void testSortHonorsGroupPreferences();
    void testSortKeepsProceduralTiersFirst();

private:
    void setupDatabase();
    void teardownDatabase();
};

// ---------------------------------------------------------------------------
// Setup / Teardown
// ---------------------------------------------------------------------------

void TestDeletionQueueDebounce::setupDatabase()
{
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());

    QSqlQuery q(db);
    q.exec("CREATE TABLE IF NOT EXISTS mylist ("
           "lid INTEGER PRIMARY KEY, state INTEGER DEFAULT 0, "
           "local_file INTEGER, fid INTEGER)");
    q.exec("CREATE TABLE IF NOT EXISTS local_files ("
           "id INTEGER PRIMARY KEY, path TEXT)");
    q.exec("CREATE TABLE IF NOT EXISTS file ("
           "fid INTEGER PRIMARY KEY, gid INTEGER)");
    q.exec("CREATE TABLE IF NOT EXISTS deletion_locks ("
           "id INTEGER PRIMARY KEY AUTOINCREMENT, "
           "lock_type TEXT NOT NULL, target_id INTEGER NOT NULL, "
           "UNIQUE(lock_type, target_id))");
    q.exec("CREATE TABLE IF NOT EXISTS deletion_factor_weights ("
           "factor TEXT PRIMARY KEY, weight REAL DEFAULT 0.0)");
    q.exec("CREATE TABLE IF NOT EXISTS deletion_choices ("
           "id INTEGER PRIMARY KEY AUTOINCREMENT, "
           "kept_lid INTEGER, deleted_lid INTEGER, timestamp TEXT)");
    q.exec("CREATE TABLE IF NOT EXISTS group_preferences ("
           "higher_gid INTEGER NOT NULL, lower_gid INTEGER NOT NULL, "
           "chosen_at INTEGER, PRIMARY KEY(higher_gid, lower_gid))");
}

void TestDeletionQueueDebounce::teardownDatabase()
{
    QSqlDatabase::database().close();
    QSqlDatabase::removeDatabase(QSqlDatabase::defaultConnection);
}

void TestDeletionQueueDebounce::initTestCase()
{
    setupDatabase();
}

void TestDeletionQueueDebounce::cleanupTestCase()
{
    teardownDatabase();
}

void TestDeletionQueueDebounce::cleanup()
{
    QSqlQuery q(QSqlDatabase::database());
    q.exec("DELETE FROM mylist");
    q.exec("DELETE FROM local_files");
    q.exec("DELETE FROM file");
    q.exec("DELETE FROM group_preferences");
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

void TestDeletionQueueDebounce::testScheduleRebuildCoalesces()
{
    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    DeletionQueue queue(classifier, lockManager, learner);

    QSignalSpy spy(&queue, &DeletionQueue::queueRebuilt);
    QVERIFY(spy.isValid());

    // Call scheduleRebuild many times rapidly
    for (int i = 0; i < 20; ++i) {
        queue.scheduleRebuild();
    }

    // No immediate signal — rebuild is deferred
    QCOMPARE(spy.count(), 0);

    // Wait for the debounce timer to fire
    QVERIFY(spy.wait(DeletionQueue::DEBOUNCE_MS + 500));

    // Only a single rebuild should have occurred
    QCOMPARE(spy.count(), 1);
}

void TestDeletionQueueDebounce::testRebuildFiresImmediately()
{
    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    DeletionQueue queue(classifier, lockManager, learner);

    QSignalSpy spy(&queue, &DeletionQueue::queueRebuilt);
    QVERIFY(spy.isValid());

    // Direct rebuild() fires synchronously
    queue.rebuild();

    QCOMPARE(spy.count(), 1);
}

void TestDeletionQueueDebounce::testRebuildCancelsPendingSchedule()
{
    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    DeletionQueue queue(classifier, lockManager, learner);

    QSignalSpy spy(&queue, &DeletionQueue::queueRebuilt);
    QVERIFY(spy.isValid());

    // Schedule a deferred rebuild
    queue.scheduleRebuild();
    QCOMPARE(spy.count(), 0);

    // Immediate rebuild should cancel the pending timer
    queue.rebuild();
    QCOMPARE(spy.count(), 1);

    // Wait past the original debounce — no second rebuild should fire
    QTest::qWait(DeletionQueue::DEBOUNCE_MS + 200);
    QCOMPARE(spy.count(), 1);
}

void TestDeletionQueueDebounce::testDebounceConstant()
{
    QVERIFY(DeletionQueue::DEBOUNCE_MS > 0);
    QVERIFY(DeletionQueue::DEBOUNCE_MS <= 2000);
}

void TestDeletionQueueDebounce::testRecordGroupPreferenceForLids()
{
    QSqlDatabase db = QSqlDatabase::database();
    QSqlQuery q(db);
    QVERIFY(q.exec("INSERT INTO file (fid, gid) VALUES (1, 10)"));
    QVERIFY(q.exec("INSERT INTO file (fid, gid) VALUES (2, 20)"));
    QVERIFY(q.exec("INSERT INTO mylist (lid, fid) VALUES (100, 1)"));
    QVERIFY(q.exec("INSERT INTO mylist (lid, fid) VALUES (200, 2)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    DeletionQueue queue(classifier, lockManager, learner);

    QVERIFY(queue.recordGroupPreferenceForLids(100, 200));
    QVERIFY(queue.groupPreferences().isHigher(10, 20));
    QVERIFY(!queue.groupPreferences().isHigher(20, 10));

    // Same group / invalid lids do not create a preference.
    QVERIFY(!queue.recordGroupPreferenceForLids(100, 100));
    QVERIFY(!queue.recordGroupPreferenceForLids(100, 999));
}

void TestDeletionQueueDebounce::testSortHonorsGroupPreferences()
{
    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();

    auto makeCandidate = [](int lid, int gid, double score) {
        DeletionCandidate c;
        c.lid = lid;
        c.gid = gid;
        c.tier = DeletionTier::LEARNED_PREFERENCE;
        c.learnedScore = score;
        return c;
    };
    auto lids = [](const QList<DeletionCandidate> &candidates) {
        QList<int> out;
        for (const auto &c : candidates) out.append(c.lid);
        return out;
    };

    // gid 10 is preferred over gid 20, even though its file has the lowest score.
    QList<DeletionCandidate> pair = {
        makeCandidate(1, 10, -3.0),
        makeCandidate(2, 20, -1.0),
    };
    DeletionQueue::sortCandidatesForDeletion(pair, prefs);
    QCOMPARE(lids(pair), QList<int>({1, 2}));  // No preference yet: score order.

    QVERIFY(prefs.recordPreference(10, 20));
    DeletionQueue::sortCandidatesForDeletion(pair, prefs);
    QCOMPARE(lids(pair), QList<int>({2, 1}));

    // Transitive ranking (10 > 20 > 30) and an unrelated group that
    // interleaves by score.
    prefs.clearPreferences();
    QVERIFY(prefs.recordPreference(10, 20));
    QVERIFY(prefs.recordPreference(20, 30));
    QList<DeletionCandidate> chain = {
        makeCandidate(1, 10, -9.0),
        makeCandidate(2, 20, -5.0),
        makeCandidate(3, 30, -1.0),
        makeCandidate(4, 40, -3.0),
    };
    DeletionQueue::sortCandidatesForDeletion(chain, prefs);
    QCOMPARE(lids(chain), QList<int>({4, 3, 2, 1}));
    prefs.clearPreferences();
}

void TestDeletionQueueDebounce::testSortKeepsProceduralTiersFirst()
{
    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();
    QVERIFY(prefs.recordPreference(10, 20));

    DeletionCandidate procedural;
    procedural.lid = 1;
    procedural.gid = 20;
    procedural.tier = DeletionTier::HIDDEN_ANIME;
    procedural.learnedScore = 0.0;

    DeletionCandidate learned;
    learned.lid = 2;
    learned.gid = 10;
    learned.tier = DeletionTier::LEARNED_PREFERENCE;
    learned.learnedScore = -100.0;

    QList<DeletionCandidate> candidates = {learned, procedural};
    DeletionQueue::sortCandidatesForDeletion(candidates, prefs);
    QCOMPARE(candidates[0].lid, 1);
    QCOMPARE(candidates[1].lid, 2);
    prefs.clearPreferences();
}

QTEST_MAIN(TestDeletionQueueDebounce)
#include "test_deletion_queue_debounce.moc"
