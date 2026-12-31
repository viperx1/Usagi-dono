#include <QTest>
#include <QFile>
#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QCryptographicHash>
#include <QMap>
#include <QTableWidget>
#include "../usagi/src/anidbapi.h"
#include "../usagi/src/hashercoordinator.h"
#include "../usagi/src/hasherthreadpool.h"
#include "test_hashes_stub.h"

extern HasherThreadPool *hasherThreadPool;

namespace {

QByteArray benInt(qint64 value) { return QByteArray("i") + QByteArray::number(value) + 'e'; }
QByteArray benStr(const QByteArray &value) { return QByteArray::number(value.size()) + ':' + value; }
QByteArray benDict(const QMap<QByteArray, QByteArray> &items)
{
    QByteArray out("d");
    for (auto it = items.constBegin(); it != items.constEnd(); ++it) {
        out += benStr(it.key());
        out += it.value();
    }
    out += 'e';
    return out;
}

QByteArray makeData(qint64 size, int seed)
{
    QByteArray out;
    out.resize(static_cast<int>(size));
    quint32 state = static_cast<quint32>(seed * 2654435761u + 17u);
    for (qint64 i = 0; i < size; ++i) {
        state = state * 1664525u + 1013904223u;
        out[static_cast<int>(i)] = static_cast<char>((state >> 24) & 0xff);
    }
    return out;
}

QByteArray v1Torrent(const QByteArray &data, const QByteArray &name, qint64 pieceLength)
{
    QByteArray pieces;
    for (qint64 offset = 0; offset < data.size(); offset += pieceLength) {
        pieces += QCryptographicHash::hash(
            data.mid(static_cast<int>(offset),
                     static_cast<int>(qMin(pieceLength, data.size() - offset))),
            QCryptographicHash::Sha1);
    }
    const QByteArray info = benDict({
        {"length", benInt(data.size())},
        {"name", benStr(name)},
        {"piece length", benInt(pieceLength)},
        {"pieces", benStr(pieces)}
    });
    return benDict({{"info", info}});
}

void writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    Q_ASSERT(file.open(QIODevice::WriteOnly));
    file.write(data);
    file.close();
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QByteArray();
    }
    return file.readAll();
}

} // namespace

class TestTorrentHasherIntegration : public QObject
{
    Q_OBJECT

private slots:
    void cleanup();
    void testCoordinatorHashesAndStoresTorrentMatchAsync();
};

void TestTorrentHasherIntegration::cleanup()
{
    if (hasherThreadPool) {
        hasherThreadPool->stop();
        hasherThreadPool->wait();
        delete hasherThreadPool;
        hasherThreadPool = nullptr;
    }
    const QString defaultConn = QSqlDatabase::defaultConnection;
    if (QSqlDatabase::contains(defaultConn)) {
        {
            QSqlDatabase existing = QSqlDatabase::database(defaultConn, false);
            if (existing.isOpen()) existing.close();
        }
        QSqlDatabase::removeDatabase(defaultConn);
    }
}

void TestTorrentHasherIntegration::testCoordinatorHashesAndStoresTorrentMatchAsync()
{
    qputenv("USAGI_TEST_MODE", "1");

    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());
    AniDBApi api("test", 1);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray data = makeData(300000, 4);
    const QString localPath = dir.path() + "/completely_renamed.mkv";
    const QString torrentPath = dir.path() + "/release.torrent";
    writeFile(localPath, data);
    writeFile(torrentPath, v1Torrent(data, "original.mkv", 65536));
    QVERIFY(QSqlQuery(db).exec(
        "INSERT INTO local_files (path, filename, status) VALUES ('" +
        QString(localPath).replace("'", "''") + "', 'completely_renamed.mkv', 0)"));

    api.setTorrentSearchPaths({dir.path()});
    hasherThreadPool = new HasherThreadPool(1, this);
    auto *coordinator = new HasherCoordinator(&api);
    coordinator->hashesInsertRow(QFileInfo(localPath), Qt::Unchecked);
    coordinator->startHashing();

    QList<TorrentMatchInfo> matches;
    for (int i = 0; i < 200 && matches.isEmpty(); ++i) {
        QTest::qWait(50);
        matches = api.getLocalFileTorrentMatches(localPath);
    }
    QCOMPARE(matches.size(), 1);
    QCOMPARE(matches.first().torrentPath, torrentPath);
    QCOMPARE(matches.first().matchStatus, 1);
    QCOMPARE(matches.first().torrentBlob, readFile(torrentPath));
    QVERIFY(coordinator->getHashesTable()->item(0, 0)->toolTip().contains("exact v1"));

    delete coordinator;
}

QTEST_MAIN(TestTorrentHasherIntegration)
#include "test_torrent_hasher_integration.moc"
