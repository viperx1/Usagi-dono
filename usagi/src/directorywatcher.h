#ifndef DIRECTORYWATCHER_H
#define DIRECTORYWATCHER_H

#include <QObject>
#include <QFileSystemWatcher>
#include <QString>
#include <QStringList>
#include <QSet>
#include <QHash>
#include <QTimer>
#include <QThread>
#include <QMutex>

// Worker class for background directory scanning
class DirectoryScanWorker : public QObject
{
    Q_OBJECT
    
public:
    DirectoryScanWorker(const QString &directory, const QSet<QString> &processedFiles,
                        const QSet<QString> &knownFiles, QObject *parent = nullptr);
    
public slots:
    void scan();
    
signals:
    void scanComplete(const QStringList &newFiles, const QStringList &deletedFiles,
                      const QHash<QString, qint64> &newFileSizes,
                      const QStringList &directories);
    
private:
    QString m_directory;
    QSet<QString> m_processedFiles;
    QSet<QString> m_knownFiles;
};

class DirectoryWatcher : public QObject
{
    Q_OBJECT
    
public:
    explicit DirectoryWatcher(QObject *parent = nullptr);
    ~DirectoryWatcher();
    
    // Start/stop watching
    void startWatching(const QString &directory);
    void stopWatching();
    bool isWatching() const;
    
    // Get current watched directory
    QString watchedDirectory() const;
    
signals:
    // Emitted when new files are detected and ready to be hashed
    void newFilesDetected(const QStringList &filePaths);
    // Emitted when previously known files are deleted from the watched directory
    void filesDeleted(const QStringList &filePaths);
    
private slots:
    void onDirectoryChanged(const QString &path);
    void onFileChanged(const QString &path);
    void checkForNewFiles();
    void onScanComplete(const QStringList &newFiles, const QStringList &deletedFiles,
                        const QHash<QString, qint64> &newFileSizes,
                        const QStringList &directories);
    
private:
    QFileSystemWatcher *m_watcher;
    QString m_watchedDirectory;
    QSet<QString> m_processedFiles;
    QSet<QString> m_knownFiles;
    QTimer *m_debounceTimer;
    QTimer *m_initialScanTimer;
    bool m_isWatching;
    QThread *m_scanThread;
    bool m_scanInProgress;
    QMutex m_mutex;
    QStringList m_pendingWatchDirs;
    QSet<QString> m_pendingWatchDirSet;
    bool m_watchAddScheduled = false;
    
    void scanDirectory();
    void processPendingWatchDirs();
    void loadProcessedFiles();
    void saveProcessedFiles(const QStringList &filePaths, const QHash<QString, qint64> &fileSizes);
};

#endif // DIRECTORYWATCHER_H
