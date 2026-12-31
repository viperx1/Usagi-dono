#include <QTest>
#include <QFile>
#include <QDir>
#include <QTemporaryDir>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QCryptographicHash>
#include <QMap>
#include <QVector>
#include "../usagi/src/anidbapi.h"
#include "../usagi/src/torrentmetadata.h"
#include "../usagi/src/torrentmatcher.h"
#include "../usagi/src/hash/filehashsession.h"

namespace {

QByteArray benInt(qint64 value) { return QByteArray("i") + QByteArray::number(value) + 'e'; }
QByteArray benStr(const QByteArray &value) { return QByteArray::number(value.size()) + ':' + value; }
QByteArray benList(const QList<QByteArray> &items)
{
    QByteArray out("l");
    for (const QByteArray &item : items) out += item;
    out += 'e';
    return out;
}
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

QByteArray sha1(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha1);
}

QByteArray sha256(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

QVector<QByteArray> v2Leaves(const QByteArray &data)
{
    QVector<QByteArray> leaves;
    const qint64 block = 16384;
    for (qint64 offset = 0; offset < data.size(); offset += block) {
        leaves.append(sha256(data.mid(static_cast<int>(offset),
                                      static_cast<int>(qMin(block, data.size() - offset)))));
    }
    if (leaves.isEmpty()) leaves.append(sha256(QByteArray()));
    return leaves;
}

QByteArray merkle(const QVector<QByteArray> &input)
{
    int count = 1;
    while (count < input.size()) count <<= 1;
    QVector<QByteArray> level = input;
    while (level.size() < count) level.append(QByteArray(32, '\0'));
    while (level.size() > 1) {
        QVector<QByteArray> next;
        for (int i = 0; i < level.size(); i += 2) next.append(sha256(level.at(i) + level.at(i + 1)));
        level = next;
    }
    return level.first();
}

QByteArray v2Root(const QByteArray &data) { return merkle(v2Leaves(data)); }

QByteArray v2Layer(const QByteArray &data, qint64 pieceLength)
{
    const QVector<QByteArray> leaves = v2Leaves(data);
    const int perPiece = static_cast<int>(pieceLength / 16384);
    const int pieces = static_cast<int>((data.size() + pieceLength - 1) / pieceLength);
    QByteArray layer;
    for (int p = 0; p < pieces; ++p) {
        QVector<QByteArray> group;
        for (int i = 0; i < perPiece; ++i) {
            const int idx = p * perPiece + i;
            group.append(idx < leaves.size() ? leaves.at(idx) : QByteArray(32, '\0'));
        }
        layer += merkle(group);
    }
    return layer;
}

QByteArray v1Pieces(const QByteArray &stream, qint64 pieceLength)
{
    QByteArray pieces;
    for (qint64 offset = 0; offset < stream.size(); offset += pieceLength) {
        pieces += sha1(stream.mid(static_cast<int>(offset),
                                  static_cast<int>(qMin(pieceLength, stream.size() - offset))));
    }
    return pieces;
}

QByteArray buildSingleV1(const QByteArray &data, const QByteArray &name, qint64 pieceLength)
{
    const QByteArray info = benDict({
        {"length", benInt(data.size())},
        {"name", benStr(name)},
        {"piece length", benInt(pieceLength)},
        {"pieces", benStr(v1Pieces(data, pieceLength))}
    });
    return benDict({{"info", info}});
}

QByteArray buildSingleV2(const QByteArray &data, const QByteArray &name, qint64 pieceLength)
{
    const QByteArray root = v2Root(data);
    const QByteArray info = benDict({
        {"length", benInt(data.size())},
        {"meta version", benInt(2)},
        {"name", benStr(name)},
        {"piece length", benInt(pieceLength)},
        {"pieces root", benStr(root)}
    });
    const QByteArray layers = benDict({{root, benStr(v2Layer(data, pieceLength))}});
    return benDict({{"info", info}, {"piece layers", layers}});
}

struct MultiV1Fixture {
    QByteArray torrentBytes;
    qint64 targetOffset = 0;
    QString expectedInfoHash;
};

MultiV1Fixture buildMultiV1(const QByteArray &before, const QByteArray &target,
                            const QByteArray &after, qint64 pieceLength)
{
    QByteArray stream = before + target + after;
    QList<QByteArray> files;
    auto add = [&](const QByteArray &name, qint64 len) {
        files.append(benDict({{"length", benInt(len)},
                              {"path", benList({benStr("pack"), benStr(name)})}}));
    };
    add("before.bin", before.size());
    add("target.bin", target.size());
    add("after.bin", after.size());
    const QByteArray info = benDict({
        {"files", benList(files)},
        {"name", benStr("pack")},
        {"piece length", benInt(pieceLength)},
        {"pieces", benStr(v1Pieces(stream, pieceLength))}
    });
    MultiV1Fixture fixture;
    fixture.torrentBytes = benDict({{"info", info}});
    fixture.targetOffset = before.size();
    fixture.expectedInfoHash = QString::fromLatin1(sha1(info).toHex());
    return fixture;
}

void writeFile(const QString &path, const QByteArray &data)
{
    QFile f(path);
    Q_ASSERT(f.open(QIODevice::WriteOnly));
    f.write(data);
    f.close();
}

} // namespace

class TestTorrentMetadata : public QObject
{
    Q_OBJECT

private slots:
    void cleanup();
    void testBencodeRoundTripAndMalformed();
    void testParseSingleFileV1V2AndHybrid();
    void testMultiFileV1AssumedMatchAndRename();
    void testSinglePassMultiMatchReplacementAndMutation();
    void testDatabaseMigrationAndClear();
};

void TestTorrentMetadata::cleanup()
{
    const QString defaultConn = QSqlDatabase::defaultConnection;
    if (QSqlDatabase::contains(defaultConn)) {
        {
            QSqlDatabase existing = QSqlDatabase::database(defaultConn, false);
            if (existing.isOpen()) existing.close();
        }
        QSqlDatabase::removeDatabase(defaultConn);
    }
}

void TestTorrentMetadata::testBencodeRoundTripAndMalformed()
{
    const QByteArray raw = "d1:ai1e1:bl1:x3:\x01\x02\x03" "ee";
    Bencode::Value value;
    QString error;
    QVERIFY(Bencode::decode(raw, value, &error));
    QVERIFY(value.isDict());
    QCOMPARE(value.value("a").intValue, qint64(1));
    QCOMPARE(value.value("b").list.size(), 2);
    QCOMPARE(value.value("b").list.at(1).bytes, QByteArray("\x01\x02\x03", 3));
    QCOMPARE(Bencode::encode(value), raw);

    QVERIFY(!Bencode::decode("i01e", value, &error));
    QVERIFY(!Bencode::decode("i-0e", value, &error));
    QVERIFY(!Bencode::decode("3:ab", value, &error));
    QVERIFY(!Bencode::decode("d1:ai1e", value, &error));
    QVERIFY(!Bencode::decode("i1ejunk", value, &error));
}

void TestTorrentMetadata::testParseSingleFileV1V2AndHybrid()
{
    const QByteArray data = makeData(100000, 7);
    const qint64 pieceLength = 65536;

    const QByteArray v1 = buildSingleV1(data, "renamed.bin", pieceLength);
    TorrentMetadata md1;
    QString error;
    QVERIFY2(TorrentMetadata::fromBytes(v1, md1, &error), qPrintable(error));
    QVERIFY(md1.hasV1());
    QVERIFY(!md1.hasV2());
    QCOMPARE(md1.metaVersion, 1);
    QCOMPARE(md1.files.size(), 1);
    QCOMPARE(md1.files.first().memberPath, QString());
    QCOMPARE(md1.files.first().length, qint64(data.size()));
    QCOMPARE(md1.infohashV1.size(), 40);
    QVERIFY(!md1.infohashV1.isEmpty());
    QVERIFY(md1.infohashV2.isEmpty());

    const QByteArray v2 = buildSingleV2(data, "renamed.bin", pieceLength);
    TorrentMetadata md2;
    QVERIFY2(TorrentMetadata::fromBytes(v2, md2, &error), qPrintable(error));
    QVERIFY(!md2.hasV1());
    QVERIFY(md2.hasV2());
    QCOMPARE(md2.metaVersion, 2);
    QVERIFY(md2.infohashV1.isEmpty());
    QVERIFY(!md2.infohashV2.isEmpty());
    QCOMPARE(md2.files.first().piecesRoot, v2Root(data));

    const QByteArray root = v2Root(data);
    QByteArray hybridInfo = benDict({
        {"length", benInt(data.size())},
        {"meta version", benInt(2)},
        {"name", benStr("renamed.bin")},
        {"piece length", benInt(pieceLength)},
        {"pieces", benStr(v1Pieces(data, pieceLength))},
        {"pieces root", benStr(root)}
    });
    const QByteArray hybrid = benDict({
        {"info", hybridInfo},
        {"piece layers", benDict({{root, benStr(v2Layer(data, pieceLength))}})}
    });
    TorrentMetadata md3;
    QVERIFY2(TorrentMetadata::fromBytes(hybrid, md3, &error), qPrintable(error));
    QVERIFY(md3.hasV1());
    QVERIFY(md3.hasV2());

    QVERIFY(!TorrentMetadata::fromBytes("d4:infod1:ae", md1, &error));
    QVERIFY(!TorrentMetadata::fromBytes("d4:infod12:piece lengthi0eee", md1, &error));
}

void TestTorrentMetadata::testMultiFileV1AssumedMatchAndRename()
{
    cleanup();
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());
    AniDBApi api("test", 1);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    QVERIFY(QDir(dir.path()).mkpath("pack"));

    const QByteArray before = makeData(100000, 1);
    const QByteArray target = makeData(700123, 2);
    const QByteArray after = makeData(100000, 3);
    const qint64 pieceLength = 262144;
    const MultiV1Fixture fixture = buildMultiV1(before, target, after, pieceLength);

    const QString torrentPath = dir.path() + "/pack.torrent";
    writeFile(torrentPath, fixture.torrentBytes);
    const QString localPath = dir.path() + "/renamed_completely.bin";
    writeFile(localPath, target);
    QVERIFY(QSqlQuery(db).exec(
        "INSERT INTO local_files (path, filename, status) VALUES ('" +
        QString(localPath).replace("'", "''") + "', 'renamed.bin', 0)"));

    TorrentMatcher matcher(&api);
    matcher.setTorrentSearchPaths({dir.path()});
    const TorrentHashPlan plan = matcher.resolveHashPlan(localPath, target.size());
    QVERIFY(!plan.isEmpty());
    const FileHashSessionResult result = FileHashSession::run(localPath, plan);
    QCOMPARE(result.status, 1);
    const QList<TorrentMatchInfo> matches = matcher.evaluateAndStore(
        localPath, target.size(), result.torrent, nullptr);
    QCOMPARE(matches.size(), 1);
    QCOMPARE(matches.first().matchStatus, 3);
    QCOMPARE(matches.first().memberPath, QString("pack/target.bin"));
    QCOMPARE(matches.first().memberOffset, fixture.targetOffset);
    QCOMPARE(matches.first().infohashV1, fixture.expectedInfoHash);
    QCOMPARE(matches.first().infohashV2, QString());
    QCOMPARE(api.getLocalFileTorrentMatches(localPath).size(), 1);
    QVERIFY(!result.torrent.v1BoundaryPieces.isEmpty());

    writeFile(dir.path() + "/pack/before.bin", before);
    writeFile(dir.path() + "/pack/target.bin", target);
    writeFile(dir.path() + "/pack/after.bin", after);
    const QList<TorrentMatchInfo> exactMatches = matcher.evaluateAndStore(
        localPath, target.size(), result.torrent, nullptr);
    QCOMPARE(exactMatches.size(), 1);
    QCOMPARE(exactMatches.first().matchStatus, 1);
    QCOMPARE(api.getLocalFileTorrentMatches(localPath).first().matchStatus, 1);
}

void TestTorrentMetadata::testSinglePassMultiMatchReplacementAndMutation()
{
    cleanup();
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());
    AniDBApi api("test", 1);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QByteArray target = makeData(300000, 9);
    const qint64 pieceLength = 65536;
    const QString localPath = dir.path() + "/random_name.bin";
    writeFile(localPath, target);
    const QString torrentA = dir.path() + "/a.torrent";
    const QString torrentB = dir.path() + "/b.torrent";
    writeFile(torrentA, buildSingleV2(target, "a.bin", pieceLength));
    writeFile(torrentB, buildSingleV1(target, "b.bin", pieceLength));
    QVERIFY(QSqlQuery(db).exec(
        "INSERT INTO local_files (path, filename, status) VALUES ('" +
        QString(localPath).replace("'", "''") + "', 'random.bin', 0)"));

    TorrentMatcher matcher(&api);
    matcher.setTorrentSearchPaths({dir.path()});
    const TorrentHashPlan plan = matcher.resolveHashPlan(localPath, target.size());
    const FileHashSessionResult result = FileHashSession::run(localPath, plan);
    QCOMPARE(result.status, 1);

    const QList<TorrentMatchInfo> matches = matcher.evaluateAndStore(
        localPath, target.size(), result.torrent, nullptr);
    QCOMPARE(matches.size(), 2);
    QCOMPARE(matches.at(0).torrentPath, torrentA);
    QCOMPARE(matches.at(0).matchStatus, 2);
    QCOMPARE(matches.at(1).torrentPath, torrentB);
    QCOMPARE(matches.at(1).matchStatus, 1);
    QCOMPARE(api.getLocalFileTorrentMatches(localPath).size(), 2);

    QVERIFY(QFile::remove(torrentB));
    const QList<TorrentMatchInfo> replaced = matcher.evaluateAndStore(
        localPath, target.size(), result.torrent, nullptr);
    QCOMPARE(replaced.size(), 1);
    QCOMPARE(api.getLocalFileTorrentMatches(localPath).size(), 1);

    QByteArray mutated = target;
    mutated[12345] = static_cast<char>(mutated.at(12345) ^ 0xff);
    writeFile(localPath, mutated);
    const TorrentHashPlan mutatedPlan = matcher.resolveHashPlan(localPath, mutated.size());
    const FileHashSessionResult mutatedResult = FileHashSession::run(localPath, mutatedPlan);
    QCOMPARE(mutatedResult.status, 1);
    const QList<TorrentMatchInfo> noMatches = matcher.evaluateAndStore(
        localPath, mutated.size(), mutatedResult.torrent, nullptr);
    QVERIFY(noMatches.isEmpty());
    QVERIFY(api.getLocalFileTorrentMatches(localPath).isEmpty());
}

void TestTorrentMetadata::testDatabaseMigrationAndClear()
{
    cleanup();
    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());
    AniDBApi api("test", 1);

    QSqlQuery q(db);
    QVERIFY(q.exec("SELECT name FROM sqlite_master WHERE type='table' AND name='local_file_torrents'"));
    QVERIFY(q.next());
    QVERIFY(q.exec("SELECT name FROM sqlite_master WHERE type='index' AND name='idx_local_file_torrents_local_file_id'"));
    QVERIFY(q.next());
    QVERIFY(q.exec("SELECT name FROM sqlite_master WHERE type='trigger' AND name='trg_local_files_delete_torrents'"));
    QVERIFY(q.next());

    const QString path = "/tmp/library/file.mkv";
    QVERIFY(QSqlQuery(db).exec("INSERT INTO local_files (path, filename, status) VALUES ('/tmp/library/file.mkv', 'file.mkv', 1)"));
    TorrentMatchInfo m;
    m.torrentPath = "/tmp/library/a.torrent";
    m.memberPath = "target.bin";
    m.memberOffset = 123456;
    m.matchStatus = 2;
    m.torrentBlob = QByteArray("torrent-bytes");
    m.matchedAt = 42;
    api.replaceLocalFileTorrentMatches(path, {m});
    QCOMPARE(api.getLocalFileTorrentMatches(path).size(), 1);
    api.clearLocalFileTorrentMatches(path);
    QVERIFY(api.getLocalFileTorrentMatches(path).isEmpty());
    QVERIFY(QSqlQuery(db).exec("DELETE FROM local_files WHERE path = '/tmp/library/file.mkv'"));
}

QTEST_MAIN(TestTorrentMetadata)
#include "test_torrent_metadata.moc"
