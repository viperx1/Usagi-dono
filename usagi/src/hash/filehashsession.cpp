#include "filehashsession.h"
#include "md4.h"
#include <QFile>
#include <QFileInfo>
#include <QCryptographicHash>
#include <cstring>
#include <memory>
#include <vector>
#include <algorithm>

namespace {

constexpr qint64 V2_BLOCK_SIZE = 16384;
constexpr int ED2K_PART_SIZE = 102400;

class SessionMd4 : public MD4
{
public:
    using Context = MD4_CTX;

    void init(Context *context) { Init(context); }
    void update(Context *context, unsigned char *input, unsigned int length)
    {
        Update(context, input, length);
    }
    void finalDigest(unsigned char *digest, Context *context) { Final(digest, context); }
};

QByteArray sha256Bytes(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

class MerkleState
{
public:
    explicit MerkleState(qint64 fileSize)
    {
        qint64 actualLeaves = (fileSize + V2_BLOCK_SIZE - 1) / V2_BLOCK_SIZE;
        if (actualLeaves < 1) {
            actualLeaves = 1;
        }
        m_targetLeaves = 1;
        m_levels = 0;
        while (m_targetLeaves < actualLeaves) {
            m_targetLeaves <<= 1;
            ++m_levels;
        }
        m_stack.resize(m_levels);
    }

    void feedLeaf(const QByteArray &leaf)
    {
        if (m_fed >= m_targetLeaves) {
            return;
        }
        QByteArray carry = leaf;
        for (int level = 0; level < m_levels; ++level) {
            if (m_stack[level].isEmpty()) {
                m_stack[level] = carry;
                ++m_fed;
                return;
            }
            carry = sha256Bytes(m_stack[level] + carry);
            m_stack[level].clear();
        }
        m_root = carry;
        m_rootReady = true;
        ++m_fed;
    }

    void finish()
    {
        const QByteArray zero(32, '\0');
        while (m_fed < m_targetLeaves) {
            feedLeaf(zero);
        }
    }

    QByteArray root() const { return m_root; }

private:
    int m_targetLeaves = 1;
    int m_levels = 0;
    int m_fed = 0;
    bool m_rootReady = false;
    QByteArray m_root;
    std::vector<QByteArray> m_stack;
};

class PieceLayerState
{
public:
    explicit PieceLayerState(qint64 pieceLength)
    {
        qint64 leavesPerPiece = pieceLength / V2_BLOCK_SIZE;
        if (leavesPerPiece < 1) {
            leavesPerPiece = 1;
        }
        m_leavesPerPiece = static_cast<int>(leavesPerPiece);
        int k = 0;
        qint64 v = 1;
        while (v < leavesPerPiece) {
            v <<= 1;
            ++k;
        }
        m_valid = (v == leavesPerPiece);
        m_k = k;
        m_stack.resize(k);
    }

    bool isValid() const { return m_valid; }

    void feedActualLeaf(const QByteArray &leaf)
    {
        if (!m_valid) {
            return;
        }
        pushLeaf(leaf);
        ++m_inPiece;
        if (m_inPiece == m_leavesPerPiece) {
            m_inPiece = 0;
        }
    }

    void finish()
    {
        if (!m_valid || m_inPiece == 0) {
            return;
        }
        const QByteArray zero(32, '\0');
        while (m_inPiece != 0 && m_inPiece < m_leavesPerPiece) {
            pushLeaf(zero);
            ++m_inPiece;
            if (m_inPiece == m_leavesPerPiece) {
                m_inPiece = 0;
            }
        }
    }

    QByteArray layer() const { return m_layer; }

private:
    void pushLeaf(const QByteArray &leaf)
    {
        QByteArray carry = leaf;
        for (int level = 0; level < m_k; ++level) {
            if (m_stack[level].isEmpty()) {
                m_stack[level] = carry;
                return;
            }
            carry = sha256Bytes(m_stack[level] + carry);
            m_stack[level].clear();
        }
        m_layer += carry;
    }

    int m_leavesPerPiece = 1;
    int m_k = 0;
    bool m_valid = false;
    int m_inPiece = 0;
    QByteArray m_layer;
    std::vector<QByteArray> m_stack;
};

class V1State
{
public:
    explicit V1State(const TorrentV1Schedule &schedule)
        : m_pieceLength(schedule.pieceLength), m_tasks(schedule.pieces),
          m_hash(QCryptographicHash::Sha1)
    {
    }

    void feed(const char *data, qint64 chunkStart, qint64 chunkLength,
              TorrentHashResult &result)
    {
        const qint64 chunkEnd = chunkStart + chunkLength;
        while (m_taskIndex < m_tasks.size()) {
            const TorrentV1PieceTask &task = m_tasks.at(m_taskIndex);
            if (task.length <= 0) {
                ++m_taskIndex;
                m_filled = 0;
                continue;
            }
            const qint64 taskStart = task.relativeStart;
            const qint64 taskEnd = taskStart + task.length;
            if (taskEnd <= chunkStart) {
                ++m_taskIndex;
                m_filled = 0;
                continue;
            }
            if (taskStart >= chunkEnd) {
                break;
            }
            const qint64 overlapStart = std::max(chunkStart, taskStart);
            const qint64 overlapEnd = std::min(chunkEnd, taskEnd);
            if (overlapStart < overlapEnd) {
                if (m_filled == 0) {
                    m_hash.reset();
                }
                m_hash.addData(QByteArrayView(data + (overlapStart - chunkStart),
                                              static_cast<qsizetype>(overlapEnd - overlapStart)));
                m_filled += overlapEnd - overlapStart;
                if (m_filled == task.length) {
                    result.v1Pieces.insert(
                        TorrentHashResult::v1PieceKey(m_pieceLength, task.pieceRelativeStart),
                        m_hash.result());
                    m_filled = 0;
                    ++m_taskIndex;
                    continue;
                }
            }
            if (overlapEnd >= taskEnd) {
                // Should only happen for zero-length tasks, handled above.
                ++m_taskIndex;
                m_filled = 0;
                continue;
            }
            break;
        }
    }

private:
    qint64 m_pieceLength = 0;
    QList<TorrentV1PieceTask> m_tasks;
    int m_taskIndex = 0;
    qint64 m_filled = 0;
    QCryptographicHash m_hash;
};

class BoundaryState
{
public:
    BoundaryState(qint64 pieceLength, const TorrentV1PieceTask &task)
        : m_pieceLength(pieceLength),
          m_start(task.relativeStart),
          m_length(task.length),
          m_pieceRelativeStart(task.pieceRelativeStart)
    {
    }

    void feed(const char *data, qint64 chunkStart, qint64 chunkLength)
    {
        const qint64 chunkEnd = chunkStart + chunkLength;
        const qint64 start = m_start;
        const qint64 end = m_start + m_length;
        const qint64 overlapStart = std::max(chunkStart, start);
        const qint64 overlapEnd = std::min(chunkEnd, end);
        if (overlapStart < overlapEnd) {
            m_data.append(data + (overlapStart - chunkStart),
                          static_cast<qsizetype>(overlapEnd - overlapStart));
        }
    }

    void finish(TorrentHashResult &result)
    {
        if (m_data.size() == m_length) {
            result.v1BoundaryPieces.insert(
                TorrentHashResult::v1PieceKey(m_pieceLength, m_pieceRelativeStart),
                m_data);
        }
    }

private:
    qint64 m_pieceLength = 0;
    qint64 m_start = 0;
    qint64 m_length = 0;
    qint64 m_pieceRelativeStart = 0;
    QByteArray m_data;
};

class V2State
{
public:
    explicit V2State(const TorrentV2Schedule &schedule, qint64 fileSize)
        : m_pieceLength(schedule.pieceLength),
          m_needRoot(schedule.needRoot),
          m_needLayer(schedule.needLayer),
          m_root(fileSize),
          m_layer(schedule.pieceLength)
    {
    }

    void feedLeaf(const QByteArray &leaf)
    {
        if (m_needRoot) {
            m_root.feedLeaf(leaf);
        }
        if (m_needLayer && m_layer.isValid()) {
            m_layer.feedActualLeaf(leaf);
        }
    }

    void finish(TorrentHashResult &result)
    {
        if (m_needRoot) {
            m_root.finish();
            result.v2Root = m_root.root();
        }
        if (m_needLayer && m_layer.isValid()) {
            m_layer.finish();
            result.v2PieceLayers.insert(m_pieceLength, m_layer.layer());
        }
    }

private:
    qint64 m_pieceLength = 0;
    bool m_needRoot = true;
    bool m_needLayer = true;
    MerkleState m_root;
    PieceLayerState m_layer;
};

class TorrentHashAccumulator
{
public:
    TorrentHashAccumulator(const TorrentHashPlan &plan, qint64 expectedSize)
        : m_expectedSize(expectedSize)
    {
        for (const TorrentV1Schedule &schedule : plan.v1Schedules) {
            if (!schedule.pieces.isEmpty()) {
                m_v1.push_back(std::make_unique<V1State>(schedule));
            }
            for (const TorrentV1PieceTask &task : schedule.boundaryPieces) {
                if (task.length > 0) {
                    m_boundaries.push_back(
                        std::make_unique<BoundaryState>(schedule.pieceLength, task));
                }
            }
        }
        for (const TorrentV2Schedule &schedule : plan.v2Schedules) {
            m_v2.append(V2State(schedule, expectedSize));
        }
    }

    void feed(const char *data, qint64 length, qint64 filePosition)
    {
        if (length <= 0) {
            return;
        }
        for (auto &state : m_v1) {
            state->feed(data, filePosition, length, m_result);
        }
        for (auto &state : m_boundaries) {
            state->feed(data, filePosition, length);
        }
        m_bytesFed += length;

        if (m_v2.isEmpty()) {
            return;
        }
        m_leafCarry.append(data, static_cast<qsizetype>(length));
        while (m_leafCarry.size() >= V2_BLOCK_SIZE) {
            const QByteArray block = m_leafCarry.left(static_cast<int>(V2_BLOCK_SIZE));
            m_leafCarry.remove(0, static_cast<int>(V2_BLOCK_SIZE));
            feedLeaf(sha256Bytes(block));
        }
    }

    TorrentHashResult finish()
    {
        for (auto &state : m_boundaries) {
            state->finish(m_result);
        }
        if (!m_v2.isEmpty()) {
            if (!m_leafCarry.isEmpty()) {
                feedLeaf(sha256Bytes(m_leafCarry));
                m_leafCarry.clear();
            } else if (m_bytesFed == 0) {
                feedLeaf(sha256Bytes(QByteArray()));
            }
            for (V2State &state : m_v2) {
                state.finish(m_result);
            }
        }
        return m_result;
    }

private:
    void feedLeaf(const QByteArray &leaf)
    {
        for (V2State &state : m_v2) {
            state.feedLeaf(leaf);
        }
    }

    qint64 m_expectedSize = 0;
    qint64 m_bytesFed = 0;
    std::vector<std::unique_ptr<V1State>> m_v1;
    std::vector<std::unique_ptr<BoundaryState>> m_boundaries;
    QVector<V2State> m_v2;
    QByteArray m_leafCarry;
    TorrentHashResult m_result;
};

QString bytesToHex(const unsigned char *bytes, int count)
{
    static const char hexDigits[] = "0123456789abcdef";
    QByteArray out;
    out.resize(count * 2);
    for (int i = 0; i < count; ++i) {
        out[i * 2] = hexDigits[(bytes[i] >> 4) & 0x0f];
        out[i * 2 + 1] = hexDigits[bytes[i] & 0x0f];
    }
    return QString::fromLatin1(out);
}

} // namespace

QIODevice *DefaultHashFileSource::open(const QString &path, QString *error)
{
    auto *file = new QFile(path);
    if (!file->open(QIODevice::ReadOnly)) {
        if (error) {
            *error = file->errorString();
        }
        delete file;
        return nullptr;
    }
    return file;
}

FileHashSessionResult FileHashSession::run(const QString &filePath,
                                           const TorrentHashPlan &plan,
                                           HashFileSource *source,
                                           const std::function<bool()> &stopRequested,
                                           const ProgressCallback &progress)
{
    FileHashSessionResult result;
    result.filePath = QFileInfo(filePath).absoluteFilePath();
    result.fileName = QFileInfo(filePath).fileName();

    bool deleteSource = false;
    HashFileSource *effectiveSource = source;
    if (!effectiveSource) {
        effectiveSource = new DefaultHashFileSource();
        deleteSource = true;
    }

    QString openError;
    QIODevice *device = effectiveSource->open(filePath, &openError);
    if (deleteSource) {
        delete effectiveSource;
    }
    if (!device) {
        result.status = 2;
        return result;
    }

    const qint64 fileSize = device->size();
    result.fileSize = fileSize;

    SessionMd4 md4;
    SessionMd4::Context context1;
    SessionMd4::Context context2;
    unsigned char digest1[16];
    unsigned char digest2[16];
    unsigned char digest[16];
    int b = 0;
    int block = 0;
    md4.init(&context1);
    md4.init(&context2);
    memset(digest, 0, sizeof(digest));

    auto updatePart = [&](unsigned char *input, unsigned int inputLen) {
        md4.update(&context1, input, inputLen);
        ++b;
        if (b == 95) {
            md4.finalDigest(digest1, &context1);
            md4.update(&context2, digest1, 16);
            md4.init(&context1);
            b = 0;
            ++block;
        }
    };

    auto finalizeEd2k = [&]() {
        if (block == 0) {
            md4.finalDigest(digest1, &context1);
            memcpy(digest, digest1, 16);
        } else if (b == 0) {
            md4.finalDigest(digest2, &context2);
            memcpy(digest, digest2, 16);
        } else {
            md4.finalDigest(digest1, &context1);
            md4.update(&context2, digest1, 16);
            md4.finalDigest(digest2, &context2);
            memcpy(digest, digest2, 16);
        }
    };

    TorrentHashAccumulator accumulator(plan, fileSize);
    QByteArray buffer(ED2K_PART_SIZE, '\0');
    qint64 totalRead = 0;
    qint64 partsDone = 0;
    qint64 totalParts = (fileSize + ED2K_PART_SIZE - 1) / ED2K_PART_SIZE;
    if (totalParts < 1) {
        totalParts = 1;
    }

    int status = 1;
    if (fileSize == 0) {
        if (stopRequested && stopRequested()) {
            status = 3;
        } else {
            unsigned char dummy = 0;
            updatePart(&dummy, 0);
            ++partsDone;
            if (progress) {
                progress(static_cast<int>(totalParts), static_cast<int>(partsDone));
            }
        }
    } else {
        while (totalRead < fileSize) {
            if (stopRequested && stopRequested()) {
                status = 3;
                break;
            }
            const qint64 want = qMin<qint64>(ED2K_PART_SIZE, fileSize - totalRead);
            qint64 got = 0;
            while (got < want) {
                const qint64 n = device->read(buffer.data() + got, want - got);
                if (n <= 0) {
                    break;
                }
                got += n;
            }
            if (got <= 0) {
                status = 2;
                break;
            }
            accumulator.feed(buffer.constData(), got, totalRead);
            updatePart(reinterpret_cast<unsigned char *>(buffer.data()),
                       static_cast<unsigned int>(got));
            totalRead += got;
            ++partsDone;
            if (progress) {
                progress(static_cast<int>(totalParts), static_cast<int>(partsDone));
            }
            if (got < want) {
                status = 2;
                break;
            }
        }
    }

    device->close();
    delete device;

    result.status = status;
    if (status != 1) {
        return result;
    }

    finalizeEd2k();
    result.ed2kHash = bytesToHex(digest, 16);
    result.torrent = accumulator.finish();
    return result;
}
