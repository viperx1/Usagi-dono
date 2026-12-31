#ifndef HASHERTHREAD_H
#define HASHERTHREAD_H

#include <QThread>
#include <QMutex>
#include <QWaitCondition>
#include <QString>
#include <QQueue>
#include <atomic>
#include "hash/ed2k.h"
#include "torrentfilehash.h"

// Progress update throttle: emit progress signal every N parts to reduce UI overhead
// This constant should be used by both hasher and UI for consistent progress tracking
constexpr int HASHER_PROGRESS_UPDATE_INTERVAL = 10;

struct HasherFileJob
{
    QString filePath;
    TorrentHashPlan torrentPlan;
};

class HasherThread : public QThread
{
    Q_OBJECT
public:
    HasherThread(int threadId = 0);
    ~HasherThread();
    void stop();
    void addFile(const QString &filePath);
    void addFile(const QString &filePath, const TorrentHashPlan &torrentPlan);
    void stopHashing(); // Interrupt any ongoing hash operation
    int getThreadId() const { return threadId; }
    
protected:
    void run() override;
    
signals:
    void sendHash(QString);
    void requestNextFile();
    void threadStarted(Qt::HANDLE threadId);
    void notifyPartsDone(int threadId, int total, int done);
    void notifyFileHashed(int threadId, ed2k::ed2kfilestruct fileData);
    void notifyTorrentHashed(int threadId, QString filePath, TorrentHashResult result);
    
private:
    QMutex mutex;
    QWaitCondition condition;
    QQueue<HasherFileJob> fileQueue;
    bool shouldStop;
    int threadId; // Logical thread ID for UI identification
    int lastProgressUpdate; // Track last progress update to throttle
    std::atomic<bool> m_stopRequested{false};
};

#endif // HASHERTHREAD_H
