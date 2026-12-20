#include "directorywatcher.h"
#include "logger.h"
#include "mainlooppping.h"
#include <QDir>
#include <QFileInfo>
#include <QDirIterator>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QSqlError>
#include <QDebug>
#include <QMutexLocker>
#include <QElapsedTimer>

// DirectoryScanWorker implementation
DirectoryScanWorker::DirectoryScanWorker(const QString &directory, const QSet<QString> &processedFiles,
                                         const QSet<QString> &knownFiles, QObject *parent)
    : QObject(parent)
    , m_directory(directory)
    , m_processedFiles(processedFiles)
    , m_knownFiles(knownFiles)
{
}

void DirectoryScanWorker::scan()
{
    QStringList newFiles;
    QStringList deletedFiles;
    QHash<QString, qint64> newFileSizes;
    QStringList directories;
    
    if (m_directory.isEmpty() || !QDir(m_directory).exists()) {
        emit scanComplete(newFiles, deletedFiles, newFileSizes, directories);
        return;
    }
    
    // Scan for all files in the directory (no extension filtering - let API decide)
    QSet<QString> currentFiles;
    currentFiles.reserve(m_processedFiles.size() + m_knownFiles.size());
    QSet<QString> currentDirs;
    QDirIterator it(m_directory, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    
    while (it.hasNext()) {
        const QString filePath = it.next();
        currentFiles.insert(filePath);
        const int slashIndex = qMax(filePath.lastIndexOf('/'), filePath.lastIndexOf('\\'));
        if (slashIndex > 0) {
            currentDirs.insert(filePath.left(slashIndex));
        }
        
        // Skip if already processed
        if (m_processedFiles.contains(filePath)) {
            continue;
        }
        
        // Reuse the iterator's cached file info instead of constructing a new
        // QFileInfo from the path (avoids a second filesystem lookup per file).
        const qint64 fileSize = it.fileInfo().size();
        
        // Skip empty files
        if (fileSize == 0) {
            continue;
        }
        
        newFiles.append(filePath);
        newFileSizes.insert(filePath, fileSize);
    }
    
    // Detect deleted files: known files that no longer exist on disk
    for (const QString &knownFile : m_knownFiles) {
        if (!currentFiles.contains(knownFile)) {
            deletedFiles.append(knownFile);
        }
    }
    
    directories.reserve(currentDirs.size());
    for (const QString &dir : currentDirs) {
        directories.append(dir);
    }
    
    emit scanComplete(newFiles, deletedFiles, newFileSizes, directories);
}

// DirectoryWatcher implementation
DirectoryWatcher::DirectoryWatcher(QObject *parent)
    : QObject(parent)
    , m_watcher(new QFileSystemWatcher(this))
    , m_debounceTimer(new QTimer(this))
    , m_initialScanTimer(new QTimer(this))
    , m_isWatching(false)
    , m_scanThread(nullptr)
    , m_scanInProgress(false)
{
    // Set up debounce timer to avoid processing files immediately after detection
    m_debounceTimer->setSingleShot(true);
    m_debounceTimer->setInterval(2000); // Wait 2 seconds after file change
    
    // Set up initial scan timer to defer initial directory scan
    m_initialScanTimer->setSingleShot(true);
    m_initialScanTimer->setInterval(100); // Short delay to avoid UI freeze
    
    connect(m_watcher, &QFileSystemWatcher::directoryChanged,
            this, &DirectoryWatcher::onDirectoryChanged);
    connect(m_watcher, &QFileSystemWatcher::fileChanged,
            this, &DirectoryWatcher::onFileChanged);
    connect(m_debounceTimer, &QTimer::timeout,
            this, &DirectoryWatcher::checkForNewFiles);
    connect(m_initialScanTimer, &QTimer::timeout,
            this, &DirectoryWatcher::checkForNewFiles);
}

DirectoryWatcher::~DirectoryWatcher()
{
    stopWatching();
    
    // Clean up scan thread if it exists
    if (m_scanThread) {
        if (m_scanThread->isRunning()) {
            m_scanThread->quit();
            m_scanThread->wait();
        }
        delete m_scanThread;
        m_scanThread = nullptr;
    }
}

void DirectoryWatcher::startWatching(const QString &directory)
{
    const MainThreadPhaseGuard phaseGuard("DirectoryWatcher::startWatching");
    if (directory.isEmpty() || !QDir(directory).exists()) {
        LOG("DirectoryWatcher: Invalid directory: " + directory);
        return;
    }
    
    // Stop watching current directory if any
    stopWatching();
    
    m_watchedDirectory = directory;
    m_watcher->addPath(directory);
    m_isWatching = true;
    
    // Load previously processed files
    loadProcessedFiles();
    
    // Defer initial scan to avoid UI freeze
    m_initialScanTimer->start();
}

void DirectoryWatcher::stopWatching()
{
    if (!m_isWatching) {
        return;
    }
    
    QStringList dirs = m_watcher->directories();
    if (!dirs.isEmpty()) {
        m_watcher->removePaths(dirs);
    }
    
    QStringList files = m_watcher->files();
    if (!files.isEmpty()) {
        m_watcher->removePaths(files);
    }
    
    m_watchedDirectory.clear();
    m_isWatching = false;
    m_debounceTimer->stop();
    m_initialScanTimer->stop();
    m_pendingWatchDirs.clear();
    m_pendingWatchDirSet.clear();
    
    LOG("DirectoryWatcher: Stopped watching");
}

bool DirectoryWatcher::isWatching() const
{
    return m_isWatching;
}

QString DirectoryWatcher::watchedDirectory() const
{
    return m_watchedDirectory;
}

void DirectoryWatcher::onDirectoryChanged(const QString &path)
{
    LOG(QString("DirectoryWatcher: Directory changed: %1").arg(path));
    
    // Restart debounce timer
    m_debounceTimer->start();
}

void DirectoryWatcher::onFileChanged(const QString &path)
{
    LOG(QString("DirectoryWatcher: File changed: %1").arg(path));
    
    // Restart debounce timer when files change
    m_debounceTimer->start();
}

void DirectoryWatcher::checkForNewFiles()
{
    if (!m_isWatching) {
        return;
    }
    
    scanDirectory();
}

void DirectoryWatcher::scanDirectory()
{
    if (m_watchedDirectory.isEmpty() || !QDir(m_watchedDirectory).exists()) {
        return;
    }
    
    // Check if a scan is already in progress
    if (m_scanInProgress) {
        LOG("DirectoryWatcher: Scan already in progress, skipping");
        return;
    }
    
    m_scanInProgress = true;
    
    // Copy data under mutex protection
    QSet<QString> processedFilesCopy;
    QSet<QString> knownFilesCopy;
    {
        QMutexLocker locker(&m_mutex);
        processedFilesCopy = m_processedFiles;
        knownFilesCopy = m_knownFiles;
    }
    
    // Clean up old thread if it exists
    if (m_scanThread) {
        if (m_scanThread->isRunning()) {
            m_scanThread->quit();
            m_scanThread->wait();
        }
        delete m_scanThread;
    }
    
    // Create new thread and worker
    m_scanThread = new QThread(this);
    DirectoryScanWorker *worker = new DirectoryScanWorker(m_watchedDirectory, processedFilesCopy, knownFilesCopy);
    worker->moveToThread(m_scanThread);
    
    // Connect signals
    connect(m_scanThread, &QThread::started, worker, &DirectoryScanWorker::scan);
    connect(worker, &DirectoryScanWorker::scanComplete, this,
            [this](const QStringList &newFiles, const QStringList &deletedFiles,
                   const QHash<QString, qint64> &newFileSizes,
                   const QStringList &directories) {
        m_scanInProgress = false;
        onScanComplete(newFiles, deletedFiles, newFileSizes, directories);
    });
    connect(worker, &DirectoryScanWorker::scanComplete, m_scanThread, &QThread::quit);
    connect(m_scanThread, &QThread::finished, worker, &QObject::deleteLater);
    
    // Start the thread
    m_scanThread->start();
}

void DirectoryWatcher::onScanComplete(const QStringList &newFiles, const QStringList &deletedFiles,
                                      const QHash<QString, qint64> &newFileSizes,
                                      const QStringList &directories)
{
    const MainThreadPhaseGuard phaseGuard("DirectoryWatcher::onScanComplete");
    const QStringList watchedFilesList = m_watcher->files();
    const QSet<QString> currentlyWatchedFiles(watchedFilesList.begin(), watchedFilesList.end());
    const QStringList watchedDirsList = m_watcher->directories();
    const QSet<QString> currentlyWatchedDirs(watchedDirsList.begin(), watchedDirsList.end());

    // Watch directories rather than every individual file. This keeps deletion
    // detection working while avoiding tens of thousands of per-file watcher
    // registrations on large collections (e.g. 8k+ files in 142 directories).
    // Adding paths can block on slow/network drives, so do it incrementally
    // across event-loop turns instead of stalling the main thread here.
    for (const QString &dir : directories) {
        if (!currentlyWatchedDirs.contains(dir) && !m_pendingWatchDirSet.contains(dir)) {
            m_pendingWatchDirs.append(dir);
            m_pendingWatchDirSet.insert(dir);
        }
    }
    if (!m_pendingWatchDirs.isEmpty() && !m_watchAddScheduled) {
        m_watchAddScheduled = true;
        QTimer::singleShot(0, this, &DirectoryWatcher::processPendingWatchDirs);
    }

    // Handle deleted files
    if (!deletedFiles.isEmpty()) {
        LOG(QString("DirectoryWatcher: Detected %1 deleted file(s)").arg(deletedFiles.size()));
        
        {
            QMutexLocker locker(&m_mutex);
            for (const QString &filePath : deletedFiles) {
                m_knownFiles.remove(filePath);
                m_processedFiles.remove(filePath);
            }
        }
        
        // Remove deleted files from file watcher in one batch. Previously this
        // called m_watcher->files().contains() for every deleted path, which is
        // O(deleted * watched) string comparisons.
        QStringList watchedDeleted;
        watchedDeleted.reserve(deletedFiles.size());
        for (const QString &filePath : deletedFiles) {
            if (currentlyWatchedFiles.contains(filePath)) {
                watchedDeleted.append(filePath);
            }
        }
        if (!watchedDeleted.isEmpty()) {
            m_watcher->removePaths(watchedDeleted);
        }
        
        emit filesDeleted(deletedFiles);
    }
    
    if (newFiles.isEmpty()) {
        if (deletedFiles.isEmpty()) {
            LOG("DirectoryWatcher: No new or deleted files detected");
        }
        return;
    }
    
    LOG(QString("DirectoryWatcher: Detected %1 new file(s)").arg(newFiles.size()));
    
    // Mark files as processed and add to known files
    LOG("DirectoryWatcher: Starting to add files to m_processedFiles set");
    {
        QMutexLocker locker(&m_mutex);
        for (const QString &filePath : newFiles) {
            m_processedFiles.insert(filePath);
            m_knownFiles.insert(filePath);
        }
    }
    LOG("DirectoryWatcher: Finished adding files to m_processedFiles set");
    
    // Save to database if available
    QSqlDatabase db = QSqlDatabase::database();
    if (db.isValid() && db.isOpen()) {
        LOG(QString("DirectoryWatcher: Starting to save %1 files to database").arg(newFiles.size()));
        saveProcessedFiles(newFiles, newFileSizes);
        LOG("DirectoryWatcher: Finished saving files to database");
    }
    
    // Emit batch signal with all new files
    LOG(QString("DirectoryWatcher: Emitting newFilesDetected signal with %1 files").arg(newFiles.size()));
    emit newFilesDetected(newFiles);
}

void DirectoryWatcher::processPendingWatchDirs()
{
    m_watchAddScheduled = false;
    if (m_pendingWatchDirs.isEmpty()) {
        return;
    }

    const MainThreadPhaseGuard phaseGuard("DirectoryWatcher::processPendingWatchDirs");
    QElapsedTimer chunkTimer;
    chunkTimer.start();
    while (!m_pendingWatchDirs.isEmpty()) {
        const QString dir = m_pendingWatchDirs.takeFirst();
        m_pendingWatchDirSet.remove(dir);
        m_watcher->addPath(dir);
        if (chunkTimer.elapsed() >= 25 && !m_pendingWatchDirs.isEmpty()) {
            break;
        }
    }

    if (!m_pendingWatchDirs.isEmpty() && !m_watchAddScheduled) {
        m_watchAddScheduled = true;
        QTimer::singleShot(0, this, &DirectoryWatcher::processPendingWatchDirs);
    }
}

void DirectoryWatcher::loadProcessedFiles()
{
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        LOG("DirectoryWatcher: Database not available, cannot load processed files");
        return;
    }
    
    // Load all known files in one pass. Status >= 2 means fully checked by API
    // (processed), status < 2 means known but not yet fully processed.
    // Status: 0=not hashed, 1=hashed but not checked by API, 2=in anidb, 3=not in anidb
    QSqlQuery query(db);
    if (!query.exec("SELECT path, status FROM local_files")) {
        LOG(QString("DirectoryWatcher: Failed to query local_files table: %1")
                    .arg(query.lastError().text()));
        return;
    }
    
    while (query.next()) {
        QString filePath = query.value(0).toString();
        if (!filePath.isEmpty()) {
            m_knownFiles.insert(filePath);
            if (query.value(1).toInt() >= 2) {
                m_processedFiles.insert(filePath);
            }
        }
    }
}

void DirectoryWatcher::saveProcessedFiles(const QStringList &filePaths,
                                          const QHash<QString, qint64> &fileSizes)
{
    QSqlDatabase db = QSqlDatabase::database();
    if (!db.isValid() || !db.isOpen()) {
        LOG("DirectoryWatcher: Database not available, cannot save processed files");
        return;
    }
    if (filePaths.isEmpty()) {
        return;
    }

    // Use one transaction and one reused prepared statement for the whole batch.
    // File sizes come from the scan worker so we avoid re-stat'ing every file.
    const bool useTransaction = db.transaction();
    if (!useTransaction) {
        LOG("DirectoryWatcher: Failed to start transaction, will use individual commits: " + db.lastError().text());
    }

    QSqlQuery query(db);
    query.prepare("INSERT OR IGNORE INTO local_files (path, filename, file_size, status) VALUES (?, ?, ?, 0)");

    for (const QString &filePath : filePaths) {
        const int slashIndex = qMax(filePath.lastIndexOf('/'), filePath.lastIndexOf('\\'));
        QString filename = (slashIndex >= 0) ? filePath.mid(slashIndex + 1) : filePath;
        const qint64 fileSize = fileSizes.value(filePath, -1);

        query.bindValue(0, filePath);
        query.bindValue(1, filename);
        query.bindValue(2, fileSize);
        if (!query.exec()) {
            LOG("DirectoryWatcher: Failed to save processed file: " + query.lastError().text());
        }
    }

    if (useTransaction) {
        if (!db.commit()) {
            LOG("DirectoryWatcher: Failed to commit transaction: " + db.lastError().text());
        }
    }
}
