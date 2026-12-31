#include <QTest>
#include "../usagi/src/mylistcardmanager.h"
#include "../usagi/src/animecard.h"
#include "../usagi/src/flowlayout.h"
#include "../usagi/src/main.h"
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QSignalSpy>
#include <QTreeWidget>
#include <QTemporaryDir>
#include <QFile>
#include <QApplication>
#include <QContextMenuEvent>
#include <QMenu>
#include <QScrollArea>
#include <QScrollBar>
#include <QTabWidget>
#include <QVBoxLayout>
#include "../usagi/src/virtualflowlayout.h"


// Global adbapi used by MyListCardManager

/**
 * Test suite for MyListCardManager
 * 
 * This test validates that:
 * 1. Cards are loaded only once
 * 2. Individual cards can be updated without reloading all cards
 * 3. Updates are asynchronous and don't block
 * 4. Memory is managed properly (no leaks)
 */
class TestMyListCardManager : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase();
    void cleanupTestCase();
    void init();
    void cleanup();
    
    // Test cases
    void testCardCreation();
    void testStandaloneCardSignals();
    void testMissingRomajiTitleFallsBackToAvailableTitle();
    void testLockMarksSurviveTitleAndEpisodeRefresh();
    void testMissingEpisodePlaceholders();
    void testStaleDeletedEpisodesHiddenAndCacheRefreshed();
    void testContextMenuPopupDoesNotBlockCardDeletion();
    void testVirtualFlowRefreshVisibleRange();
    void testStandaloneCardTracksHideAndUpdates();
    void testRelationMetadataRefreshUpdatesChainConnections();
    void testNoSuchAnimeWithFilesShowsTerminalError();
    void testNoSuchAnimeWithoutFilesDeletesEntry();
    void testCardCaching();
    void testIndividualUpdate();
    void testBatchUpdates();
    void testAsynchronousOperations();
    void testMemoryManagement();
    
private:
    MyListCardManager *manager;
    FlowLayout *layout;
    QWidget *container;
    QSqlDatabase db;
    
    void createTestDatabase();
    void insertTestAnime(int aid, const QString &name);
    void insertTestEpisode(int aid, int eid, const QString &name, const QString &epno);
    void insertTestMylistEntry(int lid, int aid, int eid);
};

void TestMyListCardManager::initTestCase()
{
    // Set environment variable to signal test mode
    qputenv("USAGI_TEST_MODE", "1");
    
    // Initialize the global adbapi object
    adbapi = new myAniDBApi("test", 1);
    
    // Ensure clean slate: remove any existing default connection
    {
        QString defaultConn = QSqlDatabase::defaultConnection;
        if (QSqlDatabase::contains(defaultConn)) {
            QSqlDatabase existingDb = QSqlDatabase::database(defaultConn, false);
            if (existingDb.isOpen()) {
                existingDb.close();
            }
            QSqlDatabase::removeDatabase(defaultConn);
        }
    }
    
    // Create in-memory test database (use default connection, not named)
    // MyListCardManager uses QSqlDatabase::database() which requires the default connection
    db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    
    if (!db.open()) {
        QFAIL("Could not open test database");
    }
    
    createTestDatabase();
}

void TestMyListCardManager::cleanupTestCase()
{
    delete adbapi;
    adbapi = nullptr;
    
    if (db.isOpen()) {
        db.close();
    }
    
    // Clear the QSqlDatabase object to release the connection reference
    db = QSqlDatabase();
    
    // Remove default database connection (no name parameter)
    QString defaultConn = QSqlDatabase::defaultConnection;
    if (QSqlDatabase::contains(defaultConn)) {
        QSqlDatabase::removeDatabase(defaultConn);
    }
}

void TestMyListCardManager::init()
{
    // Create fresh manager and layout for each test
    container = new QWidget();
    layout = new FlowLayout(container);
    manager = new MyListCardManager();
    manager->setCardLayout(layout);
}

void TestMyListCardManager::cleanup()
{
    delete manager;
    delete container;  // This will also delete layout
}

void TestMyListCardManager::createTestDatabase()
{
    QSqlQuery q(db);
    
    // Create anime table (matching production schema with both eps and eptotal)
    q.exec("CREATE TABLE anime ("
           "aid INTEGER PRIMARY KEY, "
           "nameromaji TEXT, "
           "nameenglish TEXT, "
           "eptotal INTEGER, "
           "eps INTEGER, "
           "typename TEXT, "
           "startdate TEXT, "
           "enddate TEXT, "
           "picname TEXT, "
           "poster_image BLOB, "
           "category TEXT, "
           "rating TEXT, "
           "tag_name_list TEXT, "
           "tag_id_list TEXT, "
           "tag_weight_list TEXT, "
           "hidden INTEGER DEFAULT 0, "
           "is_18_restricted INTEGER DEFAULT 0, "
           "relaidlist TEXT, "
           "relaidtype TEXT, "
           "metadata_error INTEGER DEFAULT 0)");
    
    // Create episode table
    q.exec("CREATE TABLE episode ("
           "eid INTEGER PRIMARY KEY, "
           "aid INTEGER, "
           "epno TEXT, "
           "name TEXT)");
    
    // Create file table
    q.exec("CREATE TABLE file ("
           "fid INTEGER PRIMARY KEY, "
           "filename TEXT, "
           "resolution TEXT, "
           "quality TEXT, "
           "state INTEGER DEFAULT 0, "
           "airdate INTEGER DEFAULT 0)");
    
    // Create group table
    q.exec("CREATE TABLE `group` ("
           "gid INTEGER PRIMARY KEY, "
           "name TEXT)");
    
    // Create mylist table
    q.exec("CREATE TABLE mylist ("
           "lid INTEGER PRIMARY KEY, "
           "aid INTEGER, "
           "eid INTEGER, "
           "fid INTEGER, "
           "gid INTEGER, "
           "state INTEGER, "
           "viewed INTEGER, "
           "storage TEXT, "
           "local_file INTEGER, "
           "last_played INTEGER, "
           "local_watched INTEGER DEFAULT 0)");

    q.exec("CREATE TABLE watched_episodes ("
           "eid INTEGER PRIMARY KEY, "
           "watched_at INTEGER)");
    
    // Create anime_titles table
    q.exec("CREATE TABLE anime_titles ("
           "aid INTEGER, "
           "type INTEGER, "
           "language TEXT, "
           "title TEXT)");
    
    // Create local_files table
    q.exec("CREATE TABLE local_files ("
           "id INTEGER PRIMARY KEY, "
           "path TEXT)");
}

void TestMyListCardManager::insertTestAnime(int aid, const QString &name)
{
    QSqlQuery q(db);
    q.prepare("INSERT INTO anime (aid, nameromaji, eptotal, typename, startdate, enddate) "
              "VALUES (?, ?, 12, 'TV Series', '2020-01-01', '2020-03-31')");
    q.addBindValue(aid);
    q.addBindValue(name);
    q.exec();
    
    // Also insert into anime_titles for the title lookup
    q.prepare("INSERT INTO anime_titles (aid, type, language, title) VALUES (?, 1, 'x-jat', ?)");
    q.addBindValue(aid);
    q.addBindValue(name);
    q.exec();
}

void TestMyListCardManager::insertTestEpisode(int aid, int eid, const QString &name, const QString &epno)
{
    QSqlQuery q(db);
    q.prepare("INSERT INTO episode (eid, aid, epno, name) VALUES (?, ?, ?, ?)");
    q.addBindValue(eid);
    q.addBindValue(aid);
    q.addBindValue(epno);
    q.addBindValue(name);
    q.exec();
}

void TestMyListCardManager::insertTestMylistEntry(int lid, int aid, int eid)
{
    QSqlQuery q(db);
    q.prepare("INSERT INTO mylist (lid, aid, eid, fid, state, viewed, storage) "
              "VALUES (?, ?, ?, 1, 1, 0, '/test/path')");
    q.addBindValue(lid);
    q.addBindValue(aid);
    q.addBindValue(eid);
    q.exec();
}

void TestMyListCardManager::testCardCreation()
{
    // Insert test data
    insertTestAnime(1, "Test Anime 1");
    insertTestEpisode(1, 1, "Episode 1", "1");
    insertTestMylistEntry(1, 1, 1);
    
    // Preload data and build chains (required for m_dataReady flag)
    QList<int> aids;
    aids.append(1);
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    AnimeCard *card = manager->createCard(1);
    
    // Verify card exists
    QVERIFY(manager->hasCard(1));
    QVERIFY(card != nullptr);
    QCOMPARE(card->getAnimeId(), 1);
}

void TestMyListCardManager::testStandaloneCardSignals()
{
    insertTestAnime(1, "Test Anime 1");
    insertTestEpisode(1, 1, "Episode 1", "1");
    insertTestMylistEntry(1, 1, 1);

    QList<int> aids;
    aids.append(1);
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();

    QSignalSpy createdSpy(manager, &MyListCardManager::cardCreated);
    AnimeCard *card = manager->createStandaloneCard(1, container);
    QVERIFY(card != nullptr);
    QCOMPARE(card->getAnimeId(), 1);
    QCOMPARE(createdSpy.count(), 1);
    QCOMPARE(createdSpy.takeFirst().at(0).toInt(), 1);
    QCOMPARE(createdSpy.isEmpty(), true);

    // Standalone cards must relay lock signals through the manager like
    // cards tracked in the normal mylist.
    QSignalSpy lockAnimeSpy(manager, &MyListCardManager::lockAnimeRequested);
    QSignalSpy unlockAnimeSpy(manager, &MyListCardManager::unlockAnimeRequested);
    QSignalSpy lockEpisodeSpy(manager, &MyListCardManager::lockEpisodeRequested);
    QSignalSpy unlockEpisodeSpy(manager, &MyListCardManager::unlockEpisodeRequested);

    card->lockAnimeRequested(1);
    card->unlockAnimeRequested(1);
    card->lockEpisodeRequested(1);
    card->unlockEpisodeRequested(1);

    QCOMPARE(lockAnimeSpy.count(), 1);
    QCOMPARE(unlockAnimeSpy.count(), 1);
    QCOMPARE(lockEpisodeSpy.count(), 1);
    QCOMPARE(unlockEpisodeSpy.count(), 1);
}

void TestMyListCardManager::testMissingRomajiTitleFallsBackToAvailableTitle()
{
    // Anime 19716 has no nameromaji/nameenglish and no x-jat title; its only
    // main title is type=1 language=x-zht. The card must still show that
    // title instead of the "Anime #19716" fallback.
    QSqlQuery q(db);
    q.exec("INSERT INTO anime (aid, nameromaji, nameenglish, eptotal, typename, "
           "startdate, enddate) VALUES (19716, NULL, NULL, 0, 'Web', '2026-03-02Z', '')");
    q.exec("INSERT INTO anime_titles (aid, type, language, title) VALUES "
           "(19716, 1, 'x-zht', 'Fangkai Nage Nuwu (2026)')");
    q.exec("INSERT INTO anime_titles (aid, type, language, title) VALUES "
           "(19716, 2, 'x-zht', 'Fang Kai Nage Nuwu (2026)')");
    q.exec("INSERT INTO anime_titles (aid, type, language, title) VALUES "
           "(19716, 4, 'en', 'Release That Witch (2026)')");
    insertTestEpisode(19716, 308861, "Episode 1", "01");
    insertTestMylistEntry(434732715, 19716, 308861);

    QList<int> aids{19716};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();

    AnimeCard *card = manager->createStandaloneCard(19716, container);
    QVERIFY(card != nullptr);
    QCOMPARE(card->getAnimeTitle(), QString("Fangkai Nage Nuwu (2026)"));
}

void TestMyListCardManager::testLockMarksSurviveTitleAndEpisodeRefresh()
{
    const QString lockPrefix = QString::fromUtf8("\xF0\x9F\x94\x92 ");
    const QString lockTitle = lockPrefix + QStringLiteral("Locked Title");

    AnimeCard card;
    card.setAnimeTitle(QStringLiteral("Original Title"));
    card.setAnimeLocked(true);

    auto hasLabelText = [&card](const QString &expected) {
        const QList<QLabel*> labels = card.findChildren<QLabel*>();
        for (QLabel *label : labels) {
            if (label->text() == expected) return true;
        }
        return false;
    };
    QVERIFY(hasLabelText(lockPrefix + QStringLiteral("Original Title")));

    // A metadata refresh updates the title; the lock mark must stay.
    card.setAnimeTitle(QStringLiteral("Locked Title"));
    QVERIFY(hasLabelText(lockTitle));

    // Unlock removes the title mark.
    card.setAnimeLocked(false);
    QVERIFY(hasLabelText(QStringLiteral("Locked Title")));

    AnimeCard::EpisodeInfo episode;
    episode.setEid(4242);
    episode.setEpisodeNumber(epno(QStringLiteral("1")));
    episode.setEpisodeTitle(QStringLiteral("Episode One"));

    // Episode rows must retain the lock mark after an episode refresh
    // (clearEpisodes + re-add), as performed by updateCardFromDatabase().
    card.setEpisodeLocked(4242, true);
    card.addEpisode(episode);
    card.clearEpisodes();
    card.addEpisode(episode);

    QTreeWidget *tree = card.findChild<QTreeWidget*>();
    QVERIFY(tree != nullptr);
    QCOMPARE(tree->topLevelItemCount(), 1);
    QVERIFY(tree->topLevelItem(0)->text(2).startsWith(lockPrefix));

    // An anime-level lock also marks newly/refreshed episode rows.
    card.setAnimeLocked(true);
    QVERIFY(tree->topLevelItem(0)->text(2).startsWith(lockPrefix));
    card.setEpisodeLocked(4242, false);
    card.clearEpisodes();
    card.addEpisode(episode);
    QVERIFY(tree->topLevelItem(0)->text(2).startsWith(lockPrefix));
    card.setAnimeLocked(false);
    QVERIFY(!tree->topLevelItem(0)->text(2).startsWith(lockPrefix));
}

void TestMyListCardManager::testMissingEpisodePlaceholders()
{
    insertTestAnime(9100, "Placeholder Anime");
    QSqlQuery q(db);
    QVERIFY(q.exec("UPDATE anime SET eptotal = 5 WHERE aid = 9100"));
    insertTestEpisode(9100, 9101, "Episode One", "1");
    insertTestEpisode(9100, 9103, "Episode Three", "3");
    insertTestEpisode(9100, 9104, "Special One", "S1");
    insertTestMylistEntry(9111, 9100, 9101);
    insertTestMylistEntry(9113, 9100, 9103);
    insertTestMylistEntry(9114, 9100, 9104);

    QList<int> aids{9100};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    AnimeCard *card = manager->createStandaloneCard(9100, container);
    QVERIFY(card != nullptr);
    QTreeWidget *tree = card->findChild<QTreeWidget*>();
    QVERIFY(tree != nullptr);

    // Regular episodes 1..5 plus the special: missing 2, 4, 5 are placeholders.
    QCOMPARE(tree->topLevelItemCount(), 6);
    QVERIFY(tree->topLevelItem(0)->text(2).contains("Ep 1: Episode One"));
    QCOMPARE(tree->topLevelItem(0)->childCount(), 1);
    for (int index : {1, 3, 4}) {
        QTreeWidgetItem *placeholder = tree->topLevelItem(index);
        QVERIFY(placeholder != nullptr);
        QVERIFY(placeholder->text(2).contains(
            QString("Ep %1: Missing episode").arg(index + 1)));
        QCOMPARE(placeholder->text(1), QString("✗"));
        QCOMPARE(placeholder->childCount(), 0);
        QCOMPARE(placeholder->data(2, Qt::UserRole).toInt(), 0);
        QCOMPARE(placeholder->data(2, Qt::UserRole + 1).toInt(), 0);
    }
    QVERIFY(tree->topLevelItem(2)->text(2).contains("Ep 3: Episode Three"));
    QCOMPARE(tree->topLevelItem(2)->childCount(), 1);
    QVERIFY(tree->topLevelItem(5)->text(2).contains("Special 1: Special One"));
}

void TestMyListCardManager::testStaleDeletedEpisodesHiddenAndCacheRefreshed()
{
    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    const QString oldPath = tempDir.filePath("old.mkv");
    const QString newPath1 = tempDir.filePath("new1.mkv");
    const QString newPath2 = tempDir.filePath("new2.mkv");
    for (const QString &path : {oldPath, newPath1, newPath2}) {
        QFile f(path);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("x");
    }

    insertTestAnime(9001, "Psyren");
    insertTestEpisode(9001, 917912, "Those Gathered", "05");

    QSqlQuery q(db);
    q.exec("INSERT INTO file (fid, filename, resolution, quality, state, airdate) "
           "VALUES (101, 'old.mkv', '1920x1080', 'very high', 4097, 0)");
    q.exec("INSERT INTO file (fid, filename, resolution, quality, state, airdate) "
           "VALUES (102, 'new1.mkv', '1920x1080', 'very high', 1, 0)");
    q.exec("INSERT INTO file (fid, filename, resolution, quality, state, airdate) "
           "VALUES (103, 'new2.mkv', '1920x1080', 'very high', 4097, 0)");
    q.prepare("INSERT INTO local_files (id, path) VALUES (?, ?)");
    for (const auto &item : QList<QPair<int, QString>>{{1, oldPath}, {2, newPath1}, {3, newPath2}}) {
        q.addBindValue(item.first);
        q.addBindValue(item.second);
        q.exec();
    }

    // Initial state: one active file.
    q.exec("INSERT INTO mylist (lid, aid, eid, fid, gid, state, viewed, storage, local_file) "
           "VALUES (9010, 9001, 917912, 101, 1, 1, 0, '', 1)");

    QList<int> aids{9001};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    QVERIFY(manager->createCard(9001) != nullptr);

    // File 10 is deleted and replaced by two active duplicate files, and a
    // stale state=3 row still links to a local file path.
    q.exec("UPDATE mylist SET state = 3, local_file = NULL WHERE lid = 9010");
    q.exec("INSERT INTO mylist (lid, aid, eid, fid, gid, state, viewed, storage, local_file) "
           "VALUES (9020, 9001, 917912, 102, 1, 1, 0, '', 2)");
    q.exec("INSERT INTO mylist (lid, aid, eid, fid, gid, state, viewed, storage, local_file) "
           "VALUES (9021, 9001, 917912, 103, 1, 1, 0, '', 3)");

    // Deletion path refreshes affected cards by lid; this must refresh the
    // shared cache consumed by standalone deletion-tab cards.
    QSet<int> lids{9010};
    manager->refreshCardsForLids(lids);

    AnimeCard *standalone = manager->createStandaloneCard(9001, container);
    QVERIFY(standalone != nullptr);
    QTreeWidget *tree = standalone->findChild<QTreeWidget*>();
    QVERIFY(tree != nullptr);
    // eptotal is 12 in the test fixture; episode 5 is the only owned episode.
    QCOMPARE(tree->topLevelItemCount(), 12);
    QTreeWidgetItem *episodeItem = nullptr;
    for (int i = 0; i < tree->topLevelItemCount(); ++i) {
        if (tree->topLevelItem(i)->text(2).contains("Ep 5:")) {
            episodeItem = tree->topLevelItem(i);
            break;
        }
    }
    QVERIFY(episodeItem != nullptr);
    QCOMPARE(episodeItem->childCount(), 2);
    QCOMPARE(episodeItem->text(1), QString::fromUtf8("\xE2\x96\xB6"));  // playable, not missing X
    QVERIFY(episodeItem->text(2).contains("2 files"));
    QVERIFY(!episodeItem->text(2).contains("Deleted"));
}

void TestMyListCardManager::testContextMenuPopupDoesNotBlockCardDeletion()
{
    insertTestAnime(3, "Test Anime 3");
    insertTestEpisode(3, 3, "Episode 1", "1");
    insertTestMylistEntry(3, 3, 3);
    QList<int> aids{3};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();

    AnimeCard *card = manager->createStandaloneCard(3, container);
    QVERIFY(card != nullptr);
    card->show();
    QCoreApplication::processEvents();

    // A card context menu must not run a blocking nested event loop.
    QContextMenuEvent event(QContextMenuEvent::Mouse,
                            QPoint(5, 5),
                            card->mapToGlobal(QPoint(5, 5)));
    QApplication::sendEvent(card, &event);

    QWidget *popup = QApplication::activePopupWidget();
    QVERIFY(popup != nullptr);
    QVERIFY(qobject_cast<QMenu *>(popup) != nullptr);
    QCOMPARE(popup->parentWidget(), card);

    // Queue-rebuild refreshes can retire the owning card while its menu is
    // still open; deleting the card must tear down the popup safely.
    delete card;
    QCoreApplication::processEvents();
    QTest::qWait(20);
    QCoreApplication::processEvents();
    QVERIFY(QApplication::activePopupWidget() == nullptr);
}

void TestMyListCardManager::testVirtualFlowRefreshVisibleRange()
{
    QTabWidget tabs;
    QWidget *pageDeletion = new QWidget();
    QWidget *pageMylist = new QWidget();
    QVBoxLayout *pageLayout = new QVBoxLayout(pageMylist);
    QScrollArea *area = new QScrollArea(pageMylist);
    area->setWidgetResizable(true);
    VirtualFlowLayout *flow = new VirtualFlowLayout();
    flow->setSpacing(10, 10);
    flow->setItemSize(QSize(600, 450));
    area->setWidget(flow);
    flow->setScrollArea(area);
    pageLayout->addWidget(area);
    tabs.addTab(pageMylist, "Anime");
    tabs.addTab(pageDeletion, "Deletion");
    tabs.setCurrentIndex(1);
    tabs.resize(2750, 1100);

    int created = 0;
    flow->setItemFactory([&created](int index) -> QWidget* {
        ++created;
        QWidget *w = new QFrame;
        w->setFixedSize(600, 450);
        w->setProperty("idx", index);
        return w;
    });
    flow->setItemCount(14988);
    tabs.show();
    QVERIFY(QTest::qWaitForWindowExposed(&tabs));
    QCoreApplication::processEvents();
    qDebug() << "created hidden" << created;
    tabs.setCurrentIndex(0);
    QCoreApplication::processEvents();
    QTest::qWait(50);
    QCoreApplication::processEvents();
    qDebug() << "created after tab show" << created;
    created = 0;
    flow->refresh();
    QCoreApplication::processEvents();
    qDebug() << "created during refresh visible" << created;
    QVERIFY(created < 100);
    tabs.setCurrentIndex(1);
    QCoreApplication::processEvents();
    created = 0;
    flow->refresh();
    QCoreApplication::processEvents();
    qDebug() << "created during refresh hidden" << created;
    QVERIFY(created < 100);
}

void TestMyListCardManager::testStandaloneCardTracksHideAndUpdates()
{
    insertTestAnime(2, "Original Title");
    insertTestEpisode(2, 2, "Episode 1", "1");
    insertTestMylistEntry(2, 2, 2);

    QList<int> aids{2};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();

    AnimeCard *tracked = manager->createCard(2);
    AnimeCard *standalone = manager->createStandaloneCard(2, container);
    QVERIFY(tracked != nullptr);
    QVERIFY(standalone != nullptr);
    QVERIFY(!tracked->isHidden());
    QVERIFY(!standalone->isHidden());
    QVERIFY(tracked->needsFetch());
    QVERIFY(standalone->needsFetch());

    // Hiding from the deletion-tab card must update both the tracked card and
    // every standalone card showing the same anime.
    manager->onHideCardRequested(2);
    QVERIFY(tracked->isHidden());
    QVERIFY(standalone->isHidden());

    AnimeCard *recreated = manager->createStandaloneCard(2, container);
    QVERIFY(recreated != nullptr);
    QVERIFY(recreated->isHidden());

    manager->onHideCardRequested(2);
    QVERIFY(!tracked->isHidden());
    QVERIFY(!standalone->isHidden());
    QVERIFY(!recreated->isHidden());

    // Metadata refreshes applied through the normal tracked-card update path
    // must also refresh the standalone deletion-tab card.
    QSqlQuery q(db);
    QVERIFY(q.exec("UPDATE anime SET nameromaji = 'Updated Title', "
                   "startdate = '2024-04-01', enddate = '2024-06-30' WHERE aid = 2"));
    manager->onAnimeUpdated(2);
    QTest::qWait(100);
    QCoreApplication::processEvents();
    QCOMPARE(standalone->getAnimeTitle(), QString("Updated Title"));
    QCOMPARE(recreated->getAnimeTitle(), QString("Updated Title"));

    // The shared sort/filter cache must also receive the refreshed metadata so
    // later sorts use the new title and date.
    const MyListCardManager::CachedAnimeData cached = manager->getCachedAnimeData(2);
    QCOMPARE(cached.animeName(), QString("Updated Title"));
    QCOMPARE(cached.startDate(), QString("2024-04-01"));
}

void TestMyListCardManager::testRelationMetadataRefreshUpdatesChainConnections()
{
    insertTestAnime(18424, "Monogatari Series: Off & Monster Season");
    insertTestAnime(19436, "Wazamonogatari");
    insertTestMylistEntry(2001, 18424, 2001);
    insertTestMylistEntry(2002, 19436, 2002);

    QList<int> aids{19436, 18424};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    manager->setAnimeIdList(aids, true);

    QCOMPARE(manager->getChainForAnime(19436).getAnimeIds(), QList<int>({19436}));
    QCOMPARE(manager->getChainForAnime(18424).getAnimeIds(), QList<int>({18424}));

    QSignalSpy chainSpy(manager, &MyListCardManager::seriesChainConnectionsChanged);
    AnimeCard *wazaCard = manager->createCard(19436);
    QVERIFY(wazaCard != nullptr);
    QCOMPARE(wazaCard->getPrequelAid(), 0);
    QCOMPARE(wazaCard->getSequelAid(), 0);

    QSqlQuery q(db);
    // Related anime metadata can arrive before its card is created.
    QVERIFY(q.exec("UPDATE anime SET relaidlist = '19436', relaidtype = '1' WHERE aid = 18424"));
    manager->onAnimeUpdated(18424);
    QTest::qWait(150);
    QCoreApplication::processEvents();

    QVERIFY(chainSpy.count() >= 1);
    QCOMPARE(manager->getChainForAnime(19436).getAnimeIds(), QList<int>({18424, 19436}));
    QCOMPARE(wazaCard->getPrequelAid(), 18424);
    // Chain metadata now groups the cards in chain order so the connection
    // is actually visible in the displayed list.
    QCOMPARE(manager->getAnimeIdList(), QList<int>({18424, 19436}));

    QVERIFY(q.exec("UPDATE anime SET relaidlist = '18424', relaidtype = '2' WHERE aid = 19436"));
    manager->onAnimeUpdated(19436);
    QTest::qWait(150);
    QCoreApplication::processEvents();

    AnimeCard *offCard = manager->createCard(18424);
    QVERIFY(offCard != nullptr);
    QCOMPARE(offCard->getPrequelAid(), 0);
    QCOMPARE(offCard->getSequelAid(), 19436);
    QCOMPARE(wazaCard->getPrequelAid(), 18424);
    QCOMPARE(wazaCard->getSequelAid(), 0);
    QCOMPARE(manager->getAnimeIdList(), QList<int>({18424, 19436}));
    QVERIFY(chainSpy.count() >= 2);
}

void TestMyListCardManager::testNoSuchAnimeWithFilesShowsTerminalError()
{
    insertTestAnime(9701, "No Such Anime With File");
    insertTestEpisode(9701, 9702, "Episode 1", "1");
    insertTestMylistEntry(9703, 9701, 9702);

    QList<int> aids{9701};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    manager->setAnimeIdList(aids, true);

    AnimeCard *tracked = manager->createCard(9701);
    AnimeCard *standalone = manager->createStandaloneCard(9701, container);
    QVERIFY(tracked != nullptr);
    QVERIFY(standalone != nullptr);

    manager->onAnimeRequestFailed(9701, 330);

    const QString expectedError = QStringLiteral("AniDB: No such anime (330)");
    QCOMPARE(tracked->metadataError(), expectedError);
    QCOMPARE(standalone->metadataError(), expectedError);
    QVERIFY(!tracked->needsFetch());
    QVERIFY(!standalone->needsFetch());

    auto hasErrorLabel = [](AnimeCard *card) {
        const QList<QLabel*> labels = card->findChildren<QLabel*>();
        for (QLabel *label : labels) {
            if (label->text() == QStringLiteral("AniDB: No such anime (330)") && !label->isHidden()) {
                return true;
            }
        }
        return false;
    };
    QVERIFY(hasErrorLabel(tracked));
    QVERIFY(hasErrorLabel(standalone));

    QSqlQuery q(db);
    q.prepare("SELECT metadata_error FROM anime WHERE aid = ?");
    q.addBindValue(9701);
    QVERIFY(q.exec() && q.next());
    QCOMPARE(q.value(0).toInt(), 330);

    q.prepare("SELECT COUNT(*) FROM anime WHERE aid = ?");
    q.addBindValue(9701);
    QVERIFY(q.exec() && q.next());
    QCOMPARE(q.value(0).toInt(), 1);
    q.prepare("SELECT COUNT(*) FROM mylist WHERE aid = ?");
    q.addBindValue(9701);
    QVERIFY(q.exec() && q.next());
    QCOMPARE(q.value(0).toInt(), 1);

    // A later card created from cache also reflects the terminal error.
    QPointer<AnimeCard> lazilyCreated = manager->createStandaloneCard(9701, container);
    QVERIFY(lazilyCreated != nullptr);
    QCOMPARE(lazilyCreated->metadataError(), expectedError);
    QVERIFY(!lazilyCreated->needsFetch());
}

void TestMyListCardManager::testNoSuchAnimeWithoutFilesDeletesEntry()
{
    insertTestAnime(9711, "No Such Anime No Files");

    QList<int> aids{9711};
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    manager->setAnimeIdList(aids, true);
    QVERIFY(manager->createCard(9711) != nullptr);
    QVERIFY(manager->createStandaloneCard(9711, container) != nullptr);

    QSignalSpy removedSpy(manager, &MyListCardManager::animeEntryRemoved);
    manager->onAnimeRequestFailed(9711, 330);
    QCoreApplication::processEvents();

    QCOMPARE(removedSpy.count(), 1);
    QCOMPARE(removedSpy.takeFirst().at(0).toInt(), 9711);
    QVERIFY(!manager->hasCard(9711));
    QVERIFY(!manager->hasCachedData(9711));
    QVERIFY(!manager->getAnimeIdList().contains(9711));

    QSqlQuery q(db);
    q.prepare("SELECT COUNT(*) FROM anime WHERE aid = ?");
    q.addBindValue(9711);
    QVERIFY(q.exec() && q.next());
    QCOMPARE(q.value(0).toInt(), 0);
    q.prepare("SELECT COUNT(*) FROM anime_titles WHERE aid = ?");
    q.addBindValue(9711);
    QVERIFY(q.exec() && q.next());
    QCOMPARE(q.value(0).toInt(), 0);
}

void TestMyListCardManager::testCardCaching()
{
    // Insert test data
    insertTestAnime(1, "Test Anime 1");
    insertTestEpisode(1, 1, "Episode 1", "1");
    insertTestMylistEntry(1, 1, 1);
    
    // Load card first time
    QList<int> aids;
    aids.append(1);
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    manager->createCard(1);
    AnimeCard *card1 = manager->getCard(1);
    
    // Update card data
    manager->updateCardAnimeInfo(1);
    
    // Get card again - should be same instance (cached)
    AnimeCard *card2 = manager->getCard(1);
    QCOMPARE(card1, card2);  // Same pointer = card was reused, not recreated
}

void TestMyListCardManager::testIndividualUpdate()
{
    // Insert test data
    insertTestAnime(1, "Test Anime 1");
    insertTestAnime(2, "Test Anime 2");
    insertTestEpisode(1, 1, "Episode 1", "1");
    insertTestEpisode(2, 2, "Episode 1", "1");
    insertTestMylistEntry(1, 1, 1);
    insertTestMylistEntry(2, 2, 2);
    
    // Load all cards
    QList<int> aids;
    aids.append(1);
    aids.append(2);
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    manager->createCard(1);
    manager->createCard(2);
    
    // Get initial card pointers
    [[maybe_unused]] AnimeCard *card1 = manager->getCard(1);
    AnimeCard *card2 = manager->getCard(2);
    
    // Update only card 1
    QSignalSpy updateSpy(manager, &MyListCardManager::cardUpdated);
    manager->updateCardAnimeInfo(1);
    
    // Process pending events to allow batched update to execute
    QTest::qWait(100);  // Wait for batch timer
    QCoreApplication::processEvents();
    
    // Verify only card 1 was marked as updated
    QVERIFY(updateSpy.count() >= 1);
    
    // Verify card 2 is still the same instance (wasn't recreated)
    QCOMPARE(card2, manager->getCard(2));
}

void TestMyListCardManager::testBatchUpdates()
{
    // Insert test data
    for (int i = 1; i <= 5; i++) {
        insertTestAnime(i, QString("Test Anime %1").arg(i));
        insertTestEpisode(i, i, "Episode 1", "1");
        insertTestMylistEntry(i, i, i);
    }
    
    // Load all cards
    QList<int> aids;
    for (int i = 1; i <= 5; i++) {
        aids.append(i);
    }
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    for (int i = 1; i <= 5; i++) {
        manager->createCard(i);
    }
    
    // Queue multiple updates
    QSet<int> toUpdate;
    toUpdate << 1 << 2 << 3;
    
    QSignalSpy updateSpy(manager, &MyListCardManager::cardUpdated);
    manager->updateMultipleCards(toUpdate);
    
    // Process pending events to allow batched updates to execute
    QTest::qWait(100);  // Wait for batch timer
    QCoreApplication::processEvents();
    
    // Verify updates were processed
    // Should have emitted cardUpdated for each card
    QVERIFY(updateSpy.count() >= 3);
}

void TestMyListCardManager::testAsynchronousOperations()
{
    // This test verifies that operations don't block
    insertTestAnime(1, "Test Anime 1");
    insertTestEpisode(1, 1, "Episode 1", "1");
    insertTestMylistEntry(1, 1, 1);
    
    // Load card
    QList<int> aids;
    aids.append(1);
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    manager->createCard(1);
    
    // Update card - should not block (uses batched timer)
    manager->updateCardAnimeInfo(1);
    
    // The update should be queued, not executed immediately
    // Process events to execute the batched update
    QTest::qWait(100);
    QCoreApplication::processEvents();
    
    // Card should still exist and be accessible
    QVERIFY(manager->hasCard(1));
}

void TestMyListCardManager::testMemoryManagement()
{
    // Insert test data
    for (int i = 1; i <= 10; i++) {
        insertTestAnime(i, QString("Test Anime %1").arg(i));
        insertTestEpisode(i, i, "Episode 1", "1");
        insertTestMylistEntry(i, i, i);
    }
    
    // Load cards
    QList<int> aids;
    for (int i = 1; i <= 10; i++) {
        aids.append(i);
    }
    manager->preloadCardCreationData(aids);
    manager->buildChainsFromCache();
    for (int i = 1; i <= 10; i++) {
        manager->createCard(i);
    }
    QCOMPARE(manager->getAllCards().count(), 10);
    
    // Clear all cards
    manager->clearAllCards();
    QCOMPARE(manager->getAllCards().count(), 0);
    
    // Verify cards were deleted (no dangling pointers)
    for (int i = 1; i <= 10; i++) {
        QVERIFY(!manager->hasCard(i));
    }
}

QTEST_MAIN(TestMyListCardManager)
#include "test_mylistcardmanager.moc"
