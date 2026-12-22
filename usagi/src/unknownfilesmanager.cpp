#include "unknownfilesmanager.h"
#include "anidbapi.h"
#include "hashercoordinator.h"
#include "logger.h"
#include "window.h"  // For unknown_files_ class definition
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QScrollBar>
#include <QHeaderView>
#include <QSet>
#include <QAbstractItemModel>
#include <algorithm>

UnknownFilesManager::UnknownFilesManager(AniDBApi *api, HasherCoordinator *hasherCoord, QObject *parent)
    : QObject(parent)
    , m_api(api)
    , m_hasherCoordinator(hasherCoord)
    , m_containerWidget(nullptr)
    , m_tableWidget(nullptr)
    , m_titleLabel(nullptr)
{
    createUI();
}

UnknownFilesManager::~UnknownFilesManager()
{
    // Container widget will be deleted by Qt's parent-child system
}

void UnknownFilesManager::createUI()
{
    // Create the table widget using unknown_files_ custom class
    m_tableWidget = new unknown_files_();
    m_tableWidget->setColumnCount(4);
    m_tableWidget->setHorizontalHeaderLabels({"Filename", "Anime", "Episode", "Actions"});
    m_tableWidget->horizontalHeader()->setStretchLastSection(false);
    m_tableWidget->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_tableWidget->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Interactive);
    m_tableWidget->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Interactive);
    m_tableWidget->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    m_tableWidget->setColumnWidth(1, 250);
    m_tableWidget->setColumnWidth(2, 120);
    m_tableWidget->setColumnWidth(3, 360);
    m_tableWidget->setMinimumHeight(60);
    m_tableWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    m_tableWidget->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_tableWidget->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_tableWidget->setEditTriggers(QAbstractItemView::NoEditTriggers);
    
    // Create the title label
    m_titleLabel = new QLabel("Unknown Files (not in AniDB database):");
    m_titleLabel->setObjectName("unknownFilesLabel");
    m_titleLabel->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    
    // Create the container widget with layout
    m_containerWidget = new QWidget();
    m_containerWidget->setObjectName("unknownFilesContainer");
    m_containerWidget->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    
    QVBoxLayout *layout = new QVBoxLayout(m_containerWidget);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_titleLabel, 0);
    layout->addWidget(m_tableWidget, 1);
    
    // Initially hide the container
    m_containerWidget->hide();
}

void UnknownFilesManager::setAnimeTitlesCache(const QStringList& titles, const QMap<QString, int>& titleToAid)
{
    m_cachedAnimeTitles = titles;
    m_cachedTitleToAid = titleToAid;
}

void UnknownFilesManager::setUpdatesEnabled(bool enable)
{
    m_tableWidget->setUpdatesEnabled(enable);
}

void UnknownFilesManager::setBulkInsert(bool enable)
{
    m_tableWidget->setBulkInsert(enable);
}

int UnknownFilesManager::findRowByFilepath(const QString& filepath) const
{
    for(int i = 0; i < m_tableWidget->rowCount(); ++i) {
        QTableWidgetItem *item = m_tableWidget->item(i, 0);
        if(item && item->toolTip() == filepath) {
            return i;
        }
    }
    return -1;
}

void UnknownFilesManager::reindexFilesData(int removedRow)
{
    QMap<int, LocalFileInfo> newMap;
    for(auto it = m_filesData.begin(); it != m_filesData.end(); ++it)
    {
        int oldRow = it.key();
        if(oldRow > removedRow) {
            newMap[oldRow - 1] = it.value();
        } else {
            newMap[oldRow] = it.value();
        }
    }
    m_filesData = newMap;
}

bool UnknownFilesManager::eventFilter(QObject *watched, QEvent *event)
{
    if (event->type() == QEvent::FocusIn) {
        QLineEdit *edit = qobject_cast<QLineEdit *>(watched);
        if (edit && !edit->completer() && !m_cachedAnimeTitles.isEmpty()) {
            QCompleter *completer = new QCompleter(m_cachedAnimeTitles, edit);
            completer->setCaseSensitivity(Qt::CaseInsensitive);
            completer->setFilterMode(Qt::MatchContains);
            edit->setCompleter(completer);
            edit->removeEventFilter(this);
        }
    }
    return QObject::eventFilter(watched, event);
}

void UnknownFilesManager::insertFile(const QString& filename, const QString& filepath, const QString& hash, qint64 size, bool verifyExists)
{
    // Check if file exists before adding to table
    if (verifyExists && !QFile::exists(filepath)) {
        LOG(QString("Skipping missing file, not adding to unknown files: %1").arg(filepath));
        return;
    }
    
    // Show the container if hidden
    if(m_containerWidget->isHidden()) {
        m_containerWidget->show();
    }
    
    int row = m_tableWidget->rowCount();
    m_tableWidget->insertRow(row);
    
    // Column 0: Filename
    QTableWidgetItem *filenameItem = new QTableWidgetItem(filename);
    filenameItem->setToolTip(filepath);
    m_tableWidget->setItem(row, 0, filenameItem);
    
    // Column 1: Anime search field (QLineEdit with autocomplete)
    QLineEdit *animeSearch = new QLineEdit();
    animeSearch->setPlaceholderText("Search anime title...");
    
    // Defer autocomplete model creation until this cell is focused; creating
    // a QCompleter with ~90k titles for every row is extremely expensive.
    if (!m_cachedAnimeTitles.isEmpty()) {
        animeSearch->installEventFilter(this);
    }
    
    m_tableWidget->setCellWidget(row, 1, animeSearch);
    
    // Column 2: Episode input (QLineEdit with manual entry)
    QLineEdit *episodeInput = new QLineEdit();
    episodeInput->setPlaceholderText("Enter episode number...");
    episodeInput->setEnabled(false);
    m_tableWidget->setCellWidget(row, 2, episodeInput);
    
    // Column 3: Action buttons
    QWidget *actionContainer = new QWidget();
    QHBoxLayout *actionLayout = new QHBoxLayout(actionContainer);
    actionLayout->setContentsMargins(2, 2, 2, 2);
    actionLayout->setSpacing(4);
    
    QPushButton *bindButton = new QPushButton("Bind");
    bindButton->setEnabled(false);
    bindButton->setProperty("filepath", filepath);
    
    QPushButton *notAnimeButton = new QPushButton("Not Anime");
    notAnimeButton->setProperty("filepath", filepath);
    
    QPushButton *recheckButton = new QPushButton("Re-check");
    recheckButton->setProperty("filepath", filepath);
    recheckButton->setToolTip("Re-validate this file against AniDB (in case it was added since last check)");
    
    QPushButton *deleteButton = new QPushButton("Delete");
    deleteButton->setProperty("filepath", filepath);
    deleteButton->setToolTip("Delete this file from the filesystem");
    deleteButton->setStyleSheet("QPushButton { color: red; }");
    
    actionLayout->addWidget(bindButton);
    actionLayout->addWidget(notAnimeButton);
    actionLayout->addWidget(recheckButton);
    actionLayout->addWidget(deleteButton);
    actionContainer->setLayout(actionLayout);
    
    m_tableWidget->setCellWidget(row, 3, actionContainer);
    
    // Store file data
    LocalFileInfo fileInfo(filename, filepath, hash, size);
    fileInfo.setSelectedAid(-1);
    fileInfo.setSelectedEid(-1);
    m_filesData[row] = fileInfo;
    
    // Connect anime search changes
    connect(animeSearch, &QLineEdit::textChanged, this, [this, filepath, animeSearch, episodeInput, bindButton]() {
        onAnimeSearchChanged(filepath, animeSearch->text(), episodeInput, bindButton);
    });
    
    // Connect episode input changes
    connect(episodeInput, &QLineEdit::textChanged, this, [this, filepath, episodeInput, bindButton]() {
        onEpisodeInputChanged(filepath, episodeInput->text().trimmed(), bindButton);
    });
    
    // Connect bind button
    connect(bindButton, &QPushButton::clicked, this, [this, filepath, episodeInput]() {
        int currentRow = findRowByFilepath(filepath);
        if(currentRow >= 0) {
            onBindClicked(currentRow, episodeInput->text().trimmed());
        }
    });
    
    // Connect "Not Anime" button
    connect(notAnimeButton, &QPushButton::clicked, this, [this, filepath]() {
        LOG("Not Anime button clicked");
        LOG(QString("Not Anime button filepath: %1").arg(filepath));
        
        int currentRow = findRowByFilepath(filepath);
        LOG(QString("Not Anime button found row: %1").arg(currentRow));
        
        if(currentRow >= 0) {
            onNotAnimeClicked(currentRow);
        } else {
            LOG("ERROR: Could not find row for filepath");
        }
    });
    
    // Connect "Re-check" button
    connect(recheckButton, &QPushButton::clicked, this, [this, filepath]() {
        LOG("Re-check button clicked");
        LOG(QString("Re-check button filepath: %1").arg(filepath));
        
        int currentRow = findRowByFilepath(filepath);
        LOG(QString("Re-check button found row: %1").arg(currentRow));
        
        if(currentRow >= 0) {
            onRecheckClicked(currentRow);
        } else {
            LOG("ERROR: Could not find row for filepath");
        }
    });
    
    // Connect "Delete" button
    connect(deleteButton, &QPushButton::clicked, this, [this, filepath]() {
        LOG("Delete button clicked");
        LOG(QString("Delete button filepath: %1").arg(filepath));
        
        int currentRow = findRowByFilepath(filepath);
        LOG(QString("Delete button found row: %1").arg(currentRow));
        
        if(currentRow >= 0) {
            onDeleteClicked(currentRow);
        } else {
            LOG("ERROR: Could not find row for filepath");
        }
    });

    m_tableWidget->applyCellWidgetVisibilityForRow(row);
}

void UnknownFilesManager::onAnimeSearchChanged(const QString& filepath, const QString& searchText, 
                                               QLineEdit* episodeInput, QPushButton* bindButton)
{
    int currentRow = findRowByFilepath(filepath);
    if(currentRow < 0 || !m_filesData.contains(currentRow)) {
        return;
    }
    
    // Check if the text matches a valid anime from autocomplete
    if(m_cachedTitleToAid.contains(searchText))
    {
        int aid = m_cachedTitleToAid[searchText];
        m_filesData[currentRow].setSelectedAid(aid);
        
        // Enable episode input
        episodeInput->setEnabled(true);
        episodeInput->setPlaceholderText("Enter episode number (e.g., 1, S1, etc.)...");
    }
    else
    {
        // Clear episode selection if anime is not valid
        episodeInput->clear();
        episodeInput->setEnabled(false);
        episodeInput->setPlaceholderText("Select anime first...");
        bindButton->setEnabled(false);
        m_filesData[currentRow].setSelectedAid(-1);
    }
}

void UnknownFilesManager::onEpisodeInputChanged(const QString& filepath, const QString& episodeText, 
                                                QPushButton* bindButton)
{
    int currentRow = findRowByFilepath(filepath);
    if(currentRow < 0 || !m_filesData.contains(currentRow)) {
        return;
    }
    
    if(!episodeText.isEmpty() && m_filesData[currentRow].selectedAid() > 0)
    {
        bindButton->setEnabled(true);
    }
    else
    {
        bindButton->setEnabled(false);
    }
}

void UnknownFilesManager::onBindClicked(int row, const QString& epno)
{
    if(!m_filesData.contains(row))
    {
        LOG(QString("Error: Unknown file data not found for row %1").arg(row));
        return;
    }
    
    LocalFileInfo &fileInfo = m_filesData[row];
    
    if(fileInfo.selectedAid() <= 0)
    {
        LOG(QString("Error: Invalid anime selection for row %1").arg(row));
        QMessageBox::warning(nullptr, "Invalid Selection", "Please select an anime before binding.");
        return;
    }
    
    if(epno.isEmpty())
    {
        LOG(QString("Error: Empty episode number for row %1").arg(row));
        QMessageBox::warning(nullptr, "Invalid Episode", "Please enter an episode number.");
        return;
    }
    
    LOG(QString("Binding unknown file: %1 to anime %2, episode %3")
        .arg(fileInfo.filename())
        .arg(fileInfo.selectedAid())
        .arg(epno));
    
    // Prepare the "other" field with file details
    QString otherField = QString("File: %1\nHash: %2\nSize: %3")
        .arg(fileInfo.filename(), fileInfo.hash())
        .arg(fileInfo.size());
    
    // Truncate if too long (limit to 100 chars for API compatibility)
    if(otherField.length() > 100)
    {
        otherField = otherField.left(97) + "...";
        LOG(QString("Truncated 'other' field to 100 chars for API compatibility"));
    }
    
    // Add to mylist via API using generic parameter
    if(m_api->LoggedIn())
    {
        LOG(QString("Adding unknown file to mylist using generic: aid=%1, epno=%2")
            .arg(fileInfo.selectedAid())
            .arg(epno));
        
        // Use reasonable defaults for unknown files
        int viewed = -1; // no change
        int state = 1; // Internal (HDD)
        QString storageStr = "";
        
        m_api->MylistAddGeneric(fileInfo.selectedAid(), epno, viewed, state, storageStr, otherField);
        
        // Mark the file in local_files as bound to anime (binding_status 1)
        m_api->UpdateLocalFileBindingStatus(fileInfo.filepath(), 1);
        
        // Remove from unknown files widget after successful binding
        m_tableWidget->removeRow(row);
        m_filesData.remove(row);
        reindexFilesData(row);
        
        // Hide the widget if no more unknown files
        if(m_tableWidget->rowCount() == 0)
        {
            m_containerWidget->hide();
        }
        
        LOG(QString("Successfully bound unknown file to anime %1, episode %2")
            .arg(fileInfo.selectedAid())
            .arg(epno));
    }
    else
    {
        QMessageBox::warning(nullptr, "Cannot Add", 
            "Please enable 'Add file(s) to MyList' and ensure you are logged in.");
    }
}

QList<int> UnknownFilesManager::actionTargetRows(int clickedRow) const
{
    QList<int> selectedRows;
    if (m_tableWidget->selectionModel()) {
        const QModelIndexList selectedIndexes =
            m_tableWidget->selectionModel()->selectedRows();
        for (const QModelIndex &index : selectedIndexes) {
            const int row = index.row();
            if (row >= 0 && row < m_tableWidget->rowCount() &&
                m_filesData.contains(row)) {
                selectedRows.append(row);
            }
        }
    }

    std::sort(selectedRows.begin(), selectedRows.end());
    selectedRows.erase(std::unique(selectedRows.begin(), selectedRows.end()),
                       selectedRows.end());

    // A button click on any row that is part of the current selection applies
    // the action to the whole selection. A click outside the selection keeps
    // the original single-row behavior.
    if (clickedRow >= 0 && selectedRows.contains(clickedRow)) {
        return selectedRows;
    }
    if (clickedRow >= 0 && clickedRow < m_tableWidget->rowCount() &&
        m_filesData.contains(clickedRow)) {
        return QList<int>{clickedRow};
    }
    return {};
}

void UnknownFilesManager::removeFileRows(const QList<int>& rows)
{
    QList<int> uniqueRows;
    QSet<int> removedSet;
    for (int row : rows) {
        if (row >= 0 && row < m_tableWidget->rowCount() &&
            m_filesData.contains(row) && !removedSet.contains(row)) {
            removedSet.insert(row);
            uniqueRows.append(row);
        }
    }
    if (uniqueRows.isEmpty()) {
        return;
    }

    std::sort(uniqueRows.begin(), uniqueRows.end());

    // Save scroll position before removing rows.
    const int scrollPos = m_tableWidget->verticalScrollBar()->value();

    const bool updatesWereEnabled = m_tableWidget->updatesEnabled();
    m_tableWidget->setUpdatesEnabled(false);

    // Remove cell widgets explicitly and hide them immediately so no stale
    // row widgets remain visible while the model rows are being removed.
    for (int row : uniqueRows) {
        for (int col = 0; col < m_tableWidget->columnCount(); ++col) {
            if (m_tableWidget->cellWidget(row, col)) {
                m_tableWidget->removeCellWidget(row, col);
            }
        }
    }

    // Remove contiguous ranges from highest to lowest in a single model call
    // per range. Calling removeRow() once per row is O(n^2) for large
    // multi-row selections and blocks the UI thread for many seconds.
    QList<QPair<int, int>> ranges;  // (start row, count), ascending
    int rangeStart = uniqueRows.first();
    int rangeEnd = rangeStart;
    for (int i = 1; i < uniqueRows.size(); ++i) {
        const int row = uniqueRows.at(i);
        if (row == rangeEnd + 1) {
            rangeEnd = row;
        } else {
            ranges.append(qMakePair(rangeStart, rangeEnd - rangeStart + 1));
            rangeStart = row;
            rangeEnd = row;
        }
    }
    ranges.append(qMakePair(rangeStart, rangeEnd - rangeStart + 1));

    QAbstractItemModel *model = m_tableWidget->model();
    for (auto it = ranges.crbegin(); it != ranges.crend(); ++it) {
        model->removeRows(it->first, it->second);
    }

    // Compact the row-indexed data map once after all removals.
    QMap<int, LocalFileInfo> newMap;
    int newRow = 0;
    for (auto it = m_filesData.constBegin(); it != m_filesData.constEnd(); ++it) {
        if (!removedSet.contains(it.key())) {
            newMap.insert(newRow++, it.value());
        }
    }
    m_filesData = newMap;

    if (updatesWereEnabled) {
        m_tableWidget->setUpdatesEnabled(true);
    }

    m_tableWidget->verticalScrollBar()->setValue(scrollPos);

    if (m_tableWidget->rowCount() == 0) {
        m_containerWidget->hide();
    }
}

void UnknownFilesManager::onNotAnimeClicked(int row)
{
    const QList<int> rows = actionTargetRows(row);
    if (rows.isEmpty()) {
        LOG(QString("Error: Unknown file data not found for row %1").arg(row));
        return;
    }

    QList<LocalFileInfo> files;
    files.reserve(rows.size());
    for (int targetRow : rows) {
        files.append(m_filesData.value(targetRow));
    }

    QStringList filepaths;
    filepaths.reserve(files.size());
    for (const LocalFileInfo &fileInfo : files) {
        filepaths.append(fileInfo.filepath());
    }

    if (files.size() == 1) {
        LOG(QString("Marking file as not anime: %1").arg(files.first().filename()));
    } else {
        LOG(QString("Marking %1 files as not anime").arg(files.size()));
    }

    // Mark the files in local_files as not anime (binding_status 2) in one
    // transaction instead of one autocommit UPDATE per file.
    if (m_api) {
        m_api->batchUpdateLocalFileBindingStatus(filepaths, 2);
    }

    removeFileRows(rows);

    if (files.size() == 1) {
        LOG(QString("Marked file as not anime: %1").arg(files.first().filename()));
    } else {
        LOG(QString("Marked %1 files as not anime").arg(files.size()));
    }
}

void UnknownFilesManager::onRecheckClicked(int row)
{
    const QList<int> rows = actionTargetRows(row);
    if (rows.isEmpty()) {
        LOG(QString("Error: Unknown file data not found for row %1").arg(row));
        return;
    }

    for (int targetRow : rows) {
        const LocalFileInfo fileInfo = m_filesData.value(targetRow);

        LOG(QString("Re-checking file against AniDB: %1").arg(fileInfo.filename()));
        LOG(QString("Hash: %1, Size: %2").arg(fileInfo.hash()).arg(fileInfo.size()));

        // Emit signal to add file to hashes table for checking
        QFileInfo qFileInfo(fileInfo.filepath());
        emit fileNeedsHashing(qFileInfo, Qt::Unchecked, fileInfo.hash());

        if (m_api) {
            Qt::CheckState markWatched = Qt::Unchecked;
            int fileState = 0;
            QString storage;
            if (m_hasherCoordinator) {
                if (m_hasherCoordinator->getMarkWatched()) {
                    markWatched = m_hasherCoordinator->getMarkWatched()->checkState();
                }
                if (m_hasherCoordinator->getHasherFileState()) {
                    fileState = m_hasherCoordinator->getHasherFileState()->currentIndex();
                }
                if (m_hasherCoordinator->getStorage()) {
                    storage = m_hasherCoordinator->getStorage()->text();
                }
            }

            // Call MylistAdd API with the hash and size
            QString tag = m_api->MylistAdd(fileInfo.size(), fileInfo.hash(),
                                           markWatched, fileState, storage);

            LOG(QString("Sent re-check request with tag: %1").arg(tag));
            LOG(QString("Re-check initiated for file: %1").arg(fileInfo.filename()));
        }
    }

    // Request hasher to start if not already running
    emit requestStartHasher();
}

void UnknownFilesManager::onDeleteClicked(int row)
{
    const QList<int> rows = actionTargetRows(row);
    if (rows.isEmpty()) {
        LOG(QString("Error: Unknown file data not found for row %1").arg(row));
        return;
    }

    QList<LocalFileInfo> files;
    files.reserve(rows.size());
    for (int targetRow : rows) {
        files.append(m_filesData.value(targetRow));
    }

    const bool multiple = files.size() > 1;

    LOG(QString("Delete button clicked for %1 file(s)").arg(files.size()));
    if (!multiple) {
        LOG(QString("Delete button clicked for file: %1").arg(files.first().filename()));
    }

    QString questionText;
    if (!multiple) {
        questionText = QString("Are you sure you want to permanently delete this file?\n\n"
                               "File: %1\n\n"
                               "This action cannot be undone!")
                           .arg(files.first().filename());
    } else {
        QStringList names;
        const int maxListed = 10;
        for (int i = 0; i < files.size() && i < maxListed; ++i) {
            names.append(files.at(i).filename());
        }
        QString fileList = names.join("\n");
        if (files.size() > maxListed) {
            fileList += QString("\n... and %1 more").arg(files.size() - maxListed);
        }
        questionText = QString("Are you sure you want to permanently delete these %1 files?\n\n"
                               "%2\n\n"
                               "This action cannot be undone!")
                           .arg(files.size())
                           .arg(fileList);
    }

    // Show confirmation dialog
    QMessageBox::StandardButton reply = QMessageBox::question(
        nullptr,
        "Confirm File Deletion",
        questionText,
        QMessageBox::Yes | QMessageBox::No,
        QMessageBox::No
    );

    if (reply != QMessageBox::Yes) {
        LOG(QString("File deletion cancelled by user for %1 file(s)").arg(files.size()));
        return;
    }

    QList<int> rowsToRemove;
    QStringList deletedNames;
    QStringList deletedPaths;
    QStringList missingNames;
    QStringList failedErrors;

    for (int i = 0; i < rows.size(); ++i) {
        const int targetRow = rows.at(i);
        const LocalFileInfo &fileInfo = files.at(i);

        // Attempt to delete the physical file
        QFile file(fileInfo.filepath());
        if (!file.exists()) {
            LOG(QString("Error: File does not exist: %1").arg(fileInfo.filepath()));
            missingNames.append(fileInfo.filename());
            rowsToRemove.append(targetRow);
            continue;
        }

        if (file.remove()) {
            if (!multiple) {
                LOG(QString("Successfully deleted file: %1").arg(fileInfo.filepath()));
            }
            deletedPaths.append(fileInfo.filepath());
            deletedNames.append(fileInfo.filename());
            rowsToRemove.append(targetRow);
        } else {
            LOG(QString("Error: Failed to delete file: %1").arg(fileInfo.filepath()));
            failedErrors.append(QString("%1\n\nError: %2")
                                    .arg(fileInfo.filepath(), file.errorString()));
        }
    }

    // Update database to mark deleted files as deleted (status 4) in one
    // transaction rather than one autocommit UPDATE per file.
    if (m_api && !deletedPaths.isEmpty()) {
        m_api->batchUpdateLocalFileStatus(deletedPaths, 4);
    }

    removeFileRows(rowsToRemove);

    if (!multiple) {
        if (!missingNames.isEmpty()) {
            QMessageBox::warning(nullptr, "File Not Found",
                QString("The file no longer exists:\n%1").arg(missingNames.first()));
        } else if (!failedErrors.isEmpty()) {
            QMessageBox::critical(nullptr, "Delete Failed",
                QString("Failed to delete file:\n%1").arg(failedErrors.first()));
        } else if (!deletedNames.isEmpty()) {
            QMessageBox::information(nullptr, "File Deleted",
                QString("File successfully deleted:\n%1").arg(deletedNames.first()));
        }
        return;
    }

    if (!deletedNames.isEmpty() || !missingNames.isEmpty()) {
        QStringList lines;
        if (!deletedNames.isEmpty()) {
            lines.append(QString("Successfully deleted %1 file(s):").arg(deletedNames.size()));
            for (const QString &name : deletedNames) {
                lines.append(name);
            }
        }
        if (!missingNames.isEmpty()) {
            lines.append(QString("Removed %1 missing file(s) from the list:").arg(missingNames.size()));
            for (const QString &name : missingNames) {
                lines.append(name);
            }
        }
        QMessageBox::information(nullptr, "Files Deleted", lines.join("\n"));
    }
    if (!failedErrors.isEmpty()) {
        QMessageBox::critical(nullptr, "Delete Failed",
            QString("Failed to delete %1 file(s):\n%2")
                .arg(failedErrors.size())
                .arg(failedErrors.join("\n\n")));
    }
}

void UnknownFilesManager::removeFileByPath(const QString& filepath, int fromRow)
{
    int row = (fromRow >= 0) ? fromRow : findRowByFilepath(filepath);
    
    if(row < 0) {
        return;  // File not found
    }
    
    // Save scroll position
    int scrollPos = m_tableWidget->verticalScrollBar()->value();
    
    // Disconnect all button signals for this row
    QWidget *cellWidget = m_tableWidget->cellWidget(row, 3);
    if (cellWidget) {
        QList<QPushButton*> buttons = cellWidget->findChildren<QPushButton*>();
        for (QPushButton* btn : buttons) {
            disconnect(btn, nullptr, this, nullptr);
        }
    }
    
    // Remove from UI
    m_tableWidget->removeRow(row);
    m_filesData.remove(row);
    reindexFilesData(row);
    
    // Restore scroll position
    m_tableWidget->verticalScrollBar()->setValue(scrollPos);
    
    // Hide container if empty
    if(m_tableWidget->rowCount() == 0)
    {
        m_containerWidget->hide();
    }
}

int UnknownFilesManager::rescanAndFilterFiles()
{
    if (!m_hasherCoordinator) {
        LOG("Error: HasherCoordinator not available for filter check");
        return 0;
    }
    
    LOG("Re-scanning unknown files with current filter settings...");
    
    int removedCount = 0;
    QList<QString> filesToRemove;
    
    // First pass: collect files to remove (avoid modifying while iterating)
    for (int row = 0; row < m_tableWidget->rowCount(); ++row) {
        if (!m_filesData.contains(row)) {
            // Data synchronization issue - log for debugging
            LOG(QString("Warning: Row %1 exists in table but not in filesData map").arg(row));
            continue;
        }
        
        const LocalFileInfo &fileInfo = m_filesData[row];
        QString filepath = fileInfo.filepath();
        
        // Check if file should be filtered based on current settings
        if (m_hasherCoordinator->shouldFilterFile(filepath)) {
            QString filename = fileInfo.filename();
            LOG(QString("Marking filtered file for removal: %1").arg(filename));
            filesToRemove.append(filepath);
        }
    }
    
    // Second pass: remove the marked files
    if (!filesToRemove.isEmpty()) {
        // Disable table updates during batch removal for performance
        m_tableWidget->setUpdatesEnabled(false);
        
        for (const QString &filepath : filesToRemove) {
            removeFileByPath(filepath);
        }
        
        // Re-enable table updates
        m_tableWidget->setUpdatesEnabled(true);
        
        removedCount = filesToRemove.size();
    }
    
    if (removedCount > 0) {
        LOG(QString("Re-scan complete: removed %1 file(s) matching filter patterns").arg(removedCount));
    } else {
        LOG("Re-scan complete: no files matched filter patterns");
    }
    
    return removedCount;
}

int UnknownFilesManager::removeMissingFiles()
{
    LOG("Scanning unknown files for missing files...");
    
    int removedCount = 0;
    QList<QString> filesToRemove;
    
    // First pass: collect missing files by iterating over the data map
    // (not row indices, as rows may not match map keys after removals)
    for(auto it = m_filesData.constBegin(); it != m_filesData.constEnd(); ++it)
    {
        const LocalFileInfo &fileInfo = it.value();
        QString filepath = fileInfo.filepath();
        
        // Check if file exists on filesystem
        if (!QFile::exists(filepath)) {
            QString filename = fileInfo.filename();
            LOG(QString("Found missing file: %1").arg(filename));
            filesToRemove.append(filepath);
        }
    }
    
    // Second pass: remove the missing files
    if (!filesToRemove.isEmpty()) {
        // Disable table updates during batch removal for performance
        m_tableWidget->setUpdatesEnabled(false);
        
        for (const QString &filepath : filesToRemove) {
            removeFileByPath(filepath);
        }
        
        // Re-enable table updates
        m_tableWidget->setUpdatesEnabled(true);
        
        removedCount = filesToRemove.size();
    }
    
    if (removedCount > 0) {
        LOG(QString("Scan complete: auto-removed %1 missing file(s)").arg(removedCount));
    } else {
        LOG("Scan complete: all files exist on filesystem");
    }
    
    return removedCount;
}
