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

QByteArray benInt(qint64 value)
{
    return QByteArray("i") + QByteArray::number(value) + 'e';
}

QByteArray benStr(const QByteArray &value)
{
    return QByteArray::number(value.size()) + ':' + value;
}

QByteArray benList(const QList<QByteArray> &items)
{
    QByteArray out("l");
    for (const QByteArray &item : items) {
        out += item;
    }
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

QByteArray merkleRoot(const QVector<QByteArray> &inputLeaves)
{
    int count = 1;
    while (count < inputLeaves.size()) {
        count <<= 1;
    }
    if (inputLeaves.isEmpty()) {
        count = 1;
    }
    QVector<QByteArray> level;
    level.reserve(count);
    for (const QByteArray &leaf : inputLeaves) {
        level.append(leaf);
    }
    while (level.size() < count) {
        level.append(QByteArray(32, '\0'));
    }
    while (level.size() > 1) {
        QVector<QByteArray> next;
        next.reserve(level.size() / 2);
        for (int i = 0; i < level.size(); i += 2) {
            next.append(sha256(level.at(i) + level.at(i + 1)));
        }
        level = next;
    }
    return level.first();
}

QVector<QByteArray> v2LeafHashes(const QByteArray &data)
{
    QVector<QByteArray> leaves;
    const qint64 blockSize = 16384;
    for (qint64 offset = 0; offset < data.size(); offset += blockSize) {
        leaves.append(sha256(data.mid(static_cast<int>(offset),
                                      static_cast<int>(qMin(blockSize, data.size() - offset)))));
    }
    if (leaves.isEmpty()) {
        leaves.append(sha256(QByteArray()));
    }
    return leaves;
}

QByteArray v2Root(const QByteArray &data)
{
    return merkleRoot(v2LeafHashes(data));
}

QByteArray v2PieceLayer(const QByteArray &data, qint64 pieceLength)
{
    const QVector<QByteArray> leaves = v2LeafHashes(data);
    int leavesPerPiece = 1;
    qint64 p = 16384;
    while (p < pieceLength) {
        p <<= 1;
        leavesPerPiece <<= 1;
    }
    const int pieceCount = static_cast<int>((data.size() + pieceLength - 1) / pieceLength);
    QByteArray layer;
    for (int piece = 0; piece < pieceCount; ++piece) {
        QVector<QByteArray> pieceLeaves;
        const int start = piece * leavesPerPiece;
        for (int i = 0; i < leavesPerPiece; ++i) {
            const int index = start + i;
            pieceLeaves.append(index < leaves.size() ? leaves.at(index) : QByteArray(32, '\0'));
        }
        layer += merkleRoot(pieceLeaves);
    }
    return layer;
}

QString hex(const QByteArray &bytes)
{
    return QString::fromLatin1(bytes.toHex());
}

QString computeEd2kIndependent(const QString &path)
{
    ed2k hasher;
    if (hasher.ed2khash(path) != 1) {
        return QString();
    }
    return QString::fromStdString(hasher.HexDigest());
}

struct Counters {
    int openCount = 0;
    qint64 bytesRead = 0;
};

class CountingDevice : public QIODevice
{
public:
    CountingDevice(const QString &path, Counters *counters)
        : m_file(path), m_counters(counters)
    {
    }

    bool open(OpenMode mode) override
    {
        if (!m_file.open(mode)) {
            return false;
        }
        return QIODevice::open(mode);
    }

    void close() override
    {
        m_file.close();
        QIODevice::close();
    }

    bool isSequential() const override { return true; }
    qint64 size() const override { return m_file.size(); }
    qint64 bytesAvailable() const override { return m_file.bytesAvailable() + QIODevice::bytesAvailable(); }

protected:
    qint64 readData(char *data, qint64 maxSize) override
    {
        const qint64 n = m_file.read(data, maxSize);
        if (n > 0) {
            m_counters->bytesRead += n;
        }
        return n;
    }

    qint64 writeData(const char *, qint64) override { return -1; }

private:
    QFile m_file;
    Counters *m_counters;
};

class CountingFileSource : public HashFileSource
{
public:
    QIODevice *open(const QString &path, QString *error) override
    {
        ++counters.openCount;
        auto *device = new CountingDevice(path, &counters);
        if (!device->open(QIODevice::ReadOnly)) {
            if (error) {
                *error = device->errorString();
            }
            delete device;
            return nullptr;
        }
        return device;
    }

    Counters counters;
};

} // namespace

class TestTorrentHashingSinglePass : public QObject
{
    Q_OBJECT

private slots:
    void cleanup();
    void testSinglePassHashingOutputsEd2kAndTorrentWithOffset();
};

void TestTorrentHashingSinglePass::cleanup()
{
    const QString defaultConn = QSqlDatabase::defaultConnection;
    if (QSqlDatabase::contains(defaultConn)) {
        {
            QSqlDatabase existing = QSqlDatabase::database(defaultConn, false);
            if (existing.isOpen()) {
                existing.close();
            }
        }
        QSqlDatabase::removeDatabase(defaultConn);
    }
}

void TestTorrentHashingSinglePass::testSinglePassHashingOutputsEd2kAndTorrentWithOffset()
{
    qputenv("USAGI_TEST_MODE", "1");
    cleanup();

    QSqlDatabase db = QSqlDatabase::addDatabase("QSQLITE");
    db.setDatabaseName(":memory:");
    QVERIFY(db.open());
    AniDBApi api("test", 1);

    QTemporaryDir tempDir;
    QVERIFY(tempDir.isValid());
    QVERIFY(QDir(tempDir.path()).mkpath("collection"));

    const QByteArray before = makeData(20000, 1);
    const QByteArray target = makeData(700123, 2);
    const QByteArray after = makeData(30000, 3);
    const qint64 pieceLength = 262144;

    const qint64 pad1 = pieceLength - (before.size() % pieceLength);
    const qint64 pad2 = pieceLength - (target.size() % pieceLength);
    const qint64 pad3 = pieceLength - (after.size() % pieceLength);

    const QString targetPath = tempDir.path() + "/collection/target.bin";
    QFile targetFile(targetPath);
    QVERIFY(targetFile.open(QIODevice::WriteOnly));
    QCOMPARE(targetFile.write(target), qint64(target.size()));
    targetFile.close();

    QByteArray stream;
    stream.reserve(static_cast<int>(before.size() + pad1 + target.size() + pad2 + after.size() + pad3));
    stream += before;
    stream += QByteArray(static_cast<int>(pad1), '\0');
    stream += target;
    stream += QByteArray(static_cast<int>(pad2), '\0');
    stream += after;
    stream += QByteArray(static_cast<int>(pad3), '\0');

    QByteArray v1Pieces;
    for (qint64 offset = 0; offset < stream.size(); offset += pieceLength) {
        v1Pieces += sha1(stream.mid(static_cast<int>(offset),
                                    static_cast<int>(qMin(pieceLength, stream.size() - offset))));
    }

    const QByteArray beforeRoot = v2Root(before);
    const QByteArray targetRoot = v2Root(target);
    const QByteArray afterRoot = v2Root(after);

    QList<QByteArray> v1Files;
    auto addFile = [&](const QByteArray &name, qint64 length) {
        v1Files.append(benDict({{"length", benInt(length)},
                                {"path", benList({benStr("collection"), benStr(name)})}}));
    };
    auto addPad = [&](qint64 length) {
        v1Files.append(benDict({{"attr", benStr("p")},
                                {"length", benInt(length)},
                                {"path", benList({benStr(".pad"), benStr(QByteArray::number(length))})}}));
    };
    addFile("before.bin", before.size());
    addPad(pad1);
    addFile("target.bin", target.size());
    addPad(pad2);
    addFile("after.bin", after.size());
    addPad(pad3);

    auto leaf = [&](qint64 length, const QByteArray &root) {
        return benDict({{"", benDict({{"length", benInt(length)},
                                      {"pieces root", benStr(root)}})}});
    };
    const QByteArray collectionTree = benDict({
        {"after.bin", leaf(after.size(), afterRoot)},
        {"before.bin", leaf(before.size(), beforeRoot)},
        {"target.bin", leaf(target.size(), targetRoot)}
    });
    const QByteArray fileTree = benDict({{"collection", collectionTree}});

    const QByteArray info = benDict({
        {"file tree", fileTree},
        {"files", benList(v1Files)},
        {"meta version", benInt(2)},
        {"name", benStr("collection")},
        {"piece length", benInt(pieceLength)},
        {"pieces", benStr(v1Pieces)}
    });

    const QByteArray pieceLayers = benDict({
        {afterRoot, benStr(v2PieceLayer(after, pieceLength))},
        {beforeRoot, benStr(v2PieceLayer(before, pieceLength))},
        {targetRoot, benStr(v2PieceLayer(target, pieceLength))}
    });
    const QByteArray torrentBytes = benDict({
        {"info", info},
        {"piece layers", pieceLayers}
    });

    const QString torrentPath = tempDir.path() + "/collection.torrent";
    QFile torrentFile(torrentPath);
    QVERIFY(torrentFile.open(QIODevice::WriteOnly));
    QCOMPARE(torrentFile.write(torrentBytes), qint64(torrentBytes.size()));
    torrentFile.close();

    const QString expectedInfoHashV1 = hex(sha1(info));
    const QString expectedInfoHashV2 = hex(sha256(info));
    const qint64 expectedOffset = before.size() + pad1;

    QVERIFY(QSqlQuery(db).exec(
        "INSERT INTO local_files (path, filename, status) VALUES ('" +
        QString(targetPath).replace("'", "''") + "', 'target.bin', 0)"));

    TorrentMatcher matcher(&api);
    matcher.setTorrentSearchPaths({tempDir.path()});

    const TorrentHashPlan plan = matcher.resolveHashPlan(targetPath, target.size());
    QVERIFY(!plan.isEmpty());

    CountingFileSource source;
    const FileHashSessionResult result = FileHashSession::run(targetPath, plan, &source);
    QCOMPARE(result.status, 1);
    QCOMPARE(source.counters.openCount, 1);
    QCOMPARE(source.counters.bytesRead, qint64(target.size()));
    QCOMPARE(result.ed2kHash, computeEd2kIndependent(targetPath));
    QCOMPARE(hex(result.torrent.v2Root), hex(targetRoot));
    QVERIFY(result.torrent.v1Pieces.size() > 0);

    api.batchUpdateLocalFileHashesWithSizes({qMakePair(targetPath, result.ed2kHash)},
                                            {{targetPath, target.size()}}, 1);
    const QList<TorrentMatchInfo> evaluated = matcher.evaluateAndStore(
        targetPath, target.size(), result.torrent, &source);
    QCOMPARE(source.counters.openCount, 1);
    QCOMPARE(source.counters.bytesRead, qint64(target.size()));
    QCOMPARE(evaluated.size(), 1);

    const QList<TorrentMatchInfo> stored = api.getLocalFileTorrentMatches(targetPath);
    QCOMPARE(stored.size(), 1);
    const TorrentMatchInfo &match = stored.first();
    QCOMPARE(match.torrentPath, torrentPath);
    QCOMPARE(match.torrentBlob, torrentBytes);
    QCOMPARE(match.memberPath, QString("collection/target.bin"));
    QCOMPARE(match.memberOffset, expectedOffset);
    QCOMPARE(match.infohashV1, expectedInfoHashV1);
    QCOMPARE(match.infohashV2, expectedInfoHashV2);
    QCOMPARE(match.matchStatus, 2);
}

QTEST_MAIN(TestTorrentHashingSinglePass)
#include "test_torrent_hashing_single_pass.moc"
