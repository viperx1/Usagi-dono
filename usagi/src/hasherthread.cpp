#include "hasherthread.h"
#include "hash/filehashsession.h"
#include "main.h"
#include "logger.h"
#include <QMetaObject>

extern myAniDBApi *adbapi;

HasherThread::HasherThread(int threadId)
    : shouldStop(false), threadId(threadId), lastProgressUpdate(0)
{
    qRegisterMetaType<TorrentHashResult>("TorrentHashResult");
}

HasherThread::~HasherThread()
{
}

void HasherThread::run()
{
    // Reset flags and queue for this thread execution
    {
        QMutexLocker locker(&mutex);
        shouldStop = false;
        fileQueue.clear();
    }
    m_stopRequested.store(false);

    LOG(QString("HasherThread %1 started processing files [hasherthread.cpp]").arg(threadId));
    
    // Emit the thread ID so tests can verify we're running in a separate thread
    emit threadStarted(QThread::currentThreadId());
    
    // Request the first file to hash only if queue is empty
    // With on-demand thread creation, a file may already be in the queue
    {
        QMutexLocker locker(&mutex);
        if (fileQueue.isEmpty())
        {
            locker.unlock();
            emit requestNextFile();
        }
    }
    
    while (!shouldStop)
    {
        HasherFileJob job;
        
        // Get next file from queue
        {
            QMutexLocker locker(&mutex);
            
            // Wait for a file to be added or stop signal
            while (fileQueue.isEmpty() && !shouldStop)
            {
                condition.wait(&mutex);
            }
            
            if (shouldStop)
            {
                break;
            }
            
            job = fileQueue.dequeue();
        }
        
        // Empty file path signals no more files
        if (job.filePath.isEmpty())
        {
            break;
        }
        
        // Reset progress tracking for new file
        lastProgressUpdate = 0;
        m_stopRequested.store(false);

        const FileHashSessionResult result = FileHashSession::run(
            job.filePath,
            job.torrentPlan,
            nullptr,
            [this]() { return m_stopRequested.load(); },
            [this](int total, int done) {
                if (done - lastProgressUpdate >= HASHER_PROGRESS_UPDATE_INTERVAL || done == total) {
                    lastProgressUpdate = done;
                    emit notifyPartsDone(threadId, total, done);
                }
            });

        if (result.status == 1) {
            ed2k::ed2kfilestruct hash;
            hash.filename = result.fileName;
            hash.size = result.fileSize;
            hash.hexdigest = result.ed2kHash;
            hash.filePath = result.filePath;
            // Queue the torrent result first so the coordinator has it when
            // the ED2K result triggers deferred processing.
            emit notifyTorrentHashed(threadId, result.filePath, result.torrent);
            emit notifyFileHashed(threadId, hash);
            const QString ed2kLink = QString("ed2k://|file|%1|%2|%3|/")
                .arg(result.fileName).arg(result.fileSize).arg(result.ed2kHash);
            emit sendHash(ed2kLink);
            emit requestNextFile();
        } else if (result.status == 2) {
            LOG(QString("HasherThread %1 failed to hash %2 [hasherthread.cpp]")
                .arg(threadId).arg(job.filePath));
            emit requestNextFile();
        } else if (result.status == 3) {
            // Stop requested during hashing
            shouldStop = true;
            break;
        } else {
            emit requestNextFile();
        }
    }
    
    LOG(QString("HasherThread %1 finished processing files [hasherthread.cpp]").arg(threadId));
}

void HasherThread::stop()
{
    m_stopRequested.store(true);
    QMutexLocker locker(&mutex);
    shouldStop = true;
    condition.wakeAll();
}

void HasherThread::addFile(const QString &filePath)
{
    addFile(filePath, TorrentHashPlan());
}

void HasherThread::addFile(const QString &filePath, const TorrentHashPlan &torrentPlan)
{
    QMutexLocker locker(&mutex);
    HasherFileJob job;
    job.filePath = filePath;
    job.torrentPlan = torrentPlan;
    fileQueue.enqueue(job);
    condition.wakeOne();
}

void HasherThread::stopHashing()
{
    // Signal the active hashing session to stop as soon as possible.
    m_stopRequested.store(true);
}
