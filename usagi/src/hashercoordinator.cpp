#include "hashercoordinator.h"
#include "window.h"
#include "anidbapi.h"
#include "hasherthreadpool.h"
#include "torrentmatcherworker.h"
#include "logger.h"
#include <QThread>
#include "mainlooppping.h"
#include <QElapsedTimer>
#include <QFileDialog>
#include <QListView>
#include <QTreeView>
#include <QDirIterator>
#include <QFileInfo>
#include <QAbstractItemView>
#include <QEvent>
#include <QKeyEvent>
#include <QSplitter>

// External hasher thread pool
extern HasherThreadPool *hasherThreadPool;

// Define static const members
const int HasherCoordinator::HASHED_FILES_BATCH_SIZE;
const int HasherCoordinator::HASHED_FILES_TIMER_INTERVAL;
const int HasherCoordinator::HASHED_FILES_TIME_BUDGET_MS;

HasherCoordinator::HasherCoordinator(AniDBApi *adbapi, QWidget *parent)
    : QObject(parent)
    , m_adbapi(adbapi)
    , m_torrentThread(nullptr)
    , m_torrentWorker(nullptr)
    , m_nextTorrentRequestId(0)
    , m_totalHashParts(0)
    , m_completedHashParts(0)
    , m_hasherThreadPool(hasherThreadPool)
{
    qRegisterMetaType<TorrentHashResult>("TorrentHashResult");
    qRegisterMetaType<TorrentHashPlan>("TorrentHashPlan");
    qRegisterMetaType<TorrentMatchInfo>("TorrentMatchInfo");
    qRegisterMetaType<QList<TorrentMatchInfo>>("QList<TorrentMatchInfo>");
    m_torrentThread = new QThread(this);
    m_torrentWorker = new TorrentMatcherWorker(adbapi ? adbapi->getTorrentSearchPaths() : QStringList());
    m_torrentWorker->moveToThread(m_torrentThread);
    connect(this, &HasherCoordinator::torrentPlanRequested,
            m_torrentWorker, &TorrentMatcherWorker::requestHashPlan, Qt::QueuedConnection);
    connect(this, &HasherCoordinator::torrentEvaluateRequested,
            m_torrentWorker, &TorrentMatcherWorker::requestEvaluate, Qt::QueuedConnection);
    connect(m_torrentWorker, &TorrentMatcherWorker::hashPlanReady,
            this, &HasherCoordinator::onTorrentPlanReady, Qt::QueuedConnection);
    connect(m_torrentWorker, &TorrentMatcherWorker::evaluationReady,
            this, &HasherCoordinator::onTorrentEvaluationReady, Qt::QueuedConnection);
    connect(this, &HasherCoordinator::torrentSearchPathsChanged,
            m_torrentWorker, &TorrentMatcherWorker::setSearchPaths, Qt::QueuedConnection);
    connect(m_torrentThread, &QThread::finished,
            m_torrentWorker, &QObject::deleteLater);
    m_torrentThread->start();
    m_hashedFileColor = QColor(Qt::yellow);
    
    // Create timer for deferred processing
    m_hashedFilesProcessingTimer = new QTimer(this);
    m_hashedFilesProcessingTimer->setInterval(HASHED_FILES_TIMER_INTERVAL);
    connect(m_hashedFilesProcessingTimer, &QTimer::timeout, this, &HasherCoordinator::processPendingHashedFiles);
    
    createUI(parent);
    setupConnections();
}

HasherCoordinator::~HasherCoordinator()
{
    if (m_torrentThread) {
        m_torrentThread->quit();
        m_torrentThread->wait();
    }
    m_torrentWorker = nullptr; // deleted by the thread-finished connection
    delete m_torrentThread;
    m_torrentThread = nullptr;
    // Widgets are deleted by Qt parent-child relationship
}

void HasherCoordinator::createUI(QWidget *parent)
{
    // Create main page widget
    m_pageHasherParent = new QWidget(parent);
    m_pageHasher = new QBoxLayout(QBoxLayout::TopToBottom, m_pageHasherParent);
    
    // Create hasher widgets
    m_pageHasherSettings = new QGridLayout;
    m_button1 = new QPushButton("Add files...");
    m_button2 = new QPushButton("Add directories...");
    m_button3 = new QPushButton("Last directory");
    m_hashes = new hashes_();
    m_hasherOutput = new QTextEdit;
    m_hasherFileState = new QComboBox;
    m_hasherFileState->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_addToMyList = new QCheckBox("Add file(s) to MyList");
    m_addToMyList->setChecked(true);  // Enable by default
    m_markWatched = new QCheckBox("Mark watched (no change)");
    QLabel *label1 = new QLabel("Set state:");
    m_buttonStart = new QPushButton("Start");
    m_buttonStop = new QPushButton("Stop");
    m_buttonClear = new QPushButton("Clear");
    m_moveTo = new QCheckBox("Move to:");
    m_renameTo = new QCheckBox("Rename to:");
    m_moveToDir = new QLineEdit;
    m_renameToPattern = new QLineEdit;
    m_storage = new QLineEdit;
    
    QBoxLayout *layout1 = new QBoxLayout(QBoxLayout::LeftToRight);
    QBoxLayout *layout2 = new QBoxLayout(QBoxLayout::LeftToRight);
    QPushButton *movetodirbutton = new QPushButton("...");
    QPushButton *patternhelpbutton = new QPushButton("?");
    
    // Create progress bars for each potential thread (up to max threads)
    // Check if hasher thread pool is available (may be null in tests)
    if (m_hasherThreadPool) {
        int maxThreads = m_hasherThreadPool->maxThreadCount();
        for (int i = 0; i < maxThreads; ++i) {
            QProgressBar *threadProgress = new QProgressBar;
            threadProgress->setFormat(QString("Thread %1: %p%").arg(i));
            threadProgress->setVisible(false); // Initially hidden, shown when thread becomes active
            m_threadProgressBars.append(threadProgress);
        }
    }
    
    m_progressTotal = new QProgressBar;
    m_progressTotalLabel = new QLabel;
    
    // Setup hashes table
    m_hashes->setColumnCount(10);
    QStringList headers;
    headers << "Filename" << "Status" << "Path" << "LF" << "LL" << "RF" << "RL" << "Move" << "Rename" << "Hash";
    m_hashes->setHorizontalHeaderLabels(headers);
    m_hashes->hideColumn(2); // Hide path column
    m_hashes->hideColumn(9); // Hide hash column
    m_hashes->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_hashes->horizontalHeader()->setStretchLastSection(true);
    
    // Set tooltips for column headers (including hidden columns for completeness)
    if (m_hashes->horizontalHeaderItem(0))
        m_hashes->horizontalHeaderItem(0)->setToolTip("Name of the file");
    if (m_hashes->horizontalHeaderItem(1))
        m_hashes->horizontalHeaderItem(1)->setToolTip("Hashing progress (0=pending, 1=completed)");
    if (m_hashes->horizontalHeaderItem(2))
        m_hashes->horizontalHeaderItem(2)->setToolTip("Full path to the file (hidden)");
    if (m_hashes->horizontalHeaderItem(3))
        m_hashes->horizontalHeaderItem(3)->setToolTip("LF (Local File): Whether file info is in local database (0=no, 1=yes)");
    if (m_hashes->horizontalHeaderItem(4))
        m_hashes->horizontalHeaderItem(4)->setToolTip("LL (Local List/MyList): Whether file is in your MyList (0=no, 1=yes)");
    if (m_hashes->horizontalHeaderItem(5))
        m_hashes->horizontalHeaderItem(5)->setToolTip("RF (Remote File): AniDB FILE command API tag");
    if (m_hashes->horizontalHeaderItem(6))
        m_hashes->horizontalHeaderItem(6)->setToolTip("RL (Remote List): AniDB MYLIST command API tag");
    if (m_hashes->horizontalHeaderItem(7))
        m_hashes->horizontalHeaderItem(7)->setToolTip("Whether to move the file");
    if (m_hashes->horizontalHeaderItem(8))
        m_hashes->horizontalHeaderItem(8)->setToolTip("Whether to rename the file");
    if (m_hashes->horizontalHeaderItem(9))
        m_hashes->horizontalHeaderItem(9)->setToolTip("ED2K hash of the file (hidden)");
    
    // Set minimum heights and size policies
    m_hashes->setMinimumHeight(100);
    m_hashes->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);  // Allow table to expand
    
    // Set hasher output to fixed size (~6 lines)
    QFontMetrics fm(m_hasherOutput->font());
    int lineHeight = fm.lineSpacing();
    m_hasherOutput->setFixedHeight(lineHeight * 6 + 10);  // 6 lines + some padding
    
    // NOTE: Actual layout assembly happens in window.cpp to allow proper splitter arrangement
    // with unknown files widget. This just creates the widgets.
    
    // Setup hasher settings layout
    layout1->addWidget(m_moveTo);
    layout1->addWidget(m_moveToDir, 1);
    layout1->addWidget(movetodirbutton);
    layout2->addWidget(m_renameTo);
    layout2->addWidget(m_renameToPattern, 1);
    layout2->addWidget(patternhelpbutton);
    
    // Create horizontal layout for add file buttons (prevents stretching)
    QBoxLayout *addButtonsLayout = new QBoxLayout(QBoxLayout::LeftToRight);
    addButtonsLayout->addWidget(m_button1);
    addButtonsLayout->addWidget(m_button2);
    addButtonsLayout->addWidget(m_button3);
    addButtonsLayout->addStretch(1);
    
    // Create horizontal layout for control buttons (prevents stretching)
    QBoxLayout *controlButtonsLayout = new QBoxLayout(QBoxLayout::LeftToRight);
    controlButtonsLayout->addWidget(m_buttonStart);
    controlButtonsLayout->addWidget(m_buttonStop);
    controlButtonsLayout->addWidget(m_buttonClear);
    controlButtonsLayout->addStretch(1);
    
    // Create horizontal layout for file state (prevents stretching and centers)
    QBoxLayout *fileStateLayout = new QBoxLayout(QBoxLayout::LeftToRight);
    fileStateLayout->addWidget(label1);
    fileStateLayout->addWidget(m_hasherFileState);
    fileStateLayout->addStretch(1);
    
    m_pageHasherSettings->addLayout(addButtonsLayout, 0, 0, 1, 3);
    m_pageHasherSettings->addLayout(fileStateLayout, 1, 0, 1, 3);
    m_pageHasherSettings->addWidget(m_addToMyList, 2, 0, 1, 3);
    m_pageHasherSettings->addWidget(m_markWatched, 3, 0, 1, 3);
    m_pageHasherSettings->addLayout(layout1, 4, 0, 1, 3);
    m_pageHasherSettings->addLayout(layout2, 5, 0, 1, 3);
    m_pageHasherSettings->addLayout(controlButtonsLayout, 6, 0, 1, 3);
    
    // Setup file state combo box
    m_hasherFileState->addItem("Unknown");
    m_hasherFileState->addItem("On HDD");
    m_hasherFileState->addItem("On CD");
    m_hasherFileState->addItem("Deleted");
    m_hasherFileState->setCurrentIndex(1); // Default to "On HDD"
    
    // Set default values
    m_moveTo->setChecked(false);
    m_renameTo->setChecked(false);
    m_markWatched->setChecked(true);
    m_markWatched->setCheckState(Qt::PartiallyChecked);
}

void HasherCoordinator::setupConnections()
{
    connect(m_button1, &QPushButton::clicked, this, &HasherCoordinator::addFiles);
    connect(m_button2, &QPushButton::clicked, this, &HasherCoordinator::addDirectories);
    connect(m_button3, &QPushButton::clicked, this, &HasherCoordinator::addLastDirectory);
    connect(m_buttonStart, &QPushButton::clicked, this, &HasherCoordinator::startHashing);
    connect(m_buttonStop, &QPushButton::clicked, this, &HasherCoordinator::stopHashing);
    connect(m_buttonClear, &QPushButton::clicked, this, &HasherCoordinator::clearHasher);
    connect(m_markWatched, &QCheckBox::checkStateChanged, this, &HasherCoordinator::onMarkWatchedStateChanged);
    
    // Connect to hasher thread pool (if available - may be null in tests)
    if (m_hasherThreadPool) {
        connect(m_hasherThreadPool, &HasherThreadPool::requestNextFile, this, &HasherCoordinator::provideNextFileToHash);
        connect(m_hasherThreadPool, &HasherThreadPool::notifyPartsDone, this, &HasherCoordinator::onProgressUpdate);
        connect(m_hasherThreadPool, &HasherThreadPool::notifyFileHashed, this, &HasherCoordinator::onFileHashed);
        connect(m_hasherThreadPool, &HasherThreadPool::notifyTorrentHashed, this, &HasherCoordinator::onTorrentHashed);
        connect(m_hasherThreadPool, &HasherThreadPool::finished, this, &HasherCoordinator::onHashingFinished);
    }
}

void HasherCoordinator::addFiles()
{
    QStringList files = QFileDialog::getOpenFileNames(nullptr, QString(), m_adbapi->getLastDirectory());
    if(!files.isEmpty())
    {
        m_adbapi->setLastDirectory(QFileInfo(files.first()).filePath());
        while(!files.isEmpty())
        {
            QFileInfo file = QFileInfo(files.first());
            files.pop_front();
            
            if (!shouldFilterFile(file.absoluteFilePath())) {
                hashesInsertRow(file, m_renameTo->checkState());
            }
        }
    }
}

void HasherCoordinator::addDirectories()
{
    m_hashes->setUpdatesEnabled(false);
    QStringList files;
    QFileDialog dialog;
    dialog.setFileMode(QFileDialog::Directory);
    QListView *l = dialog.findChild<QListView*>("listView");
    if(l)
    {
        l->setSelectionMode(QAbstractItemView::MultiSelection);
    }
    QTreeView *t = dialog.findChild<QTreeView*>();
    if(t)
    {
        t->setSelectionMode(QAbstractItemView::MultiSelection);
    }

    dialog.setDirectory(m_adbapi->getLastDirectory());

    if(dialog.exec())
    {
        files = dialog.selectedFiles();
        if(files.count() == 1)
        {
            m_adbapi->setLastDirectory(files.last());
        }
        while(!files.isEmpty())
        {
            QString dirPath = files.first();
            files.pop_front();
            addFilesFromDirectory(dirPath);
        }
    }
    m_hashes->setUpdatesEnabled(true);
}

void HasherCoordinator::addLastDirectory()
{
    m_hashes->setUpdatesEnabled(false);
    QStringList files;

    files.append(m_adbapi->getLastDirectory());
    if(!files.last().isEmpty())
    {
        while(!files.isEmpty())
        {
            QString dirPath = files.first();
            files.pop_front();
            addFilesFromDirectory(dirPath);
        }
    }
    m_hashes->setUpdatesEnabled(true);
}

void HasherCoordinator::addFilesFromDirectory(const QString &dirPath)
{
    QDirIterator directory_walker(dirPath, QDir::Files | QDir::NoSymLinks, QDirIterator::Subdirectories);
    
    while(directory_walker.hasNext())
    {
        QFileInfo file = QFileInfo(directory_walker.next());
        
        if (!shouldFilterFile(file.absoluteFilePath())) {
            hashesInsertRow(file, m_renameTo->checkState());
        }
    }
}

bool HasherCoordinator::shouldFilterFile(const QString &filePath)
{
    return shouldFilterFileName(QFileInfo(filePath).fileName());
}

bool HasherCoordinator::shouldFilterFileName(const QString &fileName)
{
    updateFilterCache();
    
    if (m_cachedFilterRegexes.isEmpty()) {
        return false;
    }
    
    for (const QRegularExpression &regex : m_cachedFilterRegexes) {
        if (regex.match(fileName).hasMatch()) {
            LOG(QString("File '%1' matches filter pattern, skipping").arg(fileName));
            return true;
        }
    }
    
    return false;
}

void HasherCoordinator::updateFilterCache()
{
    QString filterMasks = m_adbapi->getHasherFilterMasks();
    
    if (m_cachedFilterMasks == filterMasks) {
        return;
    }
    
    m_cachedFilterMasks = filterMasks;
    m_cachedFilterRegexes.clear();
    
    if (filterMasks.isEmpty()) {
        return;
    }
    
    QStringList masks = filterMasks.split(',', Qt::SkipEmptyParts);
    for (const QString &mask : masks) {
        QString trimmedMask = mask.trimmed();
        if (!trimmedMask.isEmpty()) {
            QRegularExpression regex(QRegularExpression::wildcardToRegularExpression(trimmedMask));
            if (regex.isValid()) {
                m_cachedFilterRegexes.append(regex);
            } else {
                LOG(QString("Warning: Invalid filter mask pattern '%1', skipping").arg(trimmedMask));
            }
        }
    }
}

void HasherCoordinator::hashesInsertRow(QFileInfo file, Qt::CheckState /*renameState*/, const QString& preloadedHash, qint64 fileSize)
{
    int row = m_hashes->rowCount();
    m_hashes->insertRow(row);
    
    QTableWidgetItem *item;
    const QString absolutePath = file.absoluteFilePath();
    if (fileSize < 0) {
        fileSize = file.size();
    }
    
    // Filename
    item = new QTableWidgetItem(file.fileName());
    m_hashes->setItem(row, 0, item);
    
    // Status
    item = new QTableWidgetItem(preloadedHash.isEmpty() ? "0" : "1");
    m_hashes->setItem(row, 1, item);
    
    // Path (store cached size in UserRole to avoid repeated filesystem stats)
    item = new QTableWidgetItem(absolutePath);
    item->setData(Qt::UserRole, fileSize);
    m_hashes->setItem(row, 2, item);
    
    // LF, LL, RF, RL, Move, Rename columns - all start with "?"
    for(int i = 3; i < 9; i++)
    {
        item = new QTableWidgetItem("?");
        m_hashes->setItem(row, i, item);
    }
    
    // Hash column
    item = new QTableWidgetItem(preloadedHash);
    if(!preloadedHash.isEmpty())
    {
        item->setBackground(QBrush(m_hashedFileColor));
    }
    m_hashes->setItem(row, 9, item);

    m_rowIndexByPath.insert(absolutePath, row);
}

// Continuation in next message due to length...

void HasherCoordinator::startHashing()
{
    m_hasherThreadsFinished = false;
    m_emitHashingFinishedPending = false;

    QList<int> rowsWithHashes; // Rows that already have hashes
    int filesToHashCount = 0;
    
    for(int i=0; i<m_hashes->rowCount(); i++)
    {
        QString progress = m_hashes->item(i, 1)->text();
        QString existingHash = m_hashes->item(i, 9)->text(); // Check hash column
        
        // Process files with progress="0" or progress="1" (already hashed but not yet API-processed)
        if(progress == "0" || progress == "1")
        {
            // Check if file has pending API calls (tags in columns 5 or 6)
            // Tags are "?" initially, set to actual tag when API call is queued, and "0" when completed/not needed
            QString fileTag = m_hashes->item(i, 5)->text();
            QString mylistTag = m_hashes->item(i, 6)->text();
            bool hasPendingAPICalls = (!fileTag.isEmpty() && fileTag != "?" && fileTag != "0") || 
                                      (!mylistTag.isEmpty() && mylistTag != "?" && mylistTag != "0");
            
            if (!existingHash.isEmpty())
            {
                // Skip files with pending API calls to avoid duplicate processing
                if (!hasPendingAPICalls)
                {
                    // File already has a hash - queue for deferred processing
                    rowsWithHashes.append(i);
                }
            }
            else
            {
                // File needs to be hashed
                // Note: If progress="1" but no hash, this is an inconsistent state
                if (progress == "1")
                {
                    LOG(QString("Warning: File at row %1 has progress=1 but no hash - inconsistent state").arg(i));
                }
                filesToHashCount++;
            }
        }
    }
    
    // Queue files with existing hashes for deferred processing to prevent UI freeze
    for (int rowIndex : rowsWithHashes)
    {
        QString filename = m_hashes->item(rowIndex, 0)->text();
        QString filePath = m_hashes->item(rowIndex, 2)->text();
        QString hexdigest = m_hashes->item(rowIndex, 9)->text();
        
        LOG(QString("Queueing already-hashed file for processing: %1").arg(filename));
        
        // Get file size
        QFileInfo fileInfo(filePath);
        qint64 fileSize = fileInfo.size();
        
        // Queue for deferred processing using HashingTask class
        HashingTask task(filePath, filename, hexdigest, fileSize);
        task.setRowIndex(rowIndex);
        task.setUseUserSettings(true);
        task.setAddToMylist(m_addToMyList->checkState() > 0);
        task.setMarkWatchedState(m_markWatched->checkState());
        task.setFileState(m_hasherFileState->currentIndex());
        m_pendingHashedFilesQueue.append(task);
    }
    
    // Start timer to process queued files in batches (keeps UI responsive)
    if (!rowsWithHashes.isEmpty())
    {
        LOG(QString("Queued %1 already-hashed file(s) for deferred processing").arg(rowsWithHashes.size()));
        m_hashedFilesProcessingTimer->start();
    }
    
    // Start hashing for files without existing hashes
    if (filesToHashCount > 0)
    {
        // Calculate total hash parts for progress tracking
        QStringList filesToHash = getFilesNeedingHash();
        setupHashingProgress(filesToHash);
        
        m_buttonStart->setEnabled(false);
        m_buttonClear->setEnabled(false);
        if (m_hasherThreadPool) {
            m_hasherThreadPool->start(filesToHashCount);
        }
    }
    else if (rowsWithHashes.isEmpty())
    {
        // No files to process at all
        LOG("No files to process");
    }
    else
    {
        // Only had pre-hashed files, queued for processing
        LOG(QString("Queued %1 already-hashed file(s) for processing").arg(rowsWithHashes.size()));
    }
}

void HasherCoordinator::stopHashing()
{
    m_buttonStart->setEnabled(true);
    m_buttonClear->setEnabled(true);
    m_progressTotal->setValue(0);
    m_progressTotal->setMaximum(1);
    m_progressTotal->setFormat("");
    m_progressTotalLabel->setText("");
    
    // Reset all thread progress bars
    for (QProgressBar* bar : m_threadProgressBars) {
        bar->setValue(0);
        bar->setMaximum(1);
        bar->setVisible(false); // Hide progress bars when stopping
    }
    
    // Reset progress of files that were assigned but not completed
    // Files with progress "0.1" were assigned to threads but stopped before completion
    // Reset them to "0" so they can be picked up again on next start
    for (int i = 0; i < m_hashes->rowCount(); i++)
    {
        QString progress = m_hashes->item(i, 1)->text();
        if (progress == "0.1")
        {
            m_hashes->item(i, 1)->setText("0");
        }
    }
    
    // Notify all worker threads to stop hashing
    // 1. First, notify ed2k instances in all worker threads to interrupt current hashing
    //    This sets a flag that ed2khash checks, causing it to return early
    if (m_hasherThreadPool) {
        m_hasherThreadPool->broadcastStopHasher();
    }
    
    // 2. Then signal the thread pool to stop processing more files
    if (m_hasherThreadPool) {
        m_hasherThreadPool->stop();
    }
    
    // 3. Don't wait here - let threads finish asynchronously to prevent UI freeze
    //    The onHashingFinished() slot will be called automatically when all threads complete
}

void HasherCoordinator::clearHasher()
{
    m_hashes->setRowCount(0);
    m_rowIndexByPath.clear();
}

int HasherCoordinator::findRowForHashedFile(const ed2k::ed2kfilestruct &fileData)
{
    if (!fileData.filePath.isEmpty()) {
        auto it = m_rowIndexByPath.constFind(fileData.filePath);
        if (it != m_rowIndexByPath.constEnd()) {
            const int row = it.value();
            QTableWidgetItem *pathItem = (row >= 0 && row < m_hashes->rowCount())
                ? m_hashes->item(row, 2) : nullptr;
            if (pathItem && pathItem->text() == fileData.filePath) {
                return row;
            }
        }

        // Row indices can shift if the user removes rows while hashing is idle.
        // Recover and rebuild the path index lazily.
        m_rowIndexByPath.clear();
        for (int i = 0; i < m_hashes->rowCount(); ++i) {
            QTableWidgetItem *pathItem = m_hashes->item(i, 2);
            QTableWidgetItem *nameItem = m_hashes->item(i, 0);
            if (!pathItem || !nameItem) {
                continue;
            }
            const QString path = pathItem->text();
            m_rowIndexByPath.insert(path, i);
            if (path == fileData.filePath) {
                return i;
            }
        }
        return -1;
    }

    // Fallback for hashers that did not provide a path: match filename + size.
    for (int i = 0; i < m_hashes->rowCount(); ++i) {
        QTableWidgetItem *nameItem = m_hashes->item(i, 0);
        QTableWidgetItem *progressItem = m_hashes->item(i, 1);
        if (!nameItem || !progressItem) {
            continue;
        }
        if (nameItem->text() == fileData.filename && progressItem->text().startsWith("0")) {
            QTableWidgetItem *pathItem = m_hashes->item(i, 2);
            QTableWidgetItem *size = pathItem ? pathItem : nullptr;
            const qint64 cachedSize = size ? size->data(Qt::UserRole).toLongLong() : -1;
            if (cachedSize == fileData.size || cachedSize < 0) {
                return i;
            }
        }
    }
    return -1;
}

void HasherCoordinator::onFileHashed(int /*threadId*/, ed2k::ed2kfilestruct fileData)
{
    const int i = findRowForHashedFile(fileData);
    if (i < 0) {
        return;
    }

    QTableWidgetItem *progressItem = m_hashes->item(i, 1);
    if (progressItem && !progressItem->text().startsWith("0")) {
        return;
    }
    QTableWidgetItem *pathItem = m_hashes->item(i, 2);
    const QString filePath = pathItem ? pathItem->text() : fileData.filePath;
    if (filePath.isEmpty()) {
        return;
    }

    // Mark as hashed in UI (use pre-allocated color object)
    if (QTableWidgetItem *nameItem = m_hashes->item(i, 0)) {
        nameItem->setBackground(m_hashedFileColor);
    }
    m_hashes->setItem(i, 1, new QTableWidgetItem(QString("1")));

    // Generate and output ed2k link (no encoding)
    QString ed2kLink = QString("ed2k://|file|%1|%2|%3|/")
        .arg(fileData.filename)
        .arg(fileData.size)
        .arg(fileData.hexdigest);
    m_hasherOutput->append(ed2kLink);

    LOG(QString("File hashed: %1").arg(fileData.filename));

    // Update the hash column (column 9) in the UI to reflect the newly computed hash
    if (QTableWidgetItem* hashItem = m_hashes->item(i, 9))
    {
        hashItem->setText(fileData.hexdigest);
    }
    else
    {
        QTableWidgetItem* newHashItem = new QTableWidgetItem(fileData.hexdigest);
        m_hashes->setItem(i, 9, newHashItem);
    }

    // Batch database/API processing with the deferred queue so the UI thread
    // doesn't perform a separate SQLite transaction for every hashed file.
    HashingTask task(filePath, fileData.filename, fileData.hexdigest, fileData.size);
    task.setRowIndex(i);
    task.setUseUserSettings(true);
    task.setAddToMylist(m_addToMyList->checkState() > 0);
    task.setMarkWatchedState(m_markWatched->checkState());
    task.setFileState(m_hasherFileState->currentIndex());
    queueHashedFileForProcessing(task);
}

void HasherCoordinator::onTorrentHashed(int /*threadId*/, QString filePath, TorrentHashResult result)
{
    m_torrentResults.insert(filePath, result);
}

void HasherCoordinator::setTorrentSearchPaths(const QStringList &paths)
{
    emit torrentSearchPathsChanged(paths);
}

void HasherCoordinator::onTorrentPlanReady(quint64 requestId, QString localPath, TorrentHashPlan plan)
{
    Q_UNUSED(requestId);
    int row = -1;
    const auto it = m_rowIndexByPath.constFind(localPath);
    if (it != m_rowIndexByPath.constEnd()) {
        const int candidate = it.value();
        if (candidate >= 0 && candidate < m_hashes->rowCount()) {
            QTableWidgetItem *pathItem = m_hashes->item(candidate, 2);
            QTableWidgetItem *progressItem = m_hashes->item(candidate, 1);
            if (pathItem && pathItem->text() == localPath
                && progressItem && progressItem->text() == "0.1") {
                row = candidate;
            }
        }
    }

    if (row < 0) {
        // The row was removed or the hashing run was stopped while the plan
        // was being resolved. Feed another waiting worker if possible.
        if (m_hasherThreadPool && m_hasherThreadPool->isRunning()
            && !m_hasherThreadPool->stopping()
            && m_hasherThreadPool->hasWaitingWorker()) {
            provideNextFileToHash();
        }
        return;
    }

    if (m_hasherThreadPool && m_hasherThreadPool->addFile(localPath, plan)) {
        return;
    }

    // No worker is waiting for work anymore (or the pool stopped). Make the
    // row available again without generating an extra plan request.
    if (QTableWidgetItem *progressItem = m_hashes->item(row, 1)) {
        progressItem->setText("0");
    }
}

void HasherCoordinator::onTorrentEvaluationReady(quint64 requestId, int row,
                                                 QString localPath, qint64 fileSize,
                                                 QList<TorrentMatchInfo> matches,
                                                 bool usedFallback)
{
    Q_UNUSED(requestId);
    Q_UNUSED(fileSize);
    m_pendingTorrentEvaluations.remove(localPath);

    int currentRow = -1;
    for (int i = 0; i < m_hashes->rowCount(); ++i) {
        QTableWidgetItem *pathItem = m_hashes->item(i, 2);
        if (pathItem && pathItem->text() == localPath) {
            currentRow = i;
            break;
        }
    }
    if (currentRow < 0) {
        LOG(QString("HasherCoordinator: discarding torrent evaluation for removed row %1")
            .arg(localPath));
        return;
    }
    Q_UNUSED(row);

    if (m_adbapi) {
        m_adbapi->replaceLocalFileTorrentMatches(localPath, matches);
    }
    updateRowTorrentTooltip(currentRow, matches);
    LOG(QString("HasherCoordinator: torrent evaluation completed for %1 (%2 match(es), mode=%3)")
        .arg(localPath).arg(matches.size()).arg(usedFallback ? "fallback" : "single-pass"));
}

void HasherCoordinator::updateRowTorrentTooltip(int row, const QList<TorrentMatchInfo> &matches)
{
    if (row < 0 || row >= m_hashes->rowCount()) {
        return;
    }
    QStringList lines;
    lines << QString("Torrents: %1 match%2")
                 .arg(matches.size())
                 .arg(matches.size() == 1 ? QString() : QString("es"));
    for (const TorrentMatchInfo &match : matches) {
        QString status;
        switch (match.matchStatus) {
        case 1: status = "exact v1"; break;
        case 2: status = "exact v2"; break;
        case 3: status = "assumed v1"; break;
        default: status = "unmatched"; break;
        }
        lines << QString("%1  %2  v1:%3  v2:%4")
                     .arg(status, match.torrentPath, match.infohashV1, match.infohashV2);
    }
    const QString tooltip = lines.join('\n');
    if (QTableWidgetItem *nameItem = m_hashes->item(row, 0)) {
        nameItem->setToolTip(tooltip);
    }
    if (QTableWidgetItem *pathItem = m_hashes->item(row, 2)) {
        pathItem->setToolTip(tooltip);
    }
}

void HasherCoordinator::onProgressUpdate(int threadId, int total, int done)
{
    // Update individual thread progress bar
    if (threadId >= 0 && threadId < m_threadProgressBars.size()) {
        QProgressBar *bar = m_threadProgressBars[threadId];
        bar->setMaximum(total);
        bar->setValue(done);
        // Show the progress bar if it's hidden (thread just became active)
        if (!bar->isVisible()) {
            bar->setVisible(true);
        }
    }
    
    // Update total progress
    // Calculate delta from last known progress for this thread
    int lastProgress = m_lastThreadProgress.value(threadId, 0);
    int delta = done - lastProgress;
    m_lastThreadProgress[threadId] = done;
    
    // Add delta to completed parts
    m_completedHashParts += delta;
    
    // Update total progress bar
    if (m_totalHashParts > 0) {
        m_progressTotal->setValue(m_completedHashParts);
        m_hashingProgress.updateProgress(delta);
    }
}

void HasherCoordinator::maybeEmitHashingFinished()
{
    if (!m_emitHashingFinishedPending) {
        return;
    }
    bool queueEmpty = false;
    {
        QMutexLocker locker(&m_deferredProcessingMutex);
        queueEmpty = m_pendingHashedFilesQueue.isEmpty();
    }
    if (!queueEmpty || m_hashedFilesProcessingTimer->isActive()) {
        return;
    }
    m_emitHashingFinishedPending = false;
    emit hashingFinished();
}

void HasherCoordinator::onHashingFinished()
{
    LOG("HasherCoordinator::onHashingFinished() - All hashing threads completed");
    
    m_buttonStart->setEnabled(true);
    m_buttonClear->setEnabled(true);
    
    // Reset progress bars
    m_progressTotal->setValue(0);
    m_progressTotal->setMaximum(1);
    m_progressTotal->setFormat("");
    m_progressTotalLabel->setText("");
    
    for (QProgressBar* bar : m_threadProgressBars) {
        bar->setValue(0);
        bar->setMaximum(1);
        bar->setVisible(false); // Hide thread progress bars when hashing is done
    }

    m_hasherThreadsFinished = true;
    m_emitHashingFinishedPending = true;
    maybeEmitHashingFinished();
}

void HasherCoordinator::provideNextFileToHash()
{
    // Thread-safe file assignment: only one thread can request a file at a time
    QMutexLocker locker(&m_fileRequestMutex);
    
    // Look through the hashes widget for the next file that needs hashing (progress="0" and no hash)
    for(int i=0; i<m_hashes->rowCount(); i++)
    {
        QString progress = m_hashes->item(i, 1)->text();
        QString existingHash = m_hashes->item(i, 9)->text();
        
        if(progress == "0" && existingHash.isEmpty())
        {
            QTableWidgetItem *pathItem = m_hashes->item(i, 2);
            const QString filePath = pathItem->text();
            qint64 fileSize = pathItem->data(Qt::UserRole).toLongLong();
            if (fileSize < 0) {
                const QFileInfo info(filePath);
                fileSize = info.exists() ? info.size() : 0;
            }
            if (QTableWidgetItem *progressItem = m_hashes->item(i, 1)) {
                progressItem->setText("0.1");
            } else {
                m_hashes->setItem(i, 1, new QTableWidgetItem("0.1"));
            }
            if (m_torrentWorker) {
                emit torrentPlanRequested(++m_nextTorrentRequestId, filePath, fileSize);
            } else if (!m_hasherThreadPool || !m_hasherThreadPool->addFile(filePath, TorrentHashPlan())) {
                if (QTableWidgetItem *progressItem = m_hashes->item(i, 1)) {
                    progressItem->setText("0");
                }
            }
            return;
        }
    }
    
    // No more files to hash, send empty string to signal completion
    if (m_hasherThreadPool) {
        m_hasherThreadPool->addFile(QString());
    }
}

void HasherCoordinator::onMarkWatchedStateChanged(Qt::CheckState state)
{
    switch(state)
    {
    case Qt::Unchecked:
        m_markWatched->setText("Mark watched (no change)");
        break;
    case Qt::PartiallyChecked:
        m_markWatched->setText("Mark watched (unwatched)");
        break;
    case Qt::Checked:
        m_markWatched->setText("Mark watched (watched)");
        break;
    }
}

void HasherCoordinator::setupHashingProgress(const QStringList &files)
{
    // Calculate total hash parts for all files
    m_totalHashParts = calculateTotalHashParts(files);
    m_completedHashParts = 0;
    m_lastThreadProgress.clear();
    
    // Reset progress bars
    m_progressTotal->setValue(0);
    m_progressTotal->setMaximum(m_totalHashParts);
    m_progressTotal->setFormat("%v/%m parts (%p%)");
    m_progressTotalLabel->setText(QString("Hashing %1 file(s)...").arg(files.size()));
    
    // Reset ProgressTracker
    m_hashingProgress.reset(m_totalHashParts);
    
    LOG(QString("Setup hashing progress: %1 files, %2 total parts").arg(files.size()).arg(m_totalHashParts));
}

int HasherCoordinator::calculateTotalHashParts(const QStringList &files)
{
    // Use cached row sizes where available to avoid stat'ing every file again.
    QHash<QString, qint64> cachedSizes;
    cachedSizes.reserve(m_hashes->rowCount());
    for (int i = 0; i < m_hashes->rowCount(); ++i) {
        QTableWidgetItem *pathItem = m_hashes->item(i, 2);
        if (!pathItem) {
            continue;
        }
        const qint64 size = pathItem->data(Qt::UserRole).toLongLong();
        if (size >= 0) {
            cachedSizes.insert(pathItem->text(), size);
        }
    }

    qint64 totalparts = 0;
    for(const QString &filepath : files)
    {
        qint64 size = cachedSizes.value(filepath, -1);
        if (size < 0) {
            size = QFileInfo(filepath).size();
        }
        totalparts += (size + 102399) / 102400;
    }
    return static_cast<int>(totalparts);
}

QStringList HasherCoordinator::getFilesNeedingHash()
{
    // TODO: Implement - extracted from Window::getFilesNeedingHash
    QStringList files;
    for(int i = 0; i < m_hashes->rowCount(); i++)
    {
        QString progress = m_hashes->item(i, 1)->text();
        if(progress == "0")
        {
            files.append(m_hashes->item(i, 2)->text());
        }
    }
    return files;
}

void HasherCoordinator::queueHashedFileForProcessing(const HashingTask &task)
{
    // NOTE: This method must be called from the main UI thread since it accesses QTimer
    // The signal/slot connection from DirectoryWatcher ensures this is the case
    QMutexLocker locker(&m_deferredProcessingMutex);
    m_pendingHashedFilesQueue.append(task);
    
    // Start timer if not already running (protected by mutex to prevent race conditions)
    // QTimer is thread-affine and must be accessed from the thread that created it
    if (!m_hashedFilesProcessingTimer->isActive()) {
        m_hashedFilesProcessingTimer->start();
    }
}

void HasherCoordinator::processPendingHashedFiles()
{
    const MainThreadPhaseGuard phaseGuard("HasherCoordinator::processPendingHashedFiles");
    QElapsedTimer tickTimer;
    tickTimer.start();

    // Extract a small batch of tasks from the queue
    QList<HashingTask> tasksToProcess;
    {
        QMutexLocker locker(&m_deferredProcessingMutex);

        // Take up to HASHED_FILES_BATCH_SIZE tasks from the queue.
        // Use takeLast() to avoid O(n) shifting on each removal (LIFO instead of FIFO).
        // Processing order doesn't matter - all tasks are independent API calls.
        int batchSize = qMin(HASHED_FILES_BATCH_SIZE, m_pendingHashedFilesQueue.size());
        tasksToProcess.reserve(batchSize);
        for (int i = 0; i < batchSize; ++i) {
            tasksToProcess.append(m_pendingHashedFilesQueue.takeLast());
        }
    }

    if (!tasksToProcess.isEmpty()) {
        // Batch all hash/size/status updates in one transaction instead of one
        // autocommit per file.
        QList<QPair<QString, QString>> pathHashPairs;
        QHash<QString, qint64> sizes;
        pathHashPairs.reserve(tasksToProcess.size());
        sizes.reserve(tasksToProcess.size());
        QList<QPair<qint64, QString>> sizeHashPairs;
        QStringList status2Paths;

        for (const HashingTask &task : tasksToProcess) {
            pathHashPairs.append(qMakePair(task.filePath(), task.hash()));
            sizes.insert(task.filePath(), task.fileSize());
            if (task.addToMylist()) {
                sizeHashPairs.append(qMakePair(task.fileSize(), task.hash()));
            }
        }

        m_adbapi->batchUpdateLocalFileHashesWithSizes(pathHashPairs, sizes, 1);

        QMap<QString, std::bitset<2>> identifyResults;
        if (!sizeHashPairs.isEmpty()) {
            identifyResults = m_adbapi->batchLocalIdentify(sizeHashPairs);
        }

        // Wrap all per-file API packet inserts in one transaction so SQLite
        // does not fsync once per packet (the previous per-file bottleneck).
        const bool inTransaction = m_adbapi->beginTransaction();

        // Process tasks outside the mutex lock, with a time budget so a batch
        // can never monopolize the main loop. Unprocessed tasks go back to the
        // queue for the next tick.
        int processedCount = 0;
        int nextTaskIndex = 0;
        for (; nextTaskIndex < tasksToProcess.size(); ++nextTaskIndex) {
            const HashingTask &task = tasksToProcess[nextTaskIndex];
            const int row = task.rowIndex();
            if (row < 0 || row >= m_hashes->rowCount()) {
                m_torrentResults.remove(task.filePath());
                processedCount++;
                continue;
            }

            const TorrentHashResult torrentResult = m_torrentResults.take(task.filePath());
            if (m_torrentWorker && !m_pendingTorrentEvaluations.contains(task.filePath())) {
                m_pendingTorrentEvaluations.insert(task.filePath());
                emit torrentEvaluateRequested(++m_nextTorrentRequestId, row,
                                              task.filePath(), task.fileSize(),
                                              torrentResult);
            }

            // Mark as hashed in UI (use pre-allocated color object)
            if (QTableWidgetItem *nameItem = m_hashes->item(row, 0)) {
                nameItem->setBackground(m_hashedFileColor);
            }
            if (QTableWidgetItem *progressItem = m_hashes->item(row, 1)) {
                progressItem->setText("1");
            } else {
                m_hashes->setItem(row, 1, new QTableWidgetItem("1"));
            }

            if (!task.addToMylist()) {
                LOG(QString("Skipping API processing for already-hashed file: %1 (addToMylist=false)").arg(task.filename()));
                processedCount++;
                if (tickTimer.elapsed() >= HASHED_FILES_TIME_BUDGET_MS) {
                    nextTaskIndex++;
                    break;
                }
                continue;
            }

            const QString key = QString("%1:%2").arg(task.fileSize()).arg(task.hash());
            const std::bitset<2> li = identifyResults.value(key);

            // Update UI with LocalIdentify results
            m_hashes->item(row, 3)->setText(QString((li[AniDBApi::LI_FILE_IN_DB])?"1":"0"));

            QString tag;
            if (li[AniDBApi::LI_FILE_IN_DB] == 0) {
                tag = m_adbapi->File(task.fileSize(), task.hash());
                m_hashes->item(row, 5)->setText(tag);
                // File info not in local DB yet - File() API call queued to fetch from AniDB
                // Status will be updated to 2 when subsequent MylistAdd completes (via UpdateLocalPath)
            } else {
                m_hashes->item(row, 5)->setText("0");
                // File is in local DB (previously fetched from AniDB)
                // Collect for one batched status update below.
                status2Paths.append(task.filePath());
            }

            m_hashes->item(row, 4)->setText(QString((li[AniDBApi::LI_FILE_IN_MYLIST])?"1":"0"));
            if (li[AniDBApi::LI_FILE_IN_MYLIST] == 0) {
                // Use settings from the task
                int markWatched = task.useUserSettings() ? task.markWatchedState() : Qt::Unchecked;
                int fileState = task.useUserSettings() ? task.fileState() : 1;
                tag = m_adbapi->MylistAdd(task.fileSize(), task.hash(), markWatched, fileState, m_storage->text());
                m_hashes->item(row, 6)->setText(tag);
                // Status will be updated when MylistAdd completes (via UpdateLocalPath)
            } else {
                m_hashes->item(row, 6)->setText("0");
                // File already in mylist - link the local_file and update status
                int lid = m_adbapi->LinkLocalFileToMylist(task.fileSize(), task.hash(), task.filePath());
                if (lid > 0) {
                    LOG(QString("Already-hashed file linked to mylist, emitting signal for lid=%1").arg(lid));
                    emit fileLinkedToMylist(lid);
                } else {
                    status2Paths.append(task.filePath());
                }
            }
            processedCount++;

            if (nextTaskIndex + 1 < tasksToProcess.size()
                && tickTimer.elapsed() >= HASHED_FILES_TIME_BUDGET_MS) {
                nextTaskIndex++;
                break;
            }
        }

        if (inTransaction) {
            if (!m_adbapi->commitTransaction()) {
                LOG("HasherCoordinator: failed to commit deferred packet transaction, rolling back");
                m_adbapi->rollbackTransaction();
            }
        }

        if (nextTaskIndex < tasksToProcess.size()) {
            QMutexLocker locker(&m_deferredProcessingMutex);
            for (int i = nextTaskIndex; i < tasksToProcess.size(); ++i) {
                m_pendingHashedFilesQueue.append(tasksToProcess[i]);
            }
        }

        if (!status2Paths.isEmpty()) {
            m_adbapi->batchUpdateLocalFileStatus(status2Paths, 2);
        }

        const qint64 elapsedMs = tickTimer.elapsed();
        if (elapsedMs >= 100) {
            int remaining = 0;
            {
                QMutexLocker locker(&m_deferredProcessingMutex);
                remaining = m_pendingHashedFilesQueue.size();
            }
            LOG(QString("HasherCoordinator: deferred tick processed %1/%2 file(s) in %3 ms (%4 remaining)")
                .arg(processedCount).arg(tasksToProcess.size()).arg(elapsedMs).arg(remaining));
        }
    }
    
    // Check if queue is empty and stop timer if so
    {
        QMutexLocker locker(&m_deferredProcessingMutex);
        if (m_pendingHashedFilesQueue.isEmpty()) {
            m_hashedFilesProcessingTimer->stop();
            if (!tasksToProcess.isEmpty()) {
                LOG("Finished processing all already-hashed files");
            }
        }
    }

    maybeEmitHashingFinished();
}
