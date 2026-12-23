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
#include "../usagi/src/grouppreferencemanager.h"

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
    void testViewPercentageNeutralWithoutSession();
    void testViewPercentageUsesChainTotals();
    void testViewPercentageProceduralPenalty();
    void testStorageDensityRanksRawBitrate();
    void testStorageDensityNormalizesResolutionAndCodec();
    void testStorageDensityFallbackToSizeAndLength();
    void testStorageDensityNoPenaltyWhenUnknown();
    void testWatchDistanceRawPenalty();
    void testWatchDistanceNoPenaltyAboveAverageNotSaturated();
    void testWatchDistanceChainOffsets();
    void testWatchDistanceNoSessionNoPenalty();
    void testGroupPreferenceDuplicateDeletesLowerGroupFile();
    void testPreferredGroupNotDeletedByLowerGroupAlternative();
    void testPreferredGroupNotDeletedByLowerGroupLanguage();
    void testEpisodeWatchStatusIsSharedAcrossDuplicateFiles();
    void testDeletedMylistStateIsNotTreatedAsLocalAlternative();
    void testAnimeLockProtectsLastRemainingFileWithStaleCache();
    void testEpisodeLockProtectsFileWithStaleCache();
    void testLockedAnimeOffersLowerRatedDuplicate();
    void testLockedAnimeKeepsPreferredGroupOverLowerGroup();
    void testLockedAnimeKeepsNewerRevision();
    void testLockedAnimeOffersUnviewedDuplicate();
    void testLockedEpisodeOffersDuplicateWithSameMetadata();
    void testLockedEpisodeKeepsPreferredLanguageOverQuality();
    void testQualityComparisonUsesOrderedQualityRank();
    void testCompositeQualityDuplicateDetected();
    void testSourceRankBeatsCodecAndBitrate();
    void testCodecRankBeatsRawBitrate();
    void testSourceRankOrder();
    void testUnknownSourceIsNeutral();
    void testIncompleteVideoMetadataNotLowerQualityDuplicate();
    void testMissingQualityIsNotLowerQualityDuplicate();
    void testCandidateDisplayMetadataUsesTitleFallback();

private:
    void insertAnime(int aid, int eptotal, int prequel = 0, int sequel = 0);
    void insertFile(int lid, int aid, int eid, int fid, qint64 size,
                    const QString &path, int episodeNumber,
                    int bitrateKbps = 0, const QString &resolution = QString(),
                    const QString &codec = QString(), qint64 lengthSeconds = 0);
};

void TestHybridDeletionFactors::initTestCase()
{
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());

    QSqlQuery q(db);
    QVERIFY2(q.exec("CREATE TABLE settings (name TEXT PRIMARY KEY, value TEXT)"), qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE anime ("
                    "aid INTEGER PRIMARY KEY, nameromaji TEXT, eptotal INTEGER, episodes INTEGER, "
                    "hidden INTEGER DEFAULT 0, relaidlist TEXT, relaidtype TEXT)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE episode (eid INTEGER PRIMARY KEY, epno TEXT, name TEXT, nameromaji TEXT)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE anime_titles (aid INTEGER, type INTEGER, language TEXT, title TEXT)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE local_files (id INTEGER PRIMARY KEY AUTOINCREMENT, path TEXT UNIQUE)"),
             qPrintable(q.lastError().text()));
    QVERIFY2(q.exec("CREATE TABLE file ("
                    "fid INTEGER PRIMARY KEY, state INTEGER DEFAULT 0, quality TEXT, "
                    "lang_dub TEXT, lang_sub TEXT, gid INTEGER DEFAULT 0, size BIGINT DEFAULT 0, "
                    "bitrate_video INTEGER DEFAULT 0, resolution TEXT, codec_video TEXT, "
                    "source TEXT, codec_audio TEXT, bitrate_audio INTEGER DEFAULT 0, "
                    "length INTEGER DEFAULT 0)"),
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
    q.exec("DELETE FROM `group`");
    q.exec("DELETE FROM group_preferences");
    q.exec("DELETE FROM deletion_locks");
    q.exec("DELETE FROM anime_titles");
}

void TestHybridDeletionFactors::insertAnime(int aid, int eptotal, int prequel, int sequel)
{
    QStringList relAids;
    QStringList relTypes;
    if (prequel > 0) {
        relAids << QString::number(prequel);
        relTypes << QStringLiteral("prequel");
    }
    if (sequel > 0) {
        relAids << QString::number(sequel);
        relTypes << QStringLiteral("sequel");
    }

    QSqlQuery q(QSqlDatabase::database());
    q.prepare("INSERT INTO anime (aid, nameromaji, eptotal, relaidlist, relaidtype) "
              "VALUES (?, ?, ?, ?, ?)");
    q.addBindValue(aid);
    q.addBindValue(QString("Anime %1").arg(aid));
    q.addBindValue(eptotal);
    q.addBindValue(relAids.join("'"));
    q.addBindValue(relTypes.join("'"));
    QVERIFY2(q.exec(), qPrintable(q.lastError().text()));
}

void TestHybridDeletionFactors::insertFile(int lid, int aid, int eid, int fid, qint64 size,
                                            const QString &path, int episodeNumber,
                                            int bitrateKbps, const QString &resolution,
                                            const QString &codec, qint64 lengthSeconds)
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

    q.prepare("INSERT OR IGNORE INTO file (fid, size, bitrate_video, resolution, "
              "codec_video, length) VALUES (?, ?, ?, ?, ?, ?)");
    q.addBindValue(fid);
    q.addBindValue(size);
    q.addBindValue(bitrateKbps);
    q.addBindValue(resolution);
    q.addBindValue(codec);
    q.addBindValue(lengthSeconds);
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

void TestHybridDeletionFactors::testViewPercentageNeutralWithoutSession()
{
    insertAnime(1, 12);
    insertFile(1, 1, 101, 501, 200LL * 1024 * 1024, "/test/nosession.mkv", 1);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto factors = classifier.normalizeFactors(1);
    QCOMPARE(factors.value("view_percentage"), 0.5);
}

void TestHybridDeletionFactors::testViewPercentageUsesChainTotals()
{
    // Anime 10 (10 eps) -> Anime 20 (30 eps): chain total = 40 episodes.
    insertAnime(10, 10, 0, 20);
    insertAnime(20, 30, 10, 0);
    insertFile(102, 20, 202, 602, 200LL * 1024 * 1024, "/test/sequel.mkv", 2);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    sessionManager.startSession(10, 1);
    for (int ep = 1; ep <= 5; ++ep) {
        sessionManager.markEpisodeWatched(10, ep);
    }
    // Inactive sessions must still contribute to progress.
    sessionManager.endSession(10);

    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    const auto factors = classifier.normalizeFactors(102);
    QVERIFY(qAbs(factors.value("view_percentage") - (5.0 / 40.0)) < 0.001);
}

void TestHybridDeletionFactors::testViewPercentageProceduralPenalty()
{
    insertAnime(30, 10);
    insertAnime(31, 10);
    insertFile(1, 30, 301, 701, 200LL * 1024 * 1024, "/test/full.mkv", 1);
    insertFile(2, 31, 311, 711, 200LL * 1024 * 1024, "/test/partial.mkv", 1);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    sessionManager.startSession(30, 1);
    for (int ep = 1; ep <= 10; ++ep) {
        sessionManager.markEpisodeWatched(30, ep);
    }
    sessionManager.endSession(30);

    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    const auto fullFactors = classifier.normalizeFactors(1);
    const auto partialFactors = classifier.normalizeFactors(2);
    QVERIFY(fullFactors.value("view_percentage") > partialFactors.value("view_percentage"));

    const DeletionCandidate full = classifier.classify(1);
    const DeletionCandidate partial = classifier.classify(2);
    // Fixed negative coefficient: higher watched progress lowers keep score.
    QVERIFY(full.learnedScore < partial.learnedScore);
}

void TestHybridDeletionFactors::testStorageDensityRanksRawBitrate()
{
    insertAnime(40, 12);
    insertFile(1, 40, 401, 801, 200LL * 1024 * 1024, "/test/8mbps.mkv", 1,
               8000, "1080p", "H.264", 1200);
    insertFile(2, 40, 402, 802, 200LL * 1024 * 1024, "/test/2mbps.mkv", 2,
               2000, "1080p", "H.264", 1200);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto high = classifier.normalizeFactors(1);
    const auto low = classifier.normalizeFactors(2);
    QVERIFY(qAbs(high.value("storage_cost") - 8.0) < 0.01);
    QVERIFY(qAbs(low.value("storage_cost") - 2.0) < 0.01);

    const DeletionCandidate highCand = classifier.classify(1);
    const DeletionCandidate lowCand = classifier.classify(2);
    QVERIFY(qAbs(qAbs(highCand.learnedScore - lowCand.learnedScore) - 0.6) < 0.01);
    QVERIFY(highCand.learnedScore < lowCand.learnedScore);
}

void TestHybridDeletionFactors::testStorageDensityNormalizesResolutionAndCodec()
{
    insertAnime(41, 12);
    // 0.47 Mbps HEVC at 640x480 has higher density than 2.4 Mbps HEVC at 1080p.
    insertFile(1, 41, 411, 811, 200LL * 1024 * 1024, "/test/480p.mkv", 1,
               470, "640x480", "HEVC", 1200);
    insertFile(2, 41, 412, 812, 200LL * 1024 * 1024, "/test/1080p.mkv", 2,
               2400, "1080p", "HEVC", 1200);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto sd = classifier.normalizeFactors(1);
    const auto hd = classifier.normalizeFactors(2);
    QVERIFY(qAbs(sd.value("storage_cost") - 6.33) < 0.05);
    QVERIFY(qAbs(hd.value("storage_cost") - 4.8) < 0.01);
    QVERIFY(sd.value("storage_cost") > hd.value("storage_cost"));
}

void TestHybridDeletionFactors::testStorageDensityFallbackToSizeAndLength()
{
    insertAnime(42, 12);
    // 50 MB over 100 s = 4 Mbps equivalent at 1080p H.264.
    insertFile(1, 42, 421, 821, 50000000LL, "/test/fallback.mkv", 1,
               0, "1080p", "H.264", 100);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto factors = classifier.normalizeFactors(1);
    QVERIFY(qAbs(factors.value("storage_cost") - 4.0) < 0.01);
}

void TestHybridDeletionFactors::testStorageDensityNoPenaltyWhenUnknown()
{
    insertAnime(43, 12);
    insertFile(1, 43, 431, 831, 200LL * 1024 * 1024, "/test/unknown.mkv", 1);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const auto factors = classifier.normalizeFactors(1);
    QCOMPARE(factors.value("storage_cost"), 0.0);
}

void TestHybridDeletionFactors::testWatchDistanceRawPenalty()
{
    insertAnime(50, 12);
    insertFile(1, 50, 501, 901, 200LL * 1024 * 1024, "/test/ep3.mkv", 3);
    insertFile(2, 50, 502, 902, 200LL * 1024 * 1024, "/test/ep5.mkv", 5);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    sessionManager.startSession(50, 5);

    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    const DeletionCandidate farCand = classifier.classify(1);
    const DeletionCandidate nearCand = classifier.classify(2);
    // ep3 is 2 episodes from current ep5: penalty 0.05 * 2 = 0.10.
    QVERIFY(qAbs((nearCand.learnedScore - farCand.learnedScore) - 0.10) < 0.001);
    QVERIFY(farCand.learnedScore < nearCand.learnedScore);
    QVERIFY(farCand.reason.contains("watch distance: 2 eps"));
}

void TestHybridDeletionFactors::testWatchDistanceNoPenaltyAboveAverageNotSaturated()
{
    insertAnime(51, 100);
    insertFile(1, 51, 511, 911, 200LL * 1024 * 1024, "/test/ep1.mkv", 1);
    insertFile(2, 51, 512, 912, 200LL * 1024 * 1024, "/test/ep20.mkv", 20);
    insertFile(3, 51, 513, 913, 200LL * 1024 * 1024, "/test/ep80.mkv", 80);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    sessionManager.startSession(51, 81);

    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    const DeletionCandidate d1 = classifier.classify(1);  // distance 80
    const DeletionCandidate d2 = classifier.classify(2);  // distance 61
    const DeletionCandidate d3 = classifier.classify(3);  // distance 1
    // Linear raw distance with no saturation: 19 eps apart differs by 0.95.
    QVERIFY(qAbs((d2.learnedScore - d1.learnedScore) - 0.05 * 19.0) < 0.001);
    QVERIFY(qAbs((d3.learnedScore - d1.learnedScore) - 0.05 * 79.0) < 0.001);
    QVERIFY(d1.learnedScore < d2.learnedScore);
    QVERIFY(d2.learnedScore < d3.learnedScore);
}

void TestHybridDeletionFactors::testWatchDistanceChainOffsets()
{
    // Anime 60 (12 eps) -> Anime 61 (12 eps). Active session is on 60 at ep10.
    // Candidate ep2 of 61 is at global episode 12 + 2 = 14, distance 4.
    insertAnime(60, 12, 0, 61);
    insertAnime(61, 12, 60, 0);
    insertFile(1, 61, 611, 921, 200LL * 1024 * 1024, "/test/sequel-ep2.mkv", 2);
    insertFile(2, 61, 613, 923, 200LL * 1024 * 1024, "/test/sequel-ep9.mkv", 9);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    sessionManager.startSession(60, 10);

    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);
    const DeletionCandidate d2 = classifier.classify(1);  // distance 4
    const DeletionCandidate d9 = classifier.classify(2);  // distance 11
    QVERIFY(qAbs((d2.learnedScore - d9.learnedScore) - 0.05 * 7.0) < 0.001);
    QVERIFY(d9.learnedScore < d2.learnedScore);
}

void TestHybridDeletionFactors::testWatchDistanceNoSessionNoPenalty()
{
    insertAnime(52, 12);
    insertFile(1, 52, 521, 931, 200LL * 1024 * 1024, "/test/nosession-ep1.mkv", 1);
    insertFile(2, 52, 522, 932, 200LL * 1024 * 1024, "/test/nosession-ep10.mkv", 10);

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate d1 = classifier.classify(1);
    const DeletionCandidate d10 = classifier.classify(2);
    QVERIFY(qAbs(d1.learnedScore - d10.learnedScore) < 0.001);
    QVERIFY(!d1.reason.contains("watch distance"));
}

void TestHybridDeletionFactors::testGroupPreferenceDuplicateDeletesLowerGroupFile()
{
    insertAnime(70, 12);
    insertFile(1, 70, 701, 951, 200LL * 1024 * 1024, "/test/pref-ep.mkv", 1);
    insertFile(2, 70, 701, 952, 200LL * 1024 * 1024, "/test/lower-ep.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (10, 'Preferred')"));
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (20, 'Lower')"));
    QVERIFY(q.exec("UPDATE file SET gid = 10, quality = 'very high' WHERE fid = 951"));
    QVERIFY(q.exec("UPDATE file SET gid = 20, quality = 'very high' WHERE fid = 952"));
    // Lower-preference duplicate is unviewed (normally protected).
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid = 2"));

    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();
    QVERIFY(prefs.recordPreference(10, 20));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate lower = classifier.classify(2);
    QCOMPARE(lower.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(lower.replacementLid, 1);
    QVERIFY(lower.reason.contains("Preferred"));
    QVERIFY(lower.reason.contains("Lower"));

    const DeletionCandidate preferred = classifier.classify(1);
    QVERIFY(preferred.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(preferred.tier, static_cast<int>(DeletionTier::LEARNED_PREFERENCE));
    prefs.clearPreferences();
}

void TestHybridDeletionFactors::testPreferredGroupNotDeletedByLowerGroupAlternative()
{
    insertAnime(71, 12);
    insertFile(1, 71, 711, 961, 200LL * 1024 * 1024, "/test/pref-lowquality.mkv", 1);
    insertFile(2, 71, 711, 962, 200LL * 1024 * 1024, "/test/lower-hiquality.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (10, 'Preferred')"));
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (20, 'Lower')"));
    QVERIFY(q.exec("UPDATE file SET gid = 10, quality = 'low' WHERE fid = 961"));
    QVERIFY(q.exec("UPDATE file SET gid = 20, quality = 'very high' WHERE fid = 962"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));

    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();
    QVERIFY(prefs.recordPreference(10, 20));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate preferred = classifier.classify(1);
    QVERIFY(preferred.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));

    const DeletionCandidate lower = classifier.classify(2);
    QCOMPARE(lower.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(lower.replacementLid, 1);
    prefs.clearPreferences();
}

void TestHybridDeletionFactors::testPreferredGroupNotDeletedByLowerGroupLanguage()
{
    insertAnime(72, 12);
    insertFile(1, 72, 721, 971, 200LL * 1024 * 1024, "/test/pref-lang.mkv", 1);
    insertFile(2, 72, 721, 972, 200LL * 1024 * 1024, "/test/lower-lang.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (10, 'Preferred')"));
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (20, 'Lower')"));
    QVERIFY(q.exec("INSERT INTO settings (name, value) VALUES ('preferredAudioLanguages', 'japanese')"));
    QVERIFY(q.exec("INSERT INTO settings (name, value) VALUES ('preferredSubtitleLanguages', 'english')"));
    QVERIFY(q.exec("UPDATE file SET gid = 10, quality = 'very high', lang_dub = 'german', lang_sub = 'english' WHERE fid = 971"));
    QVERIFY(q.exec("UPDATE file SET gid = 20, quality = 'very high', lang_dub = 'japanese', lang_sub = 'english' WHERE fid = 972"));

    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();
    QVERIFY(prefs.recordPreference(10, 20));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate preferred = classifier.classify(1);
    QVERIFY(preferred.tier != static_cast<int>(DeletionTier::LANGUAGE_MISMATCH));
    QVERIFY(preferred.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));

    const DeletionCandidate lower = classifier.classify(2);
    QCOMPARE(lower.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(lower.replacementLid, 1);

    QVERIFY(q.exec("DELETE FROM settings WHERE name IN ('preferredAudioLanguages', 'preferredSubtitleLanguages')"));
    prefs.clearPreferences();
}

void TestHybridDeletionFactors::testEpisodeWatchStatusIsSharedAcrossDuplicateFiles()
{
    insertAnime(73, 12);
    insertFile(1, 73, 731, 981, 200LL * 1024 * 1024, "/test/ep-watched-a.mkv", 1);
    insertFile(2, 73, 731, 982, 200LL * 1024 * 1024, "/test/ep-watched-b.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    // Per-file viewed flags diverge, but the episode is watched.
    QVERIFY(q.exec("UPDATE mylist SET viewed = 1, viewdate = 0 WHERE lid = 1"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0, viewdate = 0 WHERE lid = 2"));
    QVERIFY(q.exec("INSERT OR REPLACE INTO watched_episodes (eid, watched_at) "
                   "VALUES (731, 1700000000)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate a = classifier.classify(1);
    const DeletionCandidate b = classifier.classify(2);
    QCOMPARE(a.tier, static_cast<int>(DeletionTier::LEARNED_PREFERENCE));
    QCOMPARE(b.tier, static_cast<int>(DeletionTier::LEARNED_PREFERENCE));
}

void TestHybridDeletionFactors::testDeletedMylistStateIsNotTreatedAsLocalAlternative()
{
    insertAnime(74, 12);
    insertFile(1, 74, 741, 991, 200LL * 1024 * 1024, "/test/live-ep.mkv", 1);
    insertFile(2, 74, 741, 992, 200LL * 1024 * 1024, "/test/deleted-ep.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'low' WHERE fid = 991"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid = 992"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid = 1"));
    // Mark the better-quality duplicate as deleted in mylist.
    QVERIFY(q.exec("UPDATE mylist SET state = 3 WHERE lid = 2"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate live = classifier.classify(1);
    QVERIFY(live.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QVERIFY(live.replacementLid != 2);

    const DeletionCandidate deleted = classifier.classify(2);
    QCOMPARE(deleted.tier, static_cast<int>(DeletionTier::PROTECTED));
}

void TestHybridDeletionFactors::testAnimeLockProtectsLastRemainingFileWithStaleCache()
{
    insertAnime(75, 12);
    insertFile(1, 75, 751, 1001, 200LL * 1024 * 1024, "/test/ep22-old.mkv", 22);
    insertFile(2, 75, 751, 1002, 200LL * 1024 * 1024, "/test/ep22-only.mkv", 22);

    QSqlQuery q(QSqlDatabase::database());
    // Old file is already deleted; only lid 2 remains for the episode.
    QVERIFY(q.exec("UPDATE mylist SET state = 3, local_file = NULL WHERE lid = 1"));
    // Anime lock exists in deletion_locks, but the newly added row's
    // denormalized deletion_locked cache was never updated.
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (75, NULL, 1)"));
    QVERIFY(q.exec("UPDATE mylist SET deletion_locked = 0 WHERE lid = 2"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate candidate = classifier.classify(2);
    QCOMPARE(candidate.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(candidate.locked);
    QVERIFY(candidate.reason.contains("Anime locked"));
}

void TestHybridDeletionFactors::testEpisodeLockProtectsFileWithStaleCache()
{
    insertAnime(76, 12);
    insertFile(1, 76, 761, 1011, 200LL * 1024 * 1024, "/test/ep-locked.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (NULL, 761, 1)"));
    QVERIFY(q.exec("UPDATE mylist SET deletion_locked = 0 WHERE lid = 1"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate candidate = classifier.classify(1);
    QCOMPARE(candidate.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(candidate.locked);
    QVERIFY(candidate.reason.contains("Episode locked"));
}

void TestHybridDeletionFactors::testLockedAnimeOffersLowerRatedDuplicate()
{
    insertAnime(77, 12);
    insertFile(1, 77, 771, 1021, 200LL * 1024 * 1024, "/test/locked-best.mkv", 1,
               8000, "1920x1080", "H.264", 1200);
    insertFile(2, 77, 771, 1022, 200LL * 1024 * 1024, "/test/locked-dup.mkv", 1,
               1500, "1280x720", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid = 1021"));
    QVERIFY(q.exec("UPDATE file SET quality = 'low' WHERE fid = 1022"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (77, NULL, 1)"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate best = classifier.classify(1);
    QCOMPARE(best.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(best.locked);

    const DeletionCandidate duplicate = classifier.classify(2);
    QVERIFY(!duplicate.locked);
    QCOMPARE(duplicate.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(duplicate.replacementLid, 1);
}

void TestHybridDeletionFactors::testLockedAnimeKeepsPreferredGroupOverLowerGroup()
{
    insertAnime(84, 12);
    insertFile(1, 84, 841, 1061, 250LL * 1024 * 1024, "/test/locked-pref-group.mkv", 1,
               1000, "1280x720", "H.264", 1200);
    insertFile(2, 84, 841, 1062, 200LL * 1024 * 1024, "/test/locked-lower-group.mkv", 1,
               8000, "1920x1080", "H.265", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (10, 'Preferred')"));
    QVERIFY(q.exec("INSERT INTO `group` (gid, name) VALUES (20, 'Lower')"));
    QVERIFY(q.exec("UPDATE file SET quality = 'low', gid = 10 WHERE fid = 1061"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', gid = 20 WHERE fid = 1062"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (84, NULL, 1)"));

    GroupPreferenceManager prefs;
    prefs.ensureTablesExist();
    prefs.clearPreferences();
    QVERIFY(prefs.recordPreference(10, 20));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate preferred = classifier.classify(1);
    QCOMPARE(preferred.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(preferred.locked);

    const DeletionCandidate lower = classifier.classify(2);
    QVERIFY(!lower.locked);
    QCOMPARE(lower.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(lower.replacementLid, 1);
    QVERIFY(lower.reason.contains("Preferred"));
    QVERIFY(lower.reason.contains("Lower"));
    prefs.clearPreferences();
}

void TestHybridDeletionFactors::testLockedAnimeKeepsNewerRevision()
{
    insertAnime(85, 12);
    // v1 is smaller, so an old size tie-breaker would keep the wrong file.
    insertFile(1, 85, 851, 1071, 200LL * 1024 * 1024, "/test/locked-rev-v1.mkv", 1,
               4000, "1920x1080", "H.264", 1200);
    insertFile(2, 85, 851, 1072, 210LL * 1024 * 1024, "/test/locked-rev-v2.mkv", 1,
               4000, "1920x1080", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', state = 1 WHERE fid = 1071"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', state = 5 WHERE fid = 1072"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (85, NULL, 1)"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate v2 = classifier.classify(2);
    QCOMPARE(v2.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(v2.locked);

    const DeletionCandidate v1 = classifier.classify(1);
    QVERIFY(!v1.locked);
    QCOMPARE(v1.tier, static_cast<int>(DeletionTier::SUPERSEDED_REVISION));
    QCOMPARE(v1.replacementLid, 2);
}

void TestHybridDeletionFactors::testLockedAnimeOffersUnviewedDuplicate()
{
    insertAnime(83, 12);
    insertFile(1, 83, 831, 1051, 200LL * 1024 * 1024, "/test/locked-unviewed-a.mkv", 1,
               4000, "1920x1080", "H.264", 1200);
    insertFile(2, 83, 831, 1052, 200LL * 1024 * 1024, "/test/locked-unviewed-b.mkv", 1,
               4000, "1920x1080", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid IN (1051, 1052)"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (83, NULL, 1)"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate kept = classifier.classify(1);
    QCOMPARE(kept.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(kept.locked);

    const DeletionCandidate duplicate = classifier.classify(2);
    QVERIFY(!duplicate.locked);
    QCOMPARE(duplicate.tier, static_cast<int>(DeletionTier::LEARNED_PREFERENCE));
    QVERIFY(duplicate.reason.contains("locked"));
}

void TestHybridDeletionFactors::testLockedEpisodeOffersDuplicateWithSameMetadata()
{
    insertAnime(78, 12);
    insertFile(1, 78, 781, 1031, 200LL * 1024 * 1024, "/test/locked-same-a.mkv", 1,
               4000, "1920x1080", "H.264", 1200);
    insertFile(2, 78, 781, 1032, 200LL * 1024 * 1024, "/test/locked-same-b.mkv", 1,
               4000, "1920x1080", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid IN (1031, 1032)"));
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (NULL, 781, 1)"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate kept = classifier.classify(1);
    QCOMPARE(kept.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(kept.locked);

    const DeletionCandidate duplicate = classifier.classify(2);
    QVERIFY(!duplicate.locked);
    QCOMPARE(duplicate.tier, static_cast<int>(DeletionTier::LEARNED_PREFERENCE));
}

void TestHybridDeletionFactors::testLockedEpisodeKeepsPreferredLanguageOverQuality()
{
    insertAnime(79, 12);
    // Higher technical quality, but only audio matches the preference.
    insertFile(1, 79, 791, 1041, 300LL * 1024 * 1024, "/test/locked-lang-high.mkv", 1,
               8000, "1920x1080", "H.264", 1200);
    // Lower technical quality, but matches both preferred audio and subtitle.
    insertFile(2, 79, 791, 1042, 100LL * 1024 * 1024, "/test/locked-lang-low.mkv", 1,
               1000, "640x480", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("INSERT INTO settings (name, value) VALUES ('preferredAudioLanguages', 'japanese')"));
    QVERIFY(q.exec("INSERT INTO settings (name, value) VALUES ('preferredSubtitleLanguages', 'english')"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', lang_dub = 'japanese', lang_sub = '' WHERE fid = 1041"));
    QVERIFY(q.exec("UPDATE file SET quality = 'low', lang_dub = 'japanese', lang_sub = 'english' WHERE fid = 1042"));
    QVERIFY(q.exec("INSERT INTO deletion_locks (aid, eid, locked_at) VALUES (79, NULL, 1)"));

    DeletionLockManager lockManager;
    lockManager.reloadCaches();
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate lowButMatching = classifier.classify(2);
    QCOMPARE(lowButMatching.tier, static_cast<int>(DeletionTier::PROTECTED));
    QVERIFY(lowButMatching.locked);

    const DeletionCandidate highButAudioOnly = classifier.classify(1);
    QVERIFY(!highButAudioOnly.locked);
    QVERIFY(highButAudioOnly.tier != static_cast<int>(DeletionTier::PROTECTED));

    QVERIFY(q.exec("DELETE FROM settings WHERE name IN ('preferredAudioLanguages', 'preferredSubtitleLanguages')"));
}

void TestHybridDeletionFactors::testQualityComparisonUsesOrderedQualityRank()
{
    insertAnime(80, 12);
    insertFile(1, 80, 801, 1101, 200LL * 1024 * 1024, "/test/q1-a.mkv", 1);
    insertFile(2, 80, 801, 1102, 200LL * 1024 * 1024, "/test/q1-b.mkv", 1);
    insertFile(3, 80, 802, 1103, 200LL * 1024 * 1024, "/test/q2-a.mkv", 2);
    insertFile(4, 80, 802, 1104, 200LL * 1024 * 1024, "/test/q2-b.mkv", 2);

    QSqlQuery q(QSqlDatabase::database());
    // Lexically "very low" > "medium", but medium is the better quality.
    QVERIFY(q.exec("UPDATE file SET quality = 'medium' WHERE fid = 1101"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very low' WHERE fid = 1102"));
    QVERIFY(q.exec("UPDATE file SET quality = 'low' WHERE fid = 1103"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid = 1104"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate mediumFile = classifier.classify(1);
    QVERIFY(mediumFile.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QVERIFY(mediumFile.replacementLid != 2);

    const DeletionCandidate lowFile = classifier.classify(3);
    QCOMPARE(lowFile.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(lowFile.replacementLid, 4);
    QVERIFY(lowFile.reason.contains("low"));
    QVERIFY(lowFile.reason.contains("very high"));
}

void TestHybridDeletionFactors::testCompositeQualityDuplicateDetected()
{
    insertAnime(86, 12);
    insertFile(1, 86, 861, 1131, 200LL * 1024 * 1024, "/test/composite-high.mkv", 1,
               8000, "1920x1080", "H.264", 1200);
    insertFile(2, 86, 861, 1132, 200LL * 1024 * 1024, "/test/composite-low.mkv", 1,
               2000, "1920x1080", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid IN (1131, 1132)"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate high = classifier.classify(1);
    QVERIFY(high.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));

    const DeletionCandidate low = classifier.classify(2);
    QCOMPARE(low.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(low.replacementLid, 1);
    QVERIFY(low.reason.contains("Video:") || low.reason.contains("video:"));
}

void TestHybridDeletionFactors::testSourceRankBeatsCodecAndBitrate()
{
    insertAnime(88, 12);
    insertFile(1, 88, 881, 1151, 200LL * 1024 * 1024, "/test/source-best.mkv", 1,
               3000, "1920x1080", "H.264", 1200);
    insertFile(2, 88, 881, 1152, 200LL * 1024 * 1024, "/test/source-worse.mkv", 1,
               8000, "1920x1080", "HEVC", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', source = 'Blu-ray' WHERE fid = 1151"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', source = 'www' WHERE fid = 1152"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate bluray = classifier.classify(1);
    QVERIFY(bluray.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));

    const DeletionCandidate web = classifier.classify(2);
    QCOMPARE(web.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(web.replacementLid, 1);
    QVERIFY(web.reason.contains("source"));
    QVERIFY(web.reason.contains("Blu-ray"));
    QVERIFY(web.reason.contains("www"));
}

void TestHybridDeletionFactors::testCodecRankBeatsRawBitrate()
{
    insertAnime(89, 12);
    insertFile(1, 89, 891, 1161, 398255228LL, "/test/codec-hevc.mkv", 1,
               1907, "1920x1080", "HEVC", 1489);
    insertFile(2, 89, 891, 1162, 735157863LL, "/test/codec-avc.mkv", 1,
               3717, "1920x1080", "H264/AVC", 1489);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', source = 'www' WHERE fid IN (1161, 1162)"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate hevc = classifier.classify(1);
    QVERIFY(hevc.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));

    const DeletionCandidate avc = classifier.classify(2);
    QCOMPARE(avc.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(avc.replacementLid, 1);
    QVERIFY(avc.reason.contains("codec"));
    QVERIFY(avc.reason.contains("H264/AVC"));
    QVERIFY(avc.reason.contains("HEVC"));
}

void TestHybridDeletionFactors::testSourceRankOrder()
{
    insertAnime(90, 12);
    const QStringList sources = {
        QStringLiteral("Blu-ray"), QStringLiteral("DVD"),
        QStringLiteral("www"), QStringLiteral("HDTV"),
        QStringLiteral("LD"), QStringLiteral("DTV"),
        QStringLiteral("TV"), QStringLiteral("VHS")
    };
    const int pairCount = sources.size() - 1;
    for (int i = 0; i < pairCount; ++i) {
        const int eid = 901 + i;
        const int fidBase = 1171 + i * 2;
        insertFile(i * 2 + 1, 90, eid, fidBase, 200LL * 1024 * 1024,
                   QString("/test/source-hi-%1.mkv").arg(fidBase), i + 1,
                   4000, "1920x1080", "H.264", 1200);
        insertFile(i * 2 + 2, 90, eid, fidBase + 1, 200LL * 1024 * 1024,
                   QString("/test/source-lo-%1.mkv").arg(fidBase + 1), i + 1,
                   4000, "1920x1080", "H.264", 1200);
    }

    QSqlQuery q(QSqlDatabase::database());
    for (int i = 0; i < pairCount; ++i) {
        const int fidBase = 1171 + i * 2;
        QVERIFY(q.exec(QString("UPDATE file SET quality = 'very high', source = '%1' "
                               "WHERE fid = %2")
                           .arg(sources.at(i)).arg(fidBase)));
        QVERIFY(q.exec(QString("UPDATE file SET quality = 'very high', source = '%1' "
                               "WHERE fid = %2")
                           .arg(sources.at(i + 1)).arg(fidBase + 1)));
    }
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    // Blu-ray > DVD > www > HDTV > LD > DTV > TV > VHS.
    for (int i = 0; i < pairCount; ++i) {
        const DeletionCandidate lower = classifier.classify(i * 2 + 2);
        QCOMPARE(lower.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
        QCOMPARE(lower.replacementLid, i * 2 + 1);
        QVERIFY(lower.reason.contains("source"));
    }
}

void TestHybridDeletionFactors::testUnknownSourceIsNeutral()
{
    insertAnime(91, 12);
    insertFile(1, 91, 911, 1201, 200LL * 1024 * 1024, "/test/source-unknown.mkv", 1,
               8000, "1920x1080", "H.264", 1200);
    insertFile(2, 91, 911, 1202, 200LL * 1024 * 1024, "/test/source-known.mkv", 1,
               2000, "1920x1080", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid IN (1201, 1202)"));
    QVERIFY(q.exec("UPDATE file SET source = 'www' WHERE fid = 1202"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate unknownSource = classifier.classify(1);
    QVERIFY(unknownSource.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));

    const DeletionCandidate knownSource = classifier.classify(2);
    QCOMPARE(knownSource.tier, static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(knownSource.replacementLid, 1);
    QVERIFY(knownSource.reason.contains("video"));
}

void TestHybridDeletionFactors::testIncompleteVideoMetadataNotLowerQualityDuplicate()
{
    insertAnime(87, 12);
    insertFile(1, 87, 871, 1141, 200LL * 1024 * 1024, "/test/composite-incomplete.mkv", 1,
               0, "0x0", "unknown", 0);
    insertFile(2, 87, 871, 1142, 200LL * 1024 * 1024, "/test/composite-complete.mkv", 1,
               8000, "1920x1080", "H.264", 1200);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid IN (1141, 1142)"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0 WHERE lid IN (1, 2)"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate incomplete = classifier.classify(1);
    QVERIFY(incomplete.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QCOMPARE(incomplete.tier, static_cast<int>(DeletionTier::PROTECTED));
}

void TestHybridDeletionFactors::testMissingQualityIsNotLowerQualityDuplicate()
{
    insertAnime(81, 12);
    insertFile(1, 81, 811, 1111, 200LL * 1024 * 1024, "/test/missing-q-a.mkv", 1);
    insertFile(2, 81, 811, 1112, 200LL * 1024 * 1024, "/test/missing-q-b.mkv", 1);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE file SET quality = '' WHERE fid = 1111"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high' WHERE fid = 1112"));
    QVERIFY(q.exec("UPDATE mylist SET viewed = 0"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate missing = classifier.classify(1);
    QVERIFY(missing.tier != static_cast<int>(DeletionTier::LOW_QUALITY_DUPLICATE));
    QVERIFY(missing.replacementLid != 2);
}

void TestHybridDeletionFactors::testCandidateDisplayMetadataUsesTitleFallback()
{
    insertAnime(82, 12);
    insertFile(1, 82, 821, 1121, 1452236190LL, "/test/meta.mkv", 1, 7972,
               "1920x1080", "H264/AVC", 1420);

    QSqlQuery q(QSqlDatabase::database());
    QVERIFY(q.exec("UPDATE anime SET nameromaji = NULL WHERE aid = 82"));
    QVERIFY(q.exec("INSERT INTO anime_titles (aid, type, language, title) "
                   "VALUES (82, 1, 'x-jat', 'Fallback Title')"));
    QVERIFY(q.exec("UPDATE episode SET epno = 'S1', name = 'Season 1 Recap', "
                   "nameromaji = 'Tokubetsu Soushuuhen' WHERE eid = 821"));
    QVERIFY(q.exec("UPDATE file SET quality = 'very high', source = 'www', "
                   "codec_audio = '(HE-)AAC', bitrate_audio = 189 WHERE fid = 1121"));

    DeletionLockManager lockManager;
    FactorWeightLearner learner;
    WatchSessionManager sessionManager;
    HybridDeletionClassifier classifier(lockManager, learner, sessionManager);

    const DeletionCandidate c = classifier.classify(1);
    QCOMPARE(c.animeName, QString("Fallback Title"));
    QCOMPARE(c.episodeLabel, QString("Ep S1 - Season 1 Recap"));
    QCOMPARE(c.quality, QString("very high"));
    QCOMPARE(c.source, QString("www"));
    QCOMPARE(c.resolution, QString("1920x1080"));
    QCOMPARE(c.videoCodec, QString("H264/AVC"));
    QCOMPARE(c.videoBitrate, 7972);
    QCOMPARE(c.audioCodec, QString("(HE-)AAC"));
    QCOMPARE(c.audioBitrate, 189);
    QCOMPARE(c.length, 1420);
}

QTEST_MAIN(TestHybridDeletionFactors)
#include "test_hybrid_deletion_factors.moc"
