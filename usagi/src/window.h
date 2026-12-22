#ifndef WINDOW_H
#define WINDOW_H
#include <QtWidgets/QWidget>
#include <QtGui/QColor>
#include <QtGui/QBrush>
#include <QtGui/QPixmap>
#include <QtGui/QKeyEvent>
#include <QtGui/QCloseEvent>
#include <QtAlgorithms>
#include <QRegularExpression>
#include <QMutex>
#include <QProcess>
#include <QDateTime>
#include <QDir>
#include <QtNetwork/QNetworkAccessManager>
#include <QtNetwork/QNetworkRequest>
#include <QtNetwork/QNetworkReply>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QBoxLayout>
#include <QtWidgets/QTextEdit>
#include <QtWidgets/QPlainTextEdit>
#include <QtWidgets/QProgressBar>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QListView>
#include <QtWidgets/QTreeWidget>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QCompleter>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QDoubleSpinBox>
#include <QtWidgets/QSystemTrayIcon>
#include <QtWidgets/QMenu>
#include <QtWidgets/QGroupBox>
#include <QXmlStreamReader>
#include <QThread>
#include <functional>
#include "hash/ed2k.h"
#include "anidbapi.h"
#include "epno.h"
#include "aired.h"
#include "playbackmanager.h"
#include "animecard.h"
#include "flowlayout.h"
#include "virtualflowlayout.h"
#include "mylistcardmanager.h"
#include "mylistfiltersidebar.h"
#include "watchsessionmanager.h"
#include "uicolors.h"
#include "localfileinfo.h"
#include "progresstracker.h"
#include "hashingtask.h"
#include "animemetadatacache.h"
#include "animefilter.h"
#include "backgrounddatabaseworker.h"
#include "hashercoordinator.h"
#include "trayiconmanager.h"
#include "unknownfilesmanager.h"
#include "currentchoicewidget.h"
#include "deletionlockmanager.h"
#include "factorweightlearner.h"
#include "hybriddeletionclassifier.h"
#include "deletionqueue.h"
#include "deletionhistorymanager.h"
//#include "hasherthread.h"

// Forward declarations
class MyListCardManager;
class VirtualFlowLayout;
class WatchSessionManager;
class HasherCoordinator;
class TrayIconManager;
class UnknownFilesManager;
class DirectoryWatcherManager;
class AutoFetchManager;
class TraySettingsManager;
class DeletionLockManager;
class FactorWeightLearner;
class HybridDeletionClassifier;
class DeletionQueue;
class DeletionHistoryManager;
class CurrentChoiceWidget;
class Window;  // Forward declaration for friend access

class hashes_ : public QTableWidget
{
	Q_OBJECT
public:
	bool event(QEvent *e);
};

// Custom table widget for unknown files (files not in AniDB database)
class unknown_files_ : public QTableWidget
{
    Q_OBJECT
public:
    unknown_files_(QWidget *parent = nullptr);
    bool event(QEvent *e) override;

    // Defer expensive per-row view layout while inserting many rows in chunks.
    void setBulkInsert(bool enabled);
    void doItemsLayout() override;
    void updateEditorGeometries() override;
    void rowsInserted(const QModelIndex &parent, int start, int end) override;
    QRect visualRect(const QModelIndex &index) const override;

    // Only cell widgets for rows in the viewport are shown; the rest are
    // hidden so painting does not traverse tens of thousands of hidden widgets.
    void updateVisibleCellWidgets(bool force = false);
    void applyCellWidgetVisibilityForRow(int row);
    
protected:
    void showEvent(QShowEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void scrollContentsBy(int dx, int dy) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    
private slots:
    void executeFile();
    void openFileLocation();
    
private:
    // Helper method to check file existence and auto-remove if missing
    bool checkFileExistsOrRemove(int row, const QString& filePath, Window* window);

    void setCellWidgetsRowVisible(int row, bool visible);
    bool m_bulkInsert = false;
    bool m_inCellWidgetUpdate = false;
    int m_firstVisibleRow = -1;
    int m_lastVisibleRow = -1;
};

// Worker thread for loading mylist anime IDs
class MylistLoaderWorker : public BackgroundDatabaseWorker<QList<int>>
{
    Q_OBJECT
public:
    explicit MylistLoaderWorker(const QString &dbName) 
        : BackgroundDatabaseWorker<QList<int>>(dbName, "MylistThread") {}

signals:
    void finished(const QList<int> &aids);

protected:
    QList<int> executeQuery(QSqlDatabase &db) override;
    QList<int> getDefaultResult() const override { return QList<int>(); }
    void emitFinished(const QList<int> &result) override { emit finished(result); }
};

// Worker thread for loading anime titles cache
// Note: This worker returns two results, so we use a QPair
class AnimeTitlesLoaderWorker : public BackgroundDatabaseWorker<QPair<QStringList, QMap<QString, int>>>
{
    Q_OBJECT
public:
    explicit AnimeTitlesLoaderWorker(const QString &dbName) 
        : BackgroundDatabaseWorker<QPair<QStringList, QMap<QString, int>>>(dbName, "AnimeTitlesThread") {}

signals:
    void finished(const QStringList &titles, const QMap<QString, int> &titleToAid);

protected:
    QPair<QStringList, QMap<QString, int>> executeQuery(QSqlDatabase &db) override;
    QPair<QStringList, QMap<QString, int>> getDefaultResult() const override { 
        return QPair<QStringList, QMap<QString, int>>(QStringList(), QMap<QString, int>()); 
    }
    void emitFinished(const QPair<QStringList, QMap<QString, int>> &result) override { 
        emit finished(result.first, result.second); 
    }
};

// Use LocalFileInfo class for unbound file information
// (replaced UnboundFileData struct with proper class)
using UnboundFileData = LocalFileInfo;

// Worker thread for loading unbound files
class UnboundFilesLoaderWorker : public BackgroundDatabaseWorker<QList<LocalFileInfo>>
{
    Q_OBJECT
public:
    explicit UnboundFilesLoaderWorker(const QString &dbName) 
        : BackgroundDatabaseWorker<QList<LocalFileInfo>>(dbName, "UnboundFilesThread") {}

signals:
    void finished(const QList<LocalFileInfo> &files);

protected:
    QList<LocalFileInfo> executeQuery(QSqlDatabase &db) override;
    QList<LocalFileInfo> getDefaultResult() const override { return QList<LocalFileInfo>(); }
    void emitFinished(const QList<LocalFileInfo> &result) override { emit finished(result); }
};

// AniDB mylist state constants
// Used for marking files in the user's mylist with different states
namespace MylistState {
    constexpr int UNKNOWN = 0;
    constexpr int HDD = 1;
    constexpr int CD_DVD = 2;
    constexpr int DELETED = 3;
}

// Structure to hold file deletion result
struct FileDeletionResult {
    int lid;
    int aid;
    int fid;
    qint64 size;
    QString ed2k;
    bool success;
    QString errorMessage;
    QString filePath;  // File path for reference
};

// Worker for file deletion operations - runs in background thread
// This worker only handles file system operations (the I/O heavy part)
// Database and API operations are handled on the main thread
class FileDeletionWorker : public QObject
{
    Q_OBJECT
public:
    explicit FileDeletionWorker(const QString &dbName, int lid, bool deleteFromDisk)
        : m_dbName(dbName)
        , m_lid(lid)
        , m_deleteFromDisk(deleteFromDisk)
    {
    }

signals:
    void finished(const FileDeletionResult &result);

public slots:
    void doWork();

private:
    QString m_dbName;
    int m_lid;
    bool m_deleteFromDisk;
};

// Worker for handling externally deleted files (detected by directory watcher).
// Looks up mylist entries by file path and updates database records.
class ExternalDeletionWorker : public QObject
{
    Q_OBJECT
public:
    explicit ExternalDeletionWorker(const QString &dbName, const QStringList &deletedPaths)
        : m_dbName(dbName)
        , m_deletedPaths(deletedPaths)
    {
    }

signals:
    void finished(const QList<FileDeletionResult> &results);

public slots:
    void doWork();

private:
    QString m_dbName;
    QStringList m_deletedPaths;
};

class Window : public QWidget
{
    Q_OBJECT
private:
	bool eventFilter(QObject *, QEvent *);
	void closeEvent(QCloseEvent *);
	void changeEvent(QEvent *event);
    QTimer *safeclose;
    QTimer *startupTimer;
    QTimer *m_logFlushTimer;
    QString m_pendingLogBuffer;
    QElapsedTimer waitforlogout;
    
    // Hashing progress tracking using ProgressTracker utility class
    ProgressTracker m_hashingProgress;
    
    // Legacy progress tracking fields (kept for backward compatibility during transition)
    int totalHashParts;
    int completedHashParts;
    
    // Track last progress per thread to calculate deltas with throttled updates
    QMap<int, int> lastThreadProgress;
    
    // Mutex to protect file assignment from concurrent thread requests
    QMutex fileRequestMutex;
    
    // Note: Constants HASHED_FILES_BATCH_SIZE and HASHED_FILES_TIMER_INTERVAL 
    // are now defined in HasherCoordinator
    QColor m_hashedFileColor; // Reusable color object for UI updates
    
    // Logout timeout constant
    static const int LOGOUT_TIMEOUT_MS = 5000; // Wait up to 5 seconds for logout to complete
    
	// main layout
    QBoxLayout *layout;
    QTabWidget *tabwidget;
    QPushButton *loginbutton;

    // pages
    QBoxLayout *pageHasher;
    QWidget *pageHasherParent;
    QBoxLayout *pageMylist;
    QWidget *pageMylistParent;
    QBoxLayout *pageNotify;
    QWidget *pageNotifyParent;
    QGridLayout *pageSettings;
    QWidget *pageSettingsParent;
	QBoxLayout *pageLog;
	QWidget *pageLogParent;
	QBoxLayout *pageApiTester;
	QWidget *pageApiTesterParent;

	// page hasher
	// Hasher and Unknown Files Management
	HasherCoordinator *hasherCoordinator;  // Manages all hasher UI and logic
	UnknownFilesManager *unknownFilesManager;  // Manages unknown files UI and logic

    // page mylist (card view only)
    QScrollArea *mylistCardScrollArea;
    QWidget *mylistCardContainer;
    FlowLayout *mylistCardLayout;
    VirtualFlowLayout *mylistVirtualLayout;  // Virtual scrolling layout for efficient rendering
    QLabel *mylistStatusLabel;
    bool mylistSortAscending;  // Deprecated: moved to MyListFilterSidebar::getSortAscending() - still used at window.cpp:334 (migration incomplete)
    bool lastInMyListState;  // Track previous "In MyList" filter state for reload detection
    QSet<int> mylistAnimeIdSet;  // Set of anime IDs that are in the user's mylist (for fast filtering)
    QList<int> allAnimeIdsList;  // Full unfiltered list of anime IDs for filtering (populated by onMylistLoadingFinished/loadMylistAsCards, never modified by filters)
    bool allAnimeTitlesLoaded;  // Flag to track if all anime titles have been loaded
    MyListCardManager *cardManager;  // Manages card lifecycle and updates
    MyListFilterSidebar *filterSidebar;  // Filter sidebar widget
    QScrollArea *filterSidebarScrollArea;  // Scroll area containing filter sidebar
    QPushButton *toggleFilterBarButton;  // Button to show/hide filter sidebar
    QList<AnimeCard*> animeCards;  // Deprecated: kept for backward compatibility, use cardManager instead (migration incomplete)
	// page settings

    QLabel *labelLogin;
    QLineEdit *editLogin;
    QLabel *labelPassword;
    QLineEdit *editPassword;
    QPushButton *buttonSaveSettings;
    QPushButton *buttonRequestMylistExport;
    
    // Auto-fetch settings
    AutoFetchManager *autoFetchManager;
    
    // Tray settings
    TraySettingsManager *traySettingsManager;
    
    // Auto-start settings
    QCheckBox *autoStartEnabled;
    
    // Playback settings
    QLineEdit *mediaPlayerPath;
    QPushButton *mediaPlayerBrowseButton;
    
    // Session manager settings
    QSpinBox *sessionAheadBufferSpinBox;
    QComboBox *sessionThresholdTypeComboBox;
    QDoubleSpinBox *sessionThresholdValueSpinBox;
    QCheckBox *sessionAutoMarkDeletionCheckbox;
    
    // File deletion settings
    QCheckBox *sessionEnableAutoDeletionCheckbox;
    QCheckBox *sessionForceDeletePermissionsCheckbox;

	// page notify
	QTextEdit *notifyOutput;

	// Notification tracking for mylist export
	int expectedNotificationsToCheck;
	int notificationsCheckedWithoutExport;
	bool isCheckingNotifications;

	// page log
	QPlainTextEdit *logOutput;

	// page apitester
    QLineEdit *apitesterInput;
    QTextEdit *apitesterOutput;
    
    // Directory watcher
    DirectoryWatcherManager *directoryWatcherManager;
    
    // Playback manager and UI
    PlaybackManager *playbackManager;
	QMap<int, int> m_playingItems; // lid -> animation frame (0, 1, 2)
	QTimer *m_animationTimer;
	
	// Watch session manager
	WatchSessionManager *watchSessionManager;
	
	// Track pending file deletions awaiting API confirmation
	// Maps API tag -> (lid, aid) to ensure sequential deletion
	QMap<QString, QPair<int, int>> m_pendingDeletions;

	// Track deletion candidate info for history recording (lid -> candidate snapshot)
	QHash<int, DeletionCandidate> m_pendingDeletionInfo;
	bool m_deletionInFlight = false;  // A deletion cycle is waiting for its file operation to finish
	
	// System tray manager
	TrayIconManager *trayIconManager;
	
	// Deletion management (hybrid: locks + learning + UI)
	DeletionLockManager *deletionLockManager;
	FactorWeightLearner *factorWeightLearner;
	HybridDeletionClassifier *hybridDeletionClassifier;
	DeletionQueue *deletionQueue;
	DeletionHistoryManager *deletionHistoryManager;
	CurrentChoiceWidget *currentChoiceWidget;
	QWidget *pageCurrentChoiceParent;
	QBoxLayout *pageCurrentChoice;
	
	// Window state before hiding to tray
	bool exitingFromTray;  // Flag to indicate exit was triggered from tray menu
	Qt::WindowStates windowStateBeforeHide;  // Store window state before hiding to tray
	QRect windowGeometryBeforeHide;  // Store window geometry before hiding to tray
	
	// Batch processing for hashed files
	// Note: HashedFileData structure removed as identification now happens immediately
	// Only keep hash updates for efficient database batching
	QList<QPair<QString, QString>> pendingHashUpdates; // path, hash pairs for database update
	
	// Note: Deferred processing for already-hashed files is now handled by HasherCoordinator
	// (pendingHashedFilesQueue and hashedFilesProcessingTimer removed)
	
	// Background loading support to prevent UI freeze
	QThread *mylistLoadingThread;
	QThread *animeTitlesLoadingThread;
	QThread *unboundFilesLoadingThread;
	void startBackgroundLoading();

	// Main-thread chunked startup / UI insertion helpers
	void preloadCardCreationDataChunked(const QList<int>& aids, int chunkSize, std::function<void()> onDone);
	void processNextPreloadChunk();
	void loadAnimeAlternativeTitlesForFilteringChunked(std::function<void()> onDone);
	void processNextAlternativeTitlesChunk();
	void continueMylistLoadingAfterPreload();
	void continueMylistLoadingAfterAllAnimePreload();
	void continueMylistLoadingAfterAltTitles();
	void processPendingUnboundFilesChunk();
	QList<int> m_pendingPreloadAids;
	int m_pendingPreloadIndex = 0;
	int m_pendingPreloadChunkSize = 200;
	std::function<void()> m_preloadDoneCallback;
	QList<int> m_pendingAltTitleAids;
	int m_pendingAltTitleIndex = 0;
	std::function<void()> m_altTitlesDoneCallback;
	QList<LocalFileInfo> m_pendingUnboundUiFiles;
	int m_pendingUnboundUiIndex = 0;
	int m_pendingUnboundUiLoaded = 0;
	bool m_unboundUiChunkActive = false;
	
	// Mutex for protecting shared data between threads
	QMutex backgroundLoadingMutex;
	
	// Mutex for protecting filter/sort operations to prevent race conditions
	QMutex filterOperationsMutex;


public slots:
    void getNotifyLogAppend(QString);
    void getNotifyLoginChagned(QString);
    void getNotifyPasswordChagned(QString);
    void hasherFinished();
    void saveSettings();
	void apitesterProcess();

    void ButtonLoginClick();
	void getNotifyMylistAdd(QString, int);
    void getNotifyLoggedIn(QString, int);
    void getNotifyLoggedOut(QString, int);
	void getNotifyMessageReceived(int nid, QString message);
	void getNotifyCheckStarting(int count);
	void getNotifyExportQueued(QString tag);
	void getNotifyExportAlreadyInQueue(QString tag);
	void getNotifyExportNoSuchTemplate(QString tag);
	void getNotifyEpisodeUpdated(int eid, int aid);
	void getNotifyAnimeUpdated(int aid);
    void safeClose();
    void loadMylistFromDatabase();
    void updateEpisodeInTree(int eid, int aid);
    void updateOrAddMylistEntry(int lid);
    void startupInitialization();
    bool isMylistFirstRunComplete();
    void setMylistFirstRunComplete();
    void requestMylistExportManually();
    void saveMylistSorting();
    void restoreMylistSorting();
    
    // MyList card view slots
    void sortMylistCards(int sortIndex);
    void toggleSortOrder();
    void loadMylistAsCards();
    void onCardClicked(int aid);
    void onCardEpisodeClicked(int lid);
    void onPlayAnimeFromCard(int aid);
    void onResetWatchSession(int aid);
    void applyMylistFilters();
    void checkAndRequestChainRelations(int aid);  // Check and request missing relation data for anime's chain
    
    // Helper method to build chains with consistent logging
    void buildChainsWithLogging();
    
    // Directory watcher slots
    void onWatcherNewFilesDetected(const QStringList &filePaths);
    void onWatcherFilesDeleted(const QStringList &filePaths);
    
    // Playback slots
    void onMediaPlayerBrowseClicked();
    void onPlayButtonClicked(const QModelIndex &index);
    void onPlaybackPositionUpdated(int lid, int position, int duration);
    void onPlaybackCompleted(int lid);
    void onPlaybackStopped(int lid, int position);
    void onPlaybackStateChanged(int lid, bool isPlaying);
    void onFileMarkedAsLocallyWatched(int lid);
    void onAnimationTimerTimeout();
    
    // Filter bar toggle slot
    void onToggleFilterBarClicked();
    
    // System tray slots
    void onTrayShowHideRequested();
    void onTrayExitRequested();
    
    // Application quit handler (for external termination)
    void onApplicationAboutToQuit();

signals:
	void notifyStopHasher();

private slots:
	// Background loading completion handlers
	void onMylistLoadingFinished(const QList<int> &aids);
	void onAnimeTitlesLoadingFinished(const QStringList &titles, const QMap<QString, int> &titleToAid);
	void onUnboundFilesLoadingFinished(const QList<LocalFileInfo> &files);

public:
	// page hasher
    hashes_ *hashes;
    void hashesinsertrow(QFileInfo file, Qt::CheckState ren, const QString& preloadedHash = QString(), qint64 fileSize = -1);
    void loadUnboundFiles();
	int parseMylistExport(const QString &tarGzPath);
    
    // Getter for unknown files manager (for unknown_files_ widget access)
    UnknownFilesManager* getUnknownFilesManager() const { return unknownFilesManager; }
    
    Window();
	~Window();
private:
    // Cached anime titles for unknown files widget (to avoid repeated DB queries)
    QStringList cachedAnimeTitles;
    QMap<QString, int> cachedTitleToAid;
    bool animeTitlesCacheLoaded;
    void loadAnimeTitlesCache();
    
    // Helper cache for mylist filtering - now using proper class
    AnimeMetadataCache animeAlternativeTitlesCache;  // aid -> alternative titles
    void loadAnimeAlternativeTitlesForFiltering();
    void updateAnimeAlternativeTitlesInCache(int aid);  // Update single anime in cache
    void addAnimeTitlesToList(QStringList& titles, const QString& romaji, const QString& english,
                              const QString& other, const QString& shortNames, const QString& synonyms);  // Helper for title parsing
    
    bool validateDatabaseConnection(const QSqlDatabase& db, const QString& methodName);
    void debugPrintDatabaseInfoForLid(int lid);
    
    // Helper methods for playback
    QString getFilePathForPlayback(int lid);
    int getPlaybackResumePosition(int lid);
    void startPlaybackForFile(int lid);
    void updateUIForWatchedFile(int lid);  // Update anime card for watched file
    
    // Icon helper method
    QIcon loadUsagiIcon();  // Loads usagi.png from various paths, falls back to default icon
    
    // Deletion cycle helper: rebuilds the queue and processes the top candidate.
    // manualTrigger bypasses the space-threshold check (used by Run Now).
    void runDeletionCycle(bool manualTrigger);

    // Refresh the deletion tab space indicator from the monitored drive.
    void updateDeletionSpaceIndicator();

    // Show the tray alert only when low space actually requires a user choice.
    void updateDeletionTrayAlert();

    // Auto-start helper methods
    void setAutoStartEnabled(bool enabled);
    bool isAutoStartEnabled();
    void registerAutoStart();
    void unregisterAutoStart();
};

// Declare FileDeletionResult as a Qt metatype for signal/slot connections across threads
Q_DECLARE_METATYPE(FileDeletionResult)

#endif // WINDOW_H
