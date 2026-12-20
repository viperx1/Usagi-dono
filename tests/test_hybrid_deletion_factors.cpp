#include <QTest>
#include <QDateTime>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <cmath>
#include "../usagi/src/deletionlockmanager.h"
#include "../usagi/src/factorweightlearner.h"
#include "../usagi/src/hybriddeletionclassifier.h"
#include "../usagi/src/watchsessionmanager.h"

/**
 * Tests for Tier 4 factor values computed by HybridDeletionClassifier.
 * Currently covers watch_recency.
 */
class TestHybridDeletionFactors : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void cleanup();

    void testWatchRecencyUsesEpisodeTimestamp();
    void testWatchRecencyIsSharedPerEpisode();
    void testWatchRecencyFallsBackToAnime();
    void testWatchRecencyNeutralWhenUnknown();

private:
    void insertAnime(int aid, int eptotal);
    void insertFile(int lid, int aid, int eid, int fid, qint64 size,
                    const QString &path, int episodeNumber);
};

void TestHybridDeletionFactors::initTestCase()
{
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());

    QSqlQuery q(db);
    QVERIFY2(q.exec("CREATE TABLE settings (name TEXT PRIMARY KEY, value TEXT)"), qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE anime ("
                    "aid INTEGER PRIMARY KEY, nameromaji TEXT, eptotal INTEGER, "
                    "hidden INTEGER DEFAULT 0, relaidlist TEXT, relaidtype TEXT)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE episode (eid INTEGER PRIMARY KEY, epno TEXT)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE local_files (id INTEGER PRIMARY KEY AUTOINCREMENT, path TEXT UNIQUE)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE file ("
                    "fid INTEGER PRIMARY KEY, state INTEGER DEFAULT 0, quality TEXT, "
                    "lang_dub TEXT, lang_sub TEXT, gid INTEGER DEFAULT 0, size BIGINT DEFAULT 0)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE `group` (gid INTEGER PRIMARY KEY, name TEXT)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE mylist ("
                    "lid INTEGER PRIMARY KEY, aid INTEGER, eid INTEGER, fid INTEGER, "
                    "local_file INTEGER, viewed INTEGER DEFAULT 0, state INTEGER DEFAULT 1, "
                    "deletion_locked INTEGER DEFAULT 0, viewdate INTEGER DEFAULT 0, "
                    "last_played INTEGER DEFAULT 0)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE watched_episodes (eid INTEGER PRIMARY KEY, watched_at INTEGER NOT NULL)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE deletion_locks ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT, aid INTEGER, eid INTEGER, locked_at INTEGER)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE deletion_factor_weights ("
                    "factor TEXT PRIMARY KEY, weight REAL DEFAULT 0.0, total_adjustments INTEGER DEFAULT 0)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE deletion_choices ("
                    "id INTEGER PRIMARY KEY AUTOINCREMENT, kept_lid INTEGER, deleted_lid INTEGER, "
                    "kept_factors TEXT, deleted_factors TEXT, chosen_at INTEGER, target_factor TEXT)"),
             qPrintable(q.lastError().text()));
}

void TestHybridDeletionFactors::cleanupTestCase()
{
    {
        QSqlDatabase db = QSqlDatabase::database();
        db.close();
    }
    QSqlDatabase::removeDatabase(QSqlDatabase::defaultConnection);
}

void TestHybridDeletionFactors::cleanup()
{
    QSqlDatabase db = QSqlDatabase::database();
    QSqlQuery q(db);
    q.exec("DELETE FROM mylist");
    q.exec("DELETE FROM file");
    q.exec("DELETE FROM local_files");
    q.exec("DELETE FROM episode");
    q.exec("DELETE FROM anime");
    q.exec("DELETE FROM watched_episodes");
    q.exec("DELETE FROM watch_sessions");
    q.exec("DELETE FROM session_watched_episodes");
}

void TestHybridDeletionFactors::insertAnime(int aid, int eptotal)
{
    QSqlQuery q(QSqlDatabase::database());
    q.prepare("INSERT INTO anime (aid, nameromaji, eptotal) VALUES (?, ?, ?)");
    q.addBindValue(aid);
    q.addBindValue(QString("Anime %1").arg(aid));
    q.addBindValue(eptotal);
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
}

void TestHybridDeletionFactors::insertFile(int lid, int aid, int eid, int fid, qint64 size,
                                            const QString &path, int episodeNumber)
{
    QSqlQuery q(QSqlDatabase::database());
    q.prepare("INSERT OR IGNORE INTO local_files (path) VALUES (?)");
    q.addBindValue(path);
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
    q.prepare("SELECT id FROM local_files WHERE path = ?");
    q.addBindValue(path);
    QVERIFY(q.exec() && q.next());
    const int localFileId = q.value(0).toInt();

    q.prepare("INSERT OR IGNORE INTO episode (eid, epno) VALUES (?, ?)");
    q.addBindValue(eid);
    q.addBindValue(QString::number(episodeNumber));
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));

    q.prepare("INSERT OR IGNORE INTO file (fid, size) VALUES (?, ?)");
    q.addBindValue(fid);
    q.addBindValue(size);
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));

    q.prepare("INSERT INTO mylist (lid, aid, eid, fid, local_file, viewed) "
              "VALUES (?, ?, ?, ?, ?, 1)");
    q.addBindValue(lid);
    q.addBindValue(aid);
    q.addBindValue(eid);
    q.addBindValue(fid);
    q.addBindValue(localFileId);
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
}

void TestHybridDeletionFactors::testWatchRecencyUsesEpisodeTimestamp()
{
    insertAnime(1, 12);
    insertFile(1, 1, 101, 501, 200LL * 1024 * 1024, "/test/ep1.mkv", 1);
    insertFile(2, 1, 102, 502, 200LL * 1024 * 1024, "/test/ep2.mkv", 2);

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QSqlQuery q(QSqlDatabase::database());
    q.prepare("INSERT INTO watched_episodes (eid, watched_at) VALUES (?, ?)");
    q.addBindValue(101);
    q.addBindValue(now - 30 * 86400);
    QVERIFY(q.exec());

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    // 30-day time constant => exp(-1)
    const auto factors = classifier.normalizeFactors(1);
    QVERIFY(qAbs(factors.value("watch_recency") - std::exp(-1.0)) < 0.01);
}

void TestHybridDeletionFactors::testWatchRecencyIsSharedPerEpisode()
{
    insertAnime(1, 12);
    // Two files for the same episode; per-file viewdate/last_played differ.
    insertFile(1, 1, 101, 501, 200LL * 1024 * 1024, "/test/ep1-a.mkv", 1);
    insertFile(2, 1, 101, 502, 200LL * 1024 * 1024, "/test/ep1-b.mkv", 1);

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QSqlQuery q(QSqlDatabase::database());
    q.prepare("INSERT INTO watched_episodes (eid, watched_at) VALUES (?, ?)");
    q.addBindValue(101);
    q.addBindValue(now - 10 * 86400);
    QVERIFY(q.exec());
    q.prepare("UPDATE mylist SET viewdate = ? WHERE lid = 1");
    q.addBindValue(now - 300 * 86400);
    QVERIFY(q.exec());
    q.prepare("UPDATE mylist SET last_played = ? WHERE lid = 2");
    q.addBindValue(now);
    QVERIFY(q.exec());

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto a = classifier.normalizeFactors(1);
    const auto b = classifier.normalizeFactors(2);
    QVERIFY(qAbs(a.value("watch_recency") - b.value("watch_recency")) < 0.001);
    QVERIFY(qAbs(a.value("watch_recency") - std::exp(-10.0 / 30.0)) < 0.01);
}

void TestHybridDeletionFactors::testWatchRecencyFallsBackToAnime()
{
    insertAnime(1, 12);
    insertFile(1, 1, 101, 501, 200LL * 1024 * 1024, "/test/ep1.mkv", 1);
    insertFile(2, 1, 102, 502, 200LL * 1024 * 1024, "/test/ep2.mkv", 2);

    const qint64 now = QDateTime::currentSecsSinceEpoch();
    QSqlQuery q(QSqlDatabase::database());
    // Only ep1 has an episode-level timestamp.
    q.prepare("INSERT INTO watched_episodes (eid, watched_at) VALUES (?, ?)");
    q.addBindValue(101);
    q.addBindValue(now - 15 * 86400);
    QVERIFY(q.exec());

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    // ep2 has no own timestamp -> inherits anime fallback from ep1.
    const auto factors = classifier.normalizeFactors(2);
    QVERIFY(qAbs(factors.value("watch_recency") - std::exp(-15.0 / 30.0)) < 0.01);
}

void TestHybridDeletionFactors::testWatchRecencyNeutralWhenUnknown()
{
    insertAnime(1, 12);
    insertFile(1, 1, 101, 501, 200LL * 1024 * 1024, "/test/ep1.mkv", 1);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto factors = classifier.normalizeFactors(1);
    QCOMPARE(factors.value("watch_recency"), 0.5);
}

QTEST_MAIN(TestHybridDeletionFactors)
#include "test_hybrid_deletion_factors.moc"
