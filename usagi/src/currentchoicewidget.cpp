#include "currentchoicewidget.h"
#include "animecard.h"
#include "mylistcardmanager.h"
#include "deletionqueue.h"
#include "deletionhistorymanager.h"
#include "factorweightlearner.h"
#include "deletionlockmanager.h"
#include "deletioncandidate.h"
#include "deletionhistoryentry.h"
#include "logger.h"
#include "mainlooppping.h"
#include <QApplication>
#include <QHeaderView>
#include <QMessageBox>
#include <QDateTime>
#include <QScrollArea>
#include <QFrame>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QHash>
#include <algorithm>
#include <cmath>

namespace {

QString formatEpisodeLabel(const QString &epnoRaw, const QString &nameRaw)
{
    const QString epno = epnoRaw.trimmed();
    const QString name = nameRaw.trimmed();
    if (!epno.isEmpty()) {
        return name.isEmpty() ? QString("Ep %1").arg(epno)
                              : QString("Ep %1 - %2").arg(epno, name);
    }
    return name;
}

QString formatBytes(qint64 bytes)
{
    if (bytes <= 0) return QString();
    const double gb = bytes / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 1.0) return QString("%1 GB").arg(gb, 0, 'f', 2);
    const double mb = bytes / (1024.0 * 1024.0);
    return QString("%1 MB").arg(mb, 0, 'f', 1);
}

QString formatDurationSeconds(int seconds)
{
    if (seconds <= 0) return QString();
    const int hours = seconds / 3600;
    const int minutes = (seconds % 3600) / 60;
    const int secs = seconds % 60;
    if (hours > 0) {
        return QString("%1:%2:%3").arg(hours)
            .arg(minutes, 2, 10, QChar('0'))
            .arg(secs, 2, 10, QChar('0'));
    }
    return QString("%1:%2").arg(minutes)
        .arg(secs, 2, 10, QChar('0'));
}

} // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

CurrentChoiceWidget::CurrentChoiceWidget(DeletionQueue &queue,
                                         DeletionHistoryManager &history,
                                         FactorWeightLearner &learner,
                                         DeletionLockManager &lockManager,
                                         MyListCardManager &cardManager,
                                         QWidget *parent)
    : QWidget(parent)
    , m_queue(queue)
    , m_history(history)
    , m_learner(learner)
    , m_lockManager(lockManager)
    , m_cardManager(cardManager)
{
    setupUI();
}

// ---------------------------------------------------------------------------
// Public helpers
// ---------------------------------------------------------------------------

void CurrentChoiceWidget::refresh()
{
    const MainThreadPhaseGuard phaseGuard("CurrentChoiceWidget::refresh");
    m_deletePending = false;
    m_deleteAButton->setEnabled(true);
    m_deleteBButton->setEnabled(true);
    m_skipButton->setEnabled(true);

    populateWeights();
    populateGroupPreferences();
    populateQueue();
    populateHistory();

    // Keep a user-selected queue/history preview stable across background
    // queue rebuilds and tab switches. Only fall back to the automatic
    // choice/first-candidate preview when nothing is pinned or the pinned
    // item disappeared from the rebuilt queue/history.
    if (restorePinnedPreview()) {
        return;
    }

    if (m_queue.needsUserChoice()) {
        const DeletionChoicePrompt choice = m_queue.getChoice();
        if (choice.hasSecond()) {
            populateAvsB(choice.a, choice.b, choice.target, choice.reason);
        } else {
            populateAvsBSingleConfirmation(choice.a, choice.reason);
        }
    } else if (!m_queue.candidates().isEmpty()) {
        // The queue has work to do, but the next item is procedural or a
        // confident learned-preference pick, so no user choice is required.
        // Auto-select the first queue item so its details and delete actions
        // are immediately available instead of showing "No pending choice".
        showQueueCandidate(m_queue.candidates().first(), 0);
    } else {
        clearAvsB();
    }
}

void CurrentChoiceWidget::updateSpaceIndicator(qint64 usedBytes, qint64 totalBytes)
{
    double usedGB  = usedBytes  / (1024.0 * 1024 * 1024);
    double totalGB = totalBytes / (1024.0 * 1024 * 1024);
    m_spaceLabel->setText(QString("Space: %1 / %2 GB")
                          .arg(usedGB, 0, 'f', 1)
                          .arg(totalGB, 0, 'f', 0));
}

void CurrentChoiceWidget::setPreviewMode(bool preview)
{
    m_previewMode = preview;
    m_previewLabel->setVisible(preview);
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

void CurrentChoiceWidget::setupUI()
{
    QVBoxLayout *outerLayout = new QVBoxLayout(this);
    outerLayout->setContentsMargins(0, 0, 0, 0);

    QScrollArea *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    outerLayout->addWidget(scroll);

    QWidget *content = new QWidget;
    QVBoxLayout *mainLayout = new QVBoxLayout(content);
    mainLayout->setContentsMargins(6, 6, 6, 6);
    scroll->setWidget(content);

    setupHeaderBar(mainLayout);

    // Top row: A vs B + Weights side by side
    QHBoxLayout *topRow = new QHBoxLayout;
    setupAvsBGroupBox();
    setupWeightsGroupBox();
    topRow->addWidget(m_avsbGroupBox, 3);
    topRow->addWidget(m_weightsGroupBox, 1);
    mainLayout->addLayout(topRow);

    setupGroupPreferencesGroupBox();
    mainLayout->addWidget(m_groupPrefsGroupBox);

    setupQueueGroupBox();
    mainLayout->addWidget(m_queueGroupBox);

    setupHistoryGroupBox();
    mainLayout->addWidget(m_historyGroupBox);
}

void CurrentChoiceWidget::setupHeaderBar(QVBoxLayout *targetLayout)
{
    QHBoxLayout *header = new QHBoxLayout;

    QLabel *titleLabel = new QLabel("Deletion Management");
    titleLabel->setStyleSheet("font-weight: bold; font-size: 14px;");
    header->addWidget(titleLabel);

    m_previewLabel = new QLabel("[PREVIEW]");
    m_previewLabel->setStyleSheet("color: #888; font-weight: bold; font-size: 14px;");
    header->addWidget(m_previewLabel);

    header->addStretch();

    m_spaceLabel = new QLabel("Space: — / — GB");
    header->addWidget(m_spaceLabel);

    m_runNowButton = new QPushButton(QString::fromUtf8("\u25B6 Run Now"));  // ▶
    connect(m_runNowButton, &QPushButton::clicked, this, &CurrentChoiceWidget::onRunNowClicked);
    header->addWidget(m_runNowButton);

    m_pauseButton = new QPushButton(QString::fromUtf8("\u23F8 Pause"));  // ⏸
    connect(m_pauseButton, &QPushButton::clicked, this, &CurrentChoiceWidget::onPauseClicked);
    header->addWidget(m_pauseButton);

    targetLayout->addLayout(header);
}

void CurrentChoiceWidget::setupAvsBGroupBox()
{
    m_avsbGroupBox = new QGroupBox("A vs B");
    QVBoxLayout *lay = new QVBoxLayout(m_avsbGroupBox);

    m_avsbStatusLabel = new QLabel("No pending choice");
    m_avsbStatusLabel->setStyleSheet("font-weight: bold;");
    m_avsbStatusLabel->setWordWrap(true);
    lay->addWidget(m_avsbStatusLabel);

    // Two side-by-side columns: each has a card slot + info label
    QHBoxLayout *filesRow = new QHBoxLayout;

    // Side A
    QWidget *sideAWidget = new QWidget;
    m_sideALayout = new QVBoxLayout(sideAWidget);
    m_sideALayout->setContentsMargins(0, 0, 0, 0);
    m_infoALabel = new QLabel;
    m_infoALabel->setWordWrap(true);
    m_infoALabel->setFrameShape(QFrame::StyledPanel);
    m_sideALayout->addWidget(m_infoALabel);

    // Side B
    QWidget *sideBWidget = new QWidget;
    m_sideBLayout = new QVBoxLayout(sideBWidget);
    m_sideBLayout->setContentsMargins(0, 0, 0, 0);
    m_infoBLabel = new QLabel;
    m_infoBLabel->setWordWrap(true);
    m_infoBLabel->setFrameShape(QFrame::StyledPanel);
    m_sideBLayout->addWidget(m_infoBLabel);

    filesRow->addWidget(sideAWidget, 1);
    filesRow->addWidget(sideBWidget, 1);
    lay->addLayout(filesRow);

    // Action buttons
    QHBoxLayout *btnRow = new QHBoxLayout;
    m_deleteAButton = new QPushButton("Delete A");
    m_deleteBButton = new QPushButton("Delete B");
    m_skipButton    = new QPushButton("Skip");
    m_backToQueueButton = new QPushButton("Back to queue");
    m_backToQueueButton->setVisible(false);
    m_preferGroupAButton = new QPushButton("Prefer group A");
    m_preferGroupBButton = new QPushButton("Prefer group B");
    m_preferGroupAButton->setVisible(false);
    m_preferGroupBButton->setVisible(false);

    connect(m_deleteAButton, &QPushButton::clicked, this, &CurrentChoiceWidget::onDeleteAClicked);
    connect(m_deleteBButton, &QPushButton::clicked, this, &CurrentChoiceWidget::onDeleteBClicked);
    connect(m_skipButton,    &QPushButton::clicked, this, &CurrentChoiceWidget::onSkipClicked);
    connect(m_backToQueueButton, &QPushButton::clicked, this, [this]() {
        clearPreviewPin();
        m_readOnlyMode = false;
        refresh();
    });
    connect(m_preferGroupAButton, &QPushButton::clicked,
            this, &CurrentChoiceWidget::onPreferGroupAClicked);
    connect(m_preferGroupBButton, &QPushButton::clicked,
            this, &CurrentChoiceWidget::onPreferGroupBClicked);

    btnRow->addWidget(m_preferGroupAButton);
    btnRow->addWidget(m_preferGroupBButton);
    btnRow->addStretch();
    btnRow->addWidget(m_deleteAButton);
    btnRow->addWidget(m_deleteBButton);
    btnRow->addWidget(m_skipButton);
    btnRow->addWidget(m_backToQueueButton);
    btnRow->addStretch();
    lay->addLayout(btnRow);
}

void CurrentChoiceWidget::setupWeightsGroupBox()
{
    m_weightsGroupBox = new QGroupBox("Learned Weights");
    QVBoxLayout *lay = new QVBoxLayout(m_weightsGroupBox);

    m_choicesCountLabel = new QLabel("Choices: 0");
    lay->addWidget(m_choicesCountLabel);

    m_weightsTree = new QTreeWidget;
    m_weightsTree->setHeaderLabels({"Factor", "Weight", ""});
    m_weightsTree->setColumnCount(3);
    m_weightsTree->setRootIsDecorated(false);
    m_weightsTree->header()->setStretchLastSection(true);
    m_weightsTree->setMaximumHeight(200);
    lay->addWidget(m_weightsTree);

    m_resetWeightsButton = new QPushButton(QString::fromUtf8("Reset weights \u26A0"));  // ⚠
    connect(m_resetWeightsButton, &QPushButton::clicked, this, &CurrentChoiceWidget::onResetWeightsClicked);
    lay->addWidget(m_resetWeightsButton);
}

void CurrentChoiceWidget::setupGroupPreferencesGroupBox()
{
    m_groupPrefsGroupBox = new QGroupBox("Group Preferences");
    QVBoxLayout *lay = new QVBoxLayout(m_groupPrefsGroupBox);

    m_groupPrefsSummaryLabel = new QLabel("No group preferences recorded.");
    m_groupPrefsSummaryLabel->setStyleSheet("color: #888;");
    lay->addWidget(m_groupPrefsSummaryLabel);

    QHBoxLayout *addRow = new QHBoxLayout;
    addRow->addWidget(new QLabel("Prefer"));
    m_groupPrefHigherCombo = new QComboBox;
    m_groupPrefHigherCombo->setMinimumWidth(180);
    m_groupPrefHigherCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    addRow->addWidget(m_groupPrefHigherCombo, 1);
    addRow->addWidget(new QLabel("over"));
    m_groupPrefLowerCombo = new QComboBox;
    m_groupPrefLowerCombo->setMinimumWidth(180);
    m_groupPrefLowerCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    addRow->addWidget(m_groupPrefLowerCombo, 1);
    m_addGroupPrefButton = new QPushButton("Add preference");
    connect(m_addGroupPrefButton, &QPushButton::clicked,
            this, &CurrentChoiceWidget::onAddGroupPreferenceClicked);
    addRow->addWidget(m_addGroupPrefButton);
    addRow->addStretch();
    lay->addLayout(addRow);

    QHBoxLayout *treesRow = new QHBoxLayout;

    // Direct pairwise preferences (editable).
    QVBoxLayout *edgeCol = new QVBoxLayout;
    edgeCol->addWidget(new QLabel("Direct preferences"));
    m_groupEdgeTree = new QTreeWidget;
    m_groupEdgeTree->setHeaderLabels({"Higher", "Lower"});
    m_groupEdgeTree->setColumnCount(2);
    m_groupEdgeTree->setRootIsDecorated(false);
    m_groupEdgeTree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_groupEdgeTree->header()->setStretchLastSection(true);
    m_groupEdgeTree->setMinimumHeight(120);
    edgeCol->addWidget(m_groupEdgeTree);
    treesRow->addLayout(edgeCol, 1);

    // Transitive resolved ranking (read-only).
    QVBoxLayout *rankCol = new QVBoxLayout;
    rankCol->addWidget(new QLabel("Resolved ranking (highest first)"));
    m_groupRankingTree = new QTreeWidget;
    m_groupRankingTree->setHeaderLabels({"Rank", "Group"});
    m_groupRankingTree->setColumnCount(2);
    m_groupRankingTree->setRootIsDecorated(false);
    m_groupRankingTree->setSelectionMode(QAbstractItemView::SingleSelection);
    m_groupRankingTree->header()->setStretchLastSection(true);
    m_groupRankingTree->setMinimumHeight(120);
    rankCol->addWidget(m_groupRankingTree);
    treesRow->addLayout(rankCol, 1);

    lay->addLayout(treesRow);

    // Only one tree has a selection at a time, so Remove selected is unambiguous.
    connect(m_groupEdgeTree, &QTreeWidget::itemSelectionChanged, this, [this]() {
        if (!m_groupEdgeTree->selectedItems().isEmpty()) {
            m_groupRankingTree->clearSelection();
        }
        m_removeGroupPrefButton->setEnabled(
            !m_groupEdgeTree->selectedItems().isEmpty()
            || !m_groupRankingTree->selectedItems().isEmpty());
    });
    connect(m_groupRankingTree, &QTreeWidget::itemSelectionChanged, this, [this]() {
        if (!m_groupRankingTree->selectedItems().isEmpty()) {
            m_groupEdgeTree->clearSelection();
        }
        m_removeGroupPrefButton->setEnabled(
            !m_groupEdgeTree->selectedItems().isEmpty()
            || !m_groupRankingTree->selectedItems().isEmpty());
    });

    QHBoxLayout *btnRow = new QHBoxLayout;
    m_removeGroupPrefButton = new QPushButton("Remove selected");
    m_removeGroupPrefButton->setEnabled(false);
    connect(m_removeGroupPrefButton, &QPushButton::clicked,
            this, &CurrentChoiceWidget::onRemoveGroupPreferenceClicked);
    m_clearGroupPrefsButton = new QPushButton("Clear all group preferences");
    connect(m_clearGroupPrefsButton, &QPushButton::clicked,
            this, &CurrentChoiceWidget::onClearGroupPreferencesClicked);
    btnRow->addStretch();
    btnRow->addWidget(m_removeGroupPrefButton);
    btnRow->addWidget(m_clearGroupPrefsButton);
    btnRow->addStretch();
    lay->addLayout(btnRow);
}

void CurrentChoiceWidget::setupQueueGroupBox()
{
    m_queueGroupBox = new QGroupBox("Deletion Queue");
    QVBoxLayout *lay = new QVBoxLayout(m_queueGroupBox);

    m_queueSummaryLabel = new QLabel;
    m_queueSummaryLabel->setStyleSheet("color: #888;");
    lay->addWidget(m_queueSummaryLabel);

    m_queueTree = new QTreeWidget;
    m_queueTree->setHeaderLabels({"#", "File", "Anime", "Tier", "Reason"});
    m_queueTree->setColumnCount(5);
    m_queueTree->setRootIsDecorated(false);
    m_queueTree->header()->setStretchLastSection(true);
    m_queueTree->setMinimumHeight(150);
    connect(m_queueTree, &QTreeWidget::itemClicked, this, &CurrentChoiceWidget::onQueueItemClicked);
    lay->addWidget(m_queueTree);
}

void CurrentChoiceWidget::setupHistoryGroupBox()
{
    m_historyGroupBox = new QGroupBox("Deletion History");
    QVBoxLayout *lay = new QVBoxLayout(m_historyGroupBox);

    // Filter row
    QHBoxLayout *filterRow = new QHBoxLayout;
    m_totalFreedLabel = new QLabel("Total freed: 0 GB");
    filterRow->addWidget(m_totalFreedLabel);
    filterRow->addStretch();

    filterRow->addWidget(new QLabel("Filter:"));
    m_historyAnimeFilter = new QComboBox;
    m_historyAnimeFilter->addItem("All");
    connect(m_historyAnimeFilter, &QComboBox::currentIndexChanged, this, &CurrentChoiceWidget::onHistoryFilterChanged);
    filterRow->addWidget(m_historyAnimeFilter);

    m_historyTypeFilter = new QComboBox;
    m_historyTypeFilter->addItem("All types");
    m_historyTypeFilter->addItem("procedural");
    m_historyTypeFilter->addItem("learned_auto");
    m_historyTypeFilter->addItem("user_avsb");
    m_historyTypeFilter->addItem("group_preference");
    m_historyTypeFilter->addItem("manual");
    connect(m_historyTypeFilter, &QComboBox::currentIndexChanged, this, &CurrentChoiceWidget::onHistoryFilterChanged);
    filterRow->addWidget(m_historyTypeFilter);
    lay->addLayout(filterRow);

    m_historyTree = new QTreeWidget;
    m_historyTree->setHeaderLabels({"Date", "File", "Anime", "Type", "Size"});
    m_historyTree->setColumnCount(5);
    m_historyTree->setRootIsDecorated(false);
    m_historyTree->header()->setStretchLastSection(true);
    m_historyTree->setMinimumHeight(150);
    connect(m_historyTree, &QTreeWidget::itemClicked, this, &CurrentChoiceWidget::onHistoryItemClicked);
    lay->addWidget(m_historyTree);
}

// ---------------------------------------------------------------------------
// Populate helpers
// ---------------------------------------------------------------------------

void CurrentChoiceWidget::populateAvsB(const DeletionCandidate &a, const DeletionCandidate &b,
                                      const QString &target, const QString &promptReason)
{
    clearCards();
    m_currentALid = a.lid;
    m_currentBLid = b.lid;
    m_currentA = a;
    m_currentB = b;
    m_currentTarget = target;
    m_currentPromptReason = promptReason;
    m_readOnlyMode = false;
    logPresentedChoice("avsb", target, promptReason, a, &b);

    QString status = QString::fromUtf8("\u26A1 Choice needed");
    if (!promptReason.isEmpty()) {
        status += QString("\n%1").arg(promptReason);
    }
    m_avsbStatusLabel->setText(status);
    showCardForSide(a.aid, m_sideALayout, m_cardA);
    m_infoALabel->setText(QString("[A] %1\n%2").arg(a.filePath, formatFileDetails(a)));
    showCardForSide(b.aid, m_sideBLayout, m_cardB);
    m_infoBLabel->setText(QString("[B] %1\n%2").arg(b.filePath, formatFileDetails(b)));
    updateGroupPreferenceButtons(a, &b);

    m_deleteAButton->setVisible(true);
    m_deleteAButton->setText("Delete A");
    m_deleteBButton->setVisible(true);
    m_skipButton->setVisible(true);
    m_backToQueueButton->setVisible(false);
}

void CurrentChoiceWidget::populateAvsBSingleConfirmation(const DeletionCandidate &candidate,
                                                         const QString &promptReason)
{
    clearCards();
    m_currentALid = candidate.lid;
    m_currentBLid = -1;
    m_currentA = candidate;
    m_currentB = DeletionCandidate();
    m_currentTarget.clear();
    m_currentPromptReason = promptReason;
    m_readOnlyMode = false;
    logPresentedChoice("single", QString(), promptReason, candidate, nullptr);

    QString status = QStringLiteral("Delete this file?");
    if (!promptReason.isEmpty()) {
        status += QString("\n%1").arg(promptReason);
    }
    m_avsbStatusLabel->setText(status);
    showCardForSide(candidate.aid, m_sideALayout, m_cardA);
    m_infoALabel->setText(QString("%1\n%2").arg(candidate.filePath, formatFileDetails(candidate)));
    m_infoBLabel->setText("");
    updateGroupPreferenceButtons(candidate, nullptr);

    m_deleteAButton->setVisible(true);
    m_deleteAButton->setText("Yes");
    m_deleteBButton->setVisible(false);
    m_skipButton->setVisible(true);
    m_backToQueueButton->setVisible(false);
}

void CurrentChoiceWidget::populateAvsBReadOnly(const DeletionHistoryEntry &entry)
{
    clearCards();
    m_readOnlyMode = true;
    m_currentALid = -1;
    m_currentBLid = -1;
    m_currentA = DeletionCandidate();
    m_currentB = DeletionCandidate();
    m_currentTarget.clear();
    m_currentPromptReason.clear();

    m_avsbStatusLabel->setText("History entry (read-only)");
    showCardForSide(entry.aid, m_sideALayout, m_cardA);
    m_infoALabel->setText(QString("%1\n%2\nTier: %3\n%4")
                          .arg(entry.filePath, entry.animeName, formatTier(entry.tier), entry.reason));
    m_infoBLabel->setText(entry.replacedByLid > 0
                          ? QString("Replaced by lid %1").arg(entry.replacedByLid)
                          : "[File no longer present]");
    updateGroupPreferenceButtons(DeletionCandidate(), nullptr);

    m_deleteAButton->setVisible(false);
    m_deleteBButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_backToQueueButton->setVisible(true);
}

void CurrentChoiceWidget::showQueueCandidate(const DeletionCandidate &candidate, int index)
{
    const auto &candidates = m_queue.candidates();
    if (candidate.replacementLid > 0) {
        // Tiers 0-2: pair with the replacement (kept) file
        DeletionCandidate replacement = queryFileDetails(candidate.replacementLid);
        if (!replacement.filePath.isEmpty()) {
            replacement.tier = DeletionTier::PROTECTED;
            replacement.reason = "Better alternative (kept)";
            showCandidatePair(candidate, replacement,
                "A is the selected queue item; B is the better local alternative kept.");
            return;
        }
    }
    if (index >= 0 && index + 1 < candidates.size()) {
        // Tier 3/4 or no replacement: pair with next candidate
        showCandidatePair(candidate, candidates[index + 1],
            "A is the selected queue item; B is the next candidate in the deletion queue.");
        return;
    }
    showCandidateInAvsB(candidate, false);
}

void CurrentChoiceWidget::clearAvsB()
{
    clearCards();
    m_currentALid = -1;
    m_currentBLid = -1;
    m_currentA = DeletionCandidate();
    m_currentB = DeletionCandidate();
    m_currentTarget.clear();
    m_currentPromptReason.clear();
    m_avsbStatusLabel->setText("No pending choice");
    m_infoALabel->setText("");
    m_infoBLabel->setText("");
    updateGroupPreferenceButtons(DeletionCandidate(), nullptr);
    m_deleteAButton->setVisible(false);
    m_deleteAButton->setText("Delete A");
    m_deleteBButton->setVisible(false);
    m_skipButton->setVisible(false);
    m_backToQueueButton->setVisible(false);
}

void CurrentChoiceWidget::clearPreviewPin()
{
    m_previewPin = PreviewPinKind::None;
    m_previewPinLid = -1;
    m_previewPinHistoryId = -1;
}

bool CurrentChoiceWidget::restorePinnedPreview()
{
    if (m_previewPin == PreviewPinKind::QueueItem) {
        for (const DeletionCandidate &c : m_queue.lockedFiles()) {
            if (c.lid == m_previewPinLid) {
                showCandidateInAvsB(c, true);
                return true;
            }
        }
        const auto &candidates = m_queue.candidates();
        for (int i = 0; i < candidates.size(); ++i) {
            if (candidates[i].lid == m_previewPinLid) {
                showQueueCandidate(candidates[i], i);
                return true;
            }
        }
    } else if (m_previewPin == PreviewPinKind::HistoryEntry) {
        const QList<DeletionHistoryEntry> entries = m_history.allEntries(5000);
        for (const DeletionHistoryEntry &e : entries) {
            if (e.id == m_previewPinHistoryId) {
                populateAvsBReadOnly(e);
                return true;
            }
        }
    }

    if (m_previewPin != PreviewPinKind::None) {
        LOG(QString("[Choice] pinned preview no longer available kind=%1 lid=%2 historyId=%3")
            .arg(m_previewPin == PreviewPinKind::QueueItem ? QStringLiteral("queue")
                                                           : QStringLiteral("history"))
            .arg(m_previewPinLid).arg(m_previewPinHistoryId));
        clearPreviewPin();
    }
    return false;
}

void CurrentChoiceWidget::populateWeights()
{
    m_weightsTree->clear();
    int total = m_learner.totalChoicesMade();
    m_choicesCountLabel->setText(QString("Choices: %1%2")
                                .arg(total)
                                .arg(m_learner.isTrained() ? " (trained)" : ""));

    QMap<QString, double> weights = m_learner.allWeights();
    for (auto it = weights.constBegin(); it != weights.constEnd(); ++it) {
        QTreeWidgetItem *item = new QTreeWidgetItem(m_weightsTree);
        item->setText(0, it.key());
        item->setText(1, QString::number(it.value(), 'f', 2));
        // Simple bar visualization
        int barLen = static_cast<int>(std::abs(it.value()) * 10);
        QString bar = (it.value() >= 0)
                      ? QString(barLen, QChar(0x2588))   // █
                      : QString(barLen, QChar(0x2591));   // ░
        item->setText(2, bar);
    }
}

void CurrentChoiceWidget::populateGroupPreferences()
{
    m_groupEdgeTree->clear();
    m_groupRankingTree->clear();
    m_removeGroupPrefButton->setEnabled(false);

    QHash<int, QString> names;
    QSqlDatabase db = QSqlDatabase::database();
    if (db.isValid() && db.isOpen()) {
        QSqlQuery q(db);
        if (q.exec("SELECT gid, name FROM `group`")) {
            while (q.next()) {
                const int gid = q.value(0).toInt();
                const QString name = q.value(1).toString().trimmed();
                if (gid > 0 && !name.isEmpty()) {
                    names.insert(gid, name);
                }
            }
        } else {
            LOG(QString("CurrentChoiceWidget: failed to load group names: %1")
                .arg(q.lastError().text()));
        }
    }
    auto nameFor = [&names](int gid) -> QString {
        const QString name = names.value(gid);
        return name.isEmpty() ? QStringLiteral("Group %1").arg(gid) : name;
    };

    QList<int> selectableGids = names.keys();
    std::sort(selectableGids.begin(), selectableGids.end(), [&nameFor](int a, int b) {
        const int nameCmp = QString::localeAwareCompare(nameFor(a), nameFor(b));
        if (nameCmp != 0) return nameCmp < 0;
        return a < b;
    });
    auto fillGroupCombo = [&](QComboBox *combo) {
        const int previousGid = combo->currentData().toInt();
        combo->blockSignals(true);
        combo->clear();
        for (int gid : selectableGids) {
            combo->addItem(nameFor(gid), gid);
        }
        int index = combo->findData(previousGid);
        if (index < 0 && combo->count() > 0) index = 0;
        combo->setCurrentIndex(index);
        combo->blockSignals(false);
    };
    fillGroupCombo(m_groupPrefHigherCombo);
    fillGroupCombo(m_groupPrefLowerCombo);
    m_addGroupPrefButton->setEnabled(selectableGids.size() >= 2);

    const GroupPreferenceManager &prefs = m_queue.groupPreferences();
    QList<QPair<int, int>> edges = prefs.allPreferences();
    std::sort(edges.begin(), edges.end(), [&nameFor](const QPair<int, int> &a,
                                                     const QPair<int, int> &b) {
        const QString aHigh = nameFor(a.first);
        const QString bHigh = nameFor(b.first);
        if (aHigh != bHigh) return aHigh < bHigh;
        return nameFor(a.second) < nameFor(b.second);
    });
    for (const auto &edge : edges) {
        QTreeWidgetItem *item = new QTreeWidgetItem(m_groupEdgeTree);
        item->setText(0, nameFor(edge.first));
        item->setText(1, nameFor(edge.second));
        item->setData(0, Qt::UserRole, edge.first);
        item->setData(1, Qt::UserRole, edge.second);
        item->setToolTip(0, QString("gid %1").arg(edge.first));
        item->setToolTip(1, QString("gid %1").arg(edge.second));
    }

    const QMap<int, int> levels = prefs.rankLevels();
    QList<int> rankedGids = levels.keys();
    std::sort(rankedGids.begin(), rankedGids.end(), [&levels, &nameFor](int a, int b) {
        const int levelA = levels.value(a, 1);
        const int levelB = levels.value(b, 1);
        if (levelA != levelB) return levelA < levelB;
        return nameFor(a) < nameFor(b);
    });
    for (int gid : rankedGids) {
        QTreeWidgetItem *item = new QTreeWidgetItem(m_groupRankingTree);
        item->setText(0, QString::number(levels.value(gid, 1)));
        item->setText(1, nameFor(gid));
        item->setData(0, Qt::UserRole, gid);
        item->setToolTip(1, QString("gid %1").arg(gid));
    }

    if (edges.isEmpty()) {
        m_groupPrefsSummaryLabel->setText(
            "No group preferences recorded. Pick two groups above, or use "
            "\"Prefer group A/B\" in A vs B, to record one.");
    } else {
        m_groupPrefsSummaryLabel->setText(
            QString("%1 direct preference(s), %2 ranked group(s). "
                    "Pick two groups above, or use \"Prefer group A/B\" in A vs B.")
                .arg(edges.size()).arg(levels.size()));
    }
    LOG(QString("CurrentChoiceWidget: group preferences loaded db='%1' edges=%2 rankedGroups=%3")
        .arg(db.databaseName())
        .arg(edges.size())
        .arg(levels.size()));
    m_clearGroupPrefsButton->setEnabled(!edges.isEmpty());
}

void CurrentChoiceWidget::populateQueue()
{
    m_queueTree->clear();

    m_queueSummaryLabel->setText(
        QString("%1 candidates \u2022 %2 protected \u2022 %3 locked \u2014 %4 local files classified")
            .arg(m_queue.candidates().size())
            .arg(m_queue.protectedCount())
            .arg(m_queue.lockedFiles().size())
            .arg(m_queue.totalClassified()));

    int rank = 0;

    for (const DeletionCandidate &c : m_queue.candidates()) {
        ++rank;
        QTreeWidgetItem *item = new QTreeWidgetItem(m_queueTree);
        item->setText(0, QString::number(rank));
        item->setText(1, c.filePath);
        item->setText(2, c.animeName);
        item->setText(3, formatTier(c.tier));
        item->setText(4, c.reason);
        item->setData(0, Qt::UserRole, c.lid);
    }

    for (const DeletionCandidate &c : m_queue.lockedFiles()) {
        QTreeWidgetItem *item = new QTreeWidgetItem(m_queueTree);
        item->setText(0, QString::fromUtf8("\xF0\x9F\x94\x92"));   // 🔒
        item->setText(1, c.filePath);
        item->setText(2, c.animeName);
        item->setText(3, QString::fromUtf8("\u2014"));  // —
        item->setText(4, c.reason);
        item->setData(0, Qt::UserRole, c.lid);
        item->setData(0, Qt::UserRole + 1, true);  // isLocked flag
    }
}

void CurrentChoiceWidget::populateHistory()
{
    m_historyTree->clear();
    QString typeFilter = m_historyTypeFilter->currentText();
    QList<DeletionHistoryEntry> entries;
    if (typeFilter == "All types") {
        entries = m_history.allEntries(200);
    } else {
        entries = m_history.entriesByType(typeFilter);
    }

    for (const DeletionHistoryEntry &e : entries) {
        QTreeWidgetItem *item = new QTreeWidgetItem(m_historyTree);
        item->setText(0, QDateTime::fromSecsSinceEpoch(e.deletedAt).toString("yyyy-MM-dd hh:mm"));
        item->setText(1, e.filePath);
        item->setText(2, e.animeName);
        item->setText(3, e.deletionType);
        double sizeGB = e.fileSize / (1024.0 * 1024 * 1024);
        item->setText(4, sizeGB >= 1.0
                         ? QString("%1 GB").arg(sizeGB, 0, 'f', 1)
                         : QString("%1 MB").arg(e.fileSize / (1024.0 * 1024), 0, 'f', 0));
        item->setData(0, Qt::UserRole, e.id);
    }

    double totalFreedGB = m_history.totalSpaceFreed() / (1024.0 * 1024 * 1024);
    m_totalFreedLabel->setText(QString("Total freed: %1 GB").arg(totalFreedGB, 0, 'f', 1));
}

// ---------------------------------------------------------------------------
// Format helpers
// ---------------------------------------------------------------------------

QString CurrentChoiceWidget::formatFileDetails(const DeletionCandidate &c) const
{
    QStringList parts;
    if (!c.animeName.trimmed().isEmpty()) parts << c.animeName.trimmed();
    if (!c.episodeLabel.trimmed().isEmpty()) parts << c.episodeLabel.trimmed();
    if (!c.groupName.trimmed().isEmpty()) parts << QString("Group: %1").arg(c.groupName.trimmed());

    QStringList technical;
    if (!c.quality.trimmed().isEmpty()) technical << QString("Quality: %1").arg(c.quality.trimmed());
    if (!c.source.trimmed().isEmpty()) technical << QString("Source: %1").arg(c.source.trimmed());
    if (!c.resolution.trimmed().isEmpty()) technical << QString("Resolution: %1").arg(c.resolution.trimmed());
    if (!c.videoCodec.trimmed().isEmpty() || c.videoBitrate > 0) {
        QString video = c.videoCodec.trimmed();
        if (c.videoBitrate > 0) {
            video += video.isEmpty() ? QString("%1 kbps").arg(c.videoBitrate)
                                     : QString(" (%1 kbps)").arg(c.videoBitrate);
        }
        technical << QString("Video: %1").arg(video);
    }
    if (!c.audioCodec.trimmed().isEmpty() || c.audioBitrate > 0) {
        QString audio = c.audioCodec.trimmed();
        if (c.audioBitrate > 0) {
            audio += audio.isEmpty() ? QString("%1 kbps").arg(c.audioBitrate)
                                     : QString(" (%1 kbps)").arg(c.audioBitrate);
        }
        technical << QString("Audio: %1").arg(audio);
    }
    if (c.length > 0) technical << QString("Duration: %1").arg(formatDurationSeconds(c.length));
    const QString sizeText = formatBytes(c.fileSize);
    if (!sizeText.isEmpty()) technical << QString("Size: %1").arg(sizeText);
    if (!technical.isEmpty()) parts << technical.join(" | ");

    parts << QString("Tier: %1").arg(formatTier(c.tier));
    if (!c.reason.trimmed().isEmpty()) parts << c.reason.trimmed();
    if (c.locked) parts << QString::fromUtf8("\xF0\x9F\x94\x92 Locked");
    return parts.join("\n");
}

QString CurrentChoiceWidget::formatTier(int tier) const
{
    switch (tier) {
    case DeletionTier::HIDDEN_ANIME:          return "T0 Hidden anime";
    case DeletionTier::SUPERSEDED_REVISION:   return "T1 Superseded";
    case DeletionTier::LOW_QUALITY_DUPLICATE: return "T2 Low-quality dup";
    case DeletionTier::LANGUAGE_MISMATCH:     return "T3 Lang mismatch";
    case DeletionTier::LEARNED_PREFERENCE:    return "T4 Learned";
    case DeletionTier::PROTECTED:             return "Protected";
    default:                                   return "?";
    }
}

QString CurrentChoiceWidget::formatFactorsLog(const QMap<QString, double> &factors) const
{
    QStringList parts;
    for (auto it = factors.constBegin(); it != factors.constEnd(); ++it) {
        parts << QString("%1=%2").arg(it.key(), QString::number(it.value(), 'f', 4));
    }
    return parts.join(",");
}

QString CurrentChoiceWidget::formatWeightsLog() const
{
    return formatFactorsLog(m_learner.allWeights());
}

QString CurrentChoiceWidget::formatCandidateLog(const DeletionCandidate &c) const
{
    QMap<QString, double> factors = c.factorValues;
    if (factors.isEmpty() && c.lid > 0) {
        factors = m_queue.factorsFor(c.lid);
    }
    QStringList parts;
    parts << QString("lid=%1").arg(c.lid);
    parts << QString("aid=%1").arg(c.aid);
    parts << QString("eid=%1").arg(c.eid);
    parts << QString("tier=%1(%2)").arg(c.tier).arg(formatTier(c.tier));
    parts << QString("score=%1").arg(QString::number(c.learnedScore, 'f', 4));
    parts << QString("replacementLid=%1").arg(c.replacementLid);
    parts << QString("size=%1").arg(c.fileSize);
    parts << QString("locked=%1").arg(c.locked ? 1 : 0);
    parts << QString("gid=%1").arg(c.gid);
    parts << QString("group=\"%1\"").arg(c.groupName);
    parts << QString("anime=\"%1\"").arg(c.animeName);
    parts << QString("episode=\"%1\"").arg(c.episodeLabel);
    parts << QString("path=\"%1\"").arg(c.filePath);
    parts << QString("reason=\"%1\"").arg(c.reason);
    parts << QString("factors={%1}").arg(formatFactorsLog(factors));
    return parts.join(" ");
}

QString CurrentChoiceWidget::groupLabelFor(const DeletionCandidate &c)
{
    if (!c.groupName.trimmed().isEmpty()) return c.groupName.trimmed();
    if (c.gid > 0) return QStringLiteral("Group %1").arg(c.gid);
    return QStringLiteral("Unknown group");
}

void CurrentChoiceWidget::logPresentedChoice(const QString &mode,
                                             const QString &target,
                                             const QString &promptReason,
                                             const DeletionCandidate &a,
                                             const DeletionCandidate *b) const
{
    QString scoreDiff = "-";
    if (b) {
        scoreDiff = QString::number(m_learner.scoreDifference(
                    a.factorValues.isEmpty() ? m_queue.factorsFor(a.lid) : a.factorValues,
                    b->factorValues.isEmpty() ? m_queue.factorsFor(b->lid) : b->factorValues), 'f', 4);
    }
    LOG(QString("[Choice] presented mode=%1 target=%2 prompt=\"%3\" A={%4} B={%5} "
                "weights={%6} trained=%7 choices=%8 scoreDiff=%9")
        .arg(mode,
             target.isEmpty() ? QStringLiteral("<none>") : target,
             promptReason,
             formatCandidateLog(a),
             b ? formatCandidateLog(*b) : QStringLiteral("<none>"),
             formatWeightsLog())
        .arg(m_learner.isTrained() ? 1 : 0)
        .arg(m_learner.totalChoicesMade())
        .arg(scoreDiff));
}

// ---------------------------------------------------------------------------
// Queue inspection (read-only A vs B)
// ---------------------------------------------------------------------------

void CurrentChoiceWidget::showCandidateInAvsB(const DeletionCandidate &c, bool isLocked)
{
    clearCards();
    m_currentA = c;
    m_currentB = DeletionCandidate();
    m_currentTarget = QStringLiteral("__manual__");
    m_currentPromptReason = QStringLiteral("Manual queue inspection");
    logPresentedChoice(isLocked ? "manual-locked" : "manual-single",
                       QStringLiteral("__manual__"), m_currentPromptReason, c, nullptr);
    showCardForSide(c.aid, m_sideALayout, m_cardA);
    m_infoALabel->setText(QString("[A] %1\n%2").arg(c.filePath, formatFileDetails(c)));
    updateGroupPreferenceButtons(c, nullptr);

    if (isLocked) {
        m_currentALid = c.lid;
        m_currentBLid = -1;
        m_readOnlyMode = false;
        m_avsbStatusLabel->setText(QString::fromUtf8("\xF0\x9F\x94\x92 Locked file"));
        m_infoBLabel->setText("");
        // Manual deletion is allowed after an explicit confirmation; the lock
        // only blocks automatic/queue deletion.
        m_deleteAButton->setVisible(true);
        m_deleteAButton->setText("Delete A");
        m_deleteBButton->setVisible(false);
        m_skipButton->setVisible(true);
        m_backToQueueButton->setVisible(true);
    } else {
        m_currentALid = c.lid;
        m_currentBLid = -1;
        m_readOnlyMode = false;
        m_avsbStatusLabel->setText(QString("Queue item \u2014 %1").arg(formatTier(c.tier)));
        m_infoBLabel->setText("");
        m_deleteAButton->setVisible(true);
        m_deleteAButton->setText("Delete A");
        m_deleteBButton->setVisible(false);
        m_skipButton->setVisible(true);
        m_backToQueueButton->setVisible(true);
    }
}

void CurrentChoiceWidget::showCandidatePair(const DeletionCandidate &a, const DeletionCandidate &b,
                                            const QString &promptReason)
{
    clearCards();
    m_currentALid = a.lid;
    m_currentBLid = b.lid;
    m_currentA = a;
    m_currentB = b;
    m_currentTarget = QStringLiteral("__manual__");
    m_currentPromptReason = promptReason.isEmpty()
        ? QStringLiteral("Manual queue selection")
        : promptReason;
    m_readOnlyMode = false;
    logPresentedChoice("manual-pair", QStringLiteral("__manual__"), m_currentPromptReason, a, &b);

    QString status = QString("Queue item \u2014 %1").arg(formatTier(a.tier));
    if (!m_currentPromptReason.isEmpty()) {
        status += QString("\n%1").arg(m_currentPromptReason);
    }
    m_avsbStatusLabel->setText(status);
    showCardForSide(a.aid, m_sideALayout, m_cardA);
    m_infoALabel->setText(QString("[A] %1\n%2").arg(a.filePath, formatFileDetails(a)));
    showCardForSide(b.aid, m_sideBLayout, m_cardB);
    m_infoBLabel->setText(QString("[B] %1\n%2").arg(b.filePath, formatFileDetails(b)));
    updateGroupPreferenceButtons(a, &b);

    m_deleteAButton->setVisible(true);
    m_deleteAButton->setText("Delete A");
    m_deleteBButton->setVisible(true);
    m_skipButton->setVisible(true);
    m_backToQueueButton->setVisible(true);
}

void CurrentChoiceWidget::updateGroupPreferenceButtons(const DeletionCandidate &a,
                                                       const DeletionCandidate *b)
{
    const bool eligible = b
        && a.gid > 0 && b->gid > 0 && a.gid != b->gid;
    m_preferGroupAButton->setVisible(eligible);
    m_preferGroupBButton->setVisible(eligible);
    if (!eligible) return;
    m_preferGroupAButton->setToolTip(
        QString("Record group preference: %1 > %2")
            .arg(groupLabelFor(a), groupLabelFor(*b)));
    m_preferGroupBButton->setToolTip(
        QString("Record group preference: %1 > %2")
            .arg(groupLabelFor(*b), groupLabelFor(a)));
}

// ---------------------------------------------------------------------------
// Card helpers
// ---------------------------------------------------------------------------

void CurrentChoiceWidget::clearCards()
{
    auto releaseCard = [](AnimeCard *&card) {
        if (!card) {
            return;
        }
        // Close any popup menu owned by this card before retiring it. Card
        // context menus are non-blocking, but a queue rebuild can refresh
        // this widget while such a menu is still open.
        if (QWidget *popup = QApplication::activePopupWidget()) {
            if (popup == card || popup->parentWidget() == card) {
                popup->close();
            }
        }
        // Refresh can run from queueRebuilt signals/timers while widget or
        // event callbacks still hold references to the card. Detach it from
        // the visible layout immediately and defer destruction to the event
        // loop instead of deleting it synchronously in the middle of those
        // callbacks.
        card->hide();
        card->deleteLater();
        card = nullptr;
    };

    if (m_cardA) {
        m_sideALayout->removeWidget(m_cardA);
        releaseCard(m_cardA);
    }
    if (m_cardB) {
        m_sideBLayout->removeWidget(m_cardB);
        releaseCard(m_cardB);
    }
}

void CurrentChoiceWidget::showCardForSide(int aid, QVBoxLayout *container, AnimeCard *&cardSlot)
{
    const MainThreadPhaseGuard phaseGuard("CurrentChoiceWidget::showCardForSide");
    if (aid <= 0) return;
    AnimeCard *card = m_cardManager.createStandaloneCard(aid, this);
    if (!card) return;
    cardSlot = card;
    card->setFixedSize(AnimeCard::getCardSize());
    // Insert card before the info label (which is always the last widget)
    container->insertWidget(0, card);
}

DeletionCandidate CurrentChoiceWidget::queryFileDetails(int lid) const
{
    DeletionCandidate c;
    c.lid = lid;
    QSqlDatabase db = QSqlDatabase::database();
    const QString animeTitleExpr = QStringLiteral(
        "COALESCE(NULLIF(a.nameromaji, ''), "
        "(SELECT t.title FROM anime_titles t WHERE t.aid = a.aid "
        "ORDER BY CASE WHEN t.type = 1 AND t.language = 'x-jat' THEN 0 "
        "WHEN t.type = 1 THEN 1 "
        "WHEN t.type = 4 AND t.language = 'en' THEN 2 "
        "WHEN t.type = 2 AND t.language = 'x-jat' THEN 3 "
        "WHEN t.type = 4 THEN 4 "
        "WHEN t.type = 2 THEN 5 ELSE 6 END, t.title LIMIT 1), '')");
    QSqlQuery q(db);
    q.prepare(QString("SELECT lf.path, %1, m.aid, m.eid, f.gid, g.name, "
              "f.quality, f.source, f.resolution, f.codec_video, f.bitrate_video, "
              "f.codec_audio, f.bitrate_audio, f.length, f.size, f.state, "
              "e.epno, e.name, e.nameromaji "
              "FROM mylist m "
              "LEFT JOIN local_files lf ON lf.id = m.local_file "
              "LEFT JOIN anime a ON a.aid = m.aid "
              "LEFT JOIN file f ON f.fid = m.fid "
              "LEFT JOIN `group` g ON g.gid = f.gid "
              "LEFT JOIN episode e ON e.eid = m.eid "
              "WHERE m.lid = :lid AND m.state != 3").arg(animeTitleExpr));
    q.bindValue(":lid", lid);
    if (q.exec() && q.next()) {
        c.filePath     = q.value(0).toString();
        c.animeName    = q.value(1).toString();
        c.aid          = q.value(2).toInt();
        c.eid          = q.value(3).toInt();
        c.gid          = q.value(4).toInt();
        c.groupName    = q.value(5).toString();
        c.quality      = q.value(6).toString();
        c.source       = q.value(7).toString();
        c.resolution   = q.value(8).toString();
        c.videoCodec   = q.value(9).toString();
        c.videoBitrate = q.value(10).toInt();
        c.audioCodec   = q.value(11).toString();
        c.audioBitrate = q.value(12).toInt();
        c.length       = q.value(13).toInt();
        c.fileSize     = q.value(14).toLongLong();
        c.state        = q.value(15).toInt();
        QString episodeName = q.value(17).toString().trimmed();
        if (episodeName.isEmpty()) episodeName = q.value(18).toString().trimmed();
        c.episodeLabel = formatEpisodeLabel(q.value(16).toString(), episodeName);
    }
    return c;
}

// ---------------------------------------------------------------------------
// Slots
// ---------------------------------------------------------------------------

void CurrentChoiceWidget::onDeleteAClicked()
{
    if (m_deletePending || m_currentALid <= 0) return;
    if (m_currentBLid > 0) {
        // A vs B: delete A, keep B
        const int keptLid = m_currentBLid;
        const int deletedLid = m_currentALid;
        const bool isGroup = (m_currentTarget == QLatin1String("group_preference"));
        const bool isManual = (m_currentTarget == QLatin1String("__manual__"));
        const bool isWeighted = !m_currentTarget.isEmpty() && !isGroup && !isManual;
        const bool sameEpisodeGroupPair =
            m_currentA.eid > 0 && m_currentA.eid == m_currentB.eid
            && m_currentA.gid > 0 && m_currentB.gid > 0
            && m_currentA.gid != m_currentB.gid;
        QString reason = m_currentPromptReason;
        QString deletionType;
        if (isGroup) {
            reason = QString("Group preference: %1 > %2")
                .arg(groupLabelFor(m_currentB), groupLabelFor(m_currentA));
            deletionType = QStringLiteral("group_preference");
            LOG(QString("[Choice] group-preference keptGroup=\"%1\" over deletedGroup=\"%2\" "
                        "keptGid=%3 deletedGid=%4 keptLid=%5 deletedLid=%6")
                .arg(groupLabelFor(m_currentB), groupLabelFor(m_currentA))
                .arg(m_currentB.gid).arg(m_currentA.gid)
                .arg(keptLid).arg(deletedLid));
        } else if (isWeighted) {
            reason = QString("Single-factor choice (%1): kept lid %2 over lid %3")
                .arg(m_currentTarget).arg(keptLid).arg(deletedLid);
            deletionType = QStringLiteral("user_avsb");
            LOG(QString("[Choice] weighted target=%1 keptLid=%2 deletedLid=%3")
                .arg(m_currentTarget).arg(keptLid).arg(deletedLid));
        } else if (isManual) {
            reason = QStringLiteral("Manual queue selection");
            deletionType = QStringLiteral("manual");
            LOG(QString("[Choice] manual action=delete-A keptLid=%1 deletedLid=%2")
                .arg(keptLid).arg(deletedLid));
        }
        if (isWeighted || isGroup) {
            m_queue.recordChoice(keptLid, deletedLid, m_currentTarget);
        }
        if (sameEpisodeGroupPair && !isGroup) {
            m_queue.recordGroupPreferenceForLids(keptLid, deletedLid);
        }
        emit deleteFileRequested(deletedLid, reason, deletionType);
    } else {
        // Single confirmation: delete, no learning
        if (m_currentA.locked) {
            const QMessageBox::StandardButton reply = QMessageBox::question(
                this, "Delete Locked File",
                "This file is locked against automatic deletion.\n\n"
                "Delete it manually anyway?",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
            if (reply != QMessageBox::Yes) {
                return;
            }
        }
        LOG(QString("[Choice] selected mode=single action=confirm-delete deletedLid=%1 locked=%2")
            .arg(m_currentALid).arg(m_currentA.locked ? 1 : 0));
        const QString reason = m_currentA.locked
            ? QStringLiteral("Manual deletion of locked file")
            : (m_currentPromptReason.isEmpty() ? m_currentA.reason
                                               : m_currentPromptReason);
        const QString deletionType = (m_currentTarget == QLatin1String("__manual__")
                                      || m_currentA.locked)
            ? QStringLiteral("manual") : QString();
        emit deleteFileRequested(m_currentALid, reason, deletionType);
    }

    // Do not refresh synchronously here. Card creation checks local file
    // existence, which can block behind the background deletion on the same
    // volume. Wait for the deletion result / queue rebuild to refresh while
    // keeping the action buttons disabled so the same lid cannot be requested
    // twice.
    m_deletePending = true;
    m_deleteAButton->setEnabled(false);
    m_deleteBButton->setEnabled(false);
    m_skipButton->setEnabled(false);
}

void CurrentChoiceWidget::onDeleteBClicked()
{
    if (m_deletePending || m_currentBLid <= 0) return;
    // A vs B: delete B, keep A
    const int keptLid = m_currentALid;
    const int deletedLid = m_currentBLid;
    const bool isGroup = (m_currentTarget == QLatin1String("group_preference"));
    const bool isManual = (m_currentTarget == QLatin1String("__manual__"));
    const bool isWeighted = !m_currentTarget.isEmpty() && !isGroup && !isManual;
    const bool sameEpisodeGroupPair =
        m_currentA.eid > 0 && m_currentA.eid == m_currentB.eid
        && m_currentA.gid > 0 && m_currentB.gid > 0
        && m_currentA.gid != m_currentB.gid;
    QString reason = m_currentPromptReason;
    QString deletionType;
    if (isGroup) {
        reason = QString("Group preference: %1 > %2")
            .arg(groupLabelFor(m_currentA), groupLabelFor(m_currentB));
        deletionType = QStringLiteral("group_preference");
        LOG(QString("[Choice] group-preference keptGroup=\"%1\" over deletedGroup=\"%2\" "
                    "keptGid=%3 deletedGid=%4 keptLid=%5 deletedLid=%6")
            .arg(groupLabelFor(m_currentA), groupLabelFor(m_currentB))
            .arg(m_currentA.gid).arg(m_currentB.gid)
            .arg(keptLid).arg(deletedLid));
    } else if (isWeighted) {
        reason = QString("Single-factor choice (%1): kept lid %2 over lid %3")
            .arg(m_currentTarget).arg(keptLid).arg(deletedLid);
        deletionType = QStringLiteral("user_avsb");
        LOG(QString("[Choice] weighted target=%1 keptLid=%2 deletedLid=%3")
            .arg(m_currentTarget).arg(keptLid).arg(deletedLid));
    } else if (isManual) {
        reason = QStringLiteral("Manual queue selection");
        deletionType = QStringLiteral("manual");
        LOG(QString("[Choice] manual action=delete-B keptLid=%1 deletedLid=%2")
            .arg(keptLid).arg(deletedLid));
    }
    if (isWeighted || isGroup) {
        m_queue.recordChoice(keptLid, deletedLid, m_currentTarget);
    }
    if (sameEpisodeGroupPair && !isGroup) {
        m_queue.recordGroupPreferenceForLids(keptLid, deletedLid);
    }
    emit deleteFileRequested(deletedLid, reason, deletionType);

    // Do not refresh synchronously here; see onDeleteAClicked().
    m_deletePending = true;
    m_deleteAButton->setEnabled(false);
    m_deleteBButton->setEnabled(false);
    m_skipButton->setEnabled(false);
}

void CurrentChoiceWidget::onSkipClicked()
{
    // Skip — no learning, no deletion
    LOG(QString("[Choice] skipped mode=%1 target=%2 A=%3 B=%4")
        .arg(m_currentBLid > 0 ? "avsb" : "single")
        .arg(m_currentTarget.isEmpty() ? QStringLiteral("<none>") : m_currentTarget)
        .arg(m_currentALid).arg(m_currentBLid));
    clearPreviewPin();
    clearAvsB();
}

void CurrentChoiceWidget::onRunNowClicked()
{
    emit runNowRequested();
}

void CurrentChoiceWidget::onPauseClicked()
{
    emit pauseRequested();
}

void CurrentChoiceWidget::onResetWeightsClicked()
{
    // Double confirmation per design doc (Q7/Q14)
    auto r1 = QMessageBox::warning(this, "Reset Weights",
                "This will reset all learned weights to 0 and clear all A vs B choice history.\n"
                "This action cannot be undone.\n\nContinue?",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (r1 != QMessageBox::Yes) return;

    auto r2 = QMessageBox::warning(this, "Confirm Reset",
                "Are you sure? All learned deletion preferences will be lost.",
                QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (r2 != QMessageBox::Yes) return;

    m_learner.resetAllWeights();
    refresh();
}

void CurrentChoiceWidget::recordGroupPreferenceFromChoice(bool preferA)
{
    if (m_currentALid <= 0 || m_currentBLid <= 0) return;
    const DeletionCandidate &higher = preferA ? m_currentA : m_currentB;
    const DeletionCandidate &lower = preferA ? m_currentB : m_currentA;
    if (higher.gid <= 0 || lower.gid <= 0 || higher.gid == lower.gid) return;

    GroupPreferenceManager &prefs = m_queue.groupPreferences();
    const bool alreadyImplied = prefs.isHigher(higher.gid, lower.gid);
    const bool ok = prefs.recordPreference(higher.gid, lower.gid);
    LOG(QString("[Choice] group-preference source=avsb preferredGroup=\"%1\" otherGroup=\"%2\" "
                "preferredGid=%3 otherGid=%4 already=%5 ok=%6")
        .arg(groupLabelFor(higher), groupLabelFor(lower))
        .arg(higher.gid).arg(lower.gid)
        .arg(alreadyImplied ? 1 : 0).arg(ok ? 1 : 0));
    if (!ok) return;

    m_queue.scheduleRebuild();
    populateGroupPreferences();
    m_avsbStatusLabel->setText(
        QString("Group preference recorded: %1 > %2%3\nQueue will rebuild.")
            .arg(groupLabelFor(higher), groupLabelFor(lower),
                 alreadyImplied ? QStringLiteral(" (already recorded)") : QString()));
}

void CurrentChoiceWidget::onPreferGroupAClicked()
{
    recordGroupPreferenceFromChoice(true);
}

void CurrentChoiceWidget::onPreferGroupBClicked()
{
    recordGroupPreferenceFromChoice(false);
}

void CurrentChoiceWidget::onAddGroupPreferenceClicked()
{
    const int higherGid = m_groupPrefHigherCombo->currentData().toInt();
    const int lowerGid = m_groupPrefLowerCombo->currentData().toInt();
    if (higherGid <= 0 || lowerGid <= 0 || higherGid == lowerGid) {
        QMessageBox::information(
            this, "Add Group Preference",
            "Pick two different groups: the first is preferred over the second.");
        return;
    }

    GroupPreferenceManager &prefs = m_queue.groupPreferences();
    const bool alreadyImplied = prefs.isHigher(higherGid, lowerGid);
    const QString higherName = m_groupPrefHigherCombo->currentText();
    const QString lowerName = m_groupPrefLowerCombo->currentText();
    const bool ok = prefs.recordPreference(higherGid, lowerGid);
    LOG(QString("[Choice] group-preference source=panel preferredGroup=\"%1\" otherGroup=\"%2\" "
                "preferredGid=%3 otherGid=%4 already=%5 ok=%6")
        .arg(higherName, lowerName)
        .arg(higherGid).arg(lowerGid)
        .arg(alreadyImplied ? 1 : 0).arg(ok ? 1 : 0));
    if (!ok) {
        QMessageBox::warning(this, "Add Group Preference",
                             "Could not record that group preference.");
        return;
    }
    m_queue.scheduleRebuild();
    populateGroupPreferences();
}

void CurrentChoiceWidget::onRemoveGroupPreferenceClicked()
{
    GroupPreferenceManager &prefs = m_queue.groupPreferences();

    const QList<QTreeWidgetItem *> edgeSel = m_groupEdgeTree->selectedItems();
    if (!edgeSel.isEmpty()) {
        QTreeWidgetItem *item = edgeSel.first();
        const int higherGid = item->data(0, Qt::UserRole).toInt();
        const int lowerGid = item->data(1, Qt::UserRole).toInt();
        if (prefs.removePreference(higherGid, lowerGid)) {
            m_queue.scheduleRebuild();
            populateGroupPreferences();
        }
        return;
    }

    const QList<QTreeWidgetItem *> rankSel = m_groupRankingTree->selectedItems();
    if (!rankSel.isEmpty()) {
        QTreeWidgetItem *item = rankSel.first();
        const int gid = item->data(0, Qt::UserRole).toInt();
        const QString label = item->text(1);
        const auto reply = QMessageBox::question(
            this, "Remove Group Preferences",
            QString("Remove all group preferences involving %1?").arg(label),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (reply != QMessageBox::Yes) {
            return;
        }
        if (prefs.removePreferencesForGroup(gid) > 0) {
            m_queue.scheduleRebuild();
            populateGroupPreferences();
        }
    }
}

void CurrentChoiceWidget::onClearGroupPreferencesClicked()
{
    GroupPreferenceManager &prefs = m_queue.groupPreferences();
    if (prefs.allPreferences().isEmpty()) {
        return;
    }
    const auto reply = QMessageBox::question(
        this, "Clear Group Preferences",
        "Remove all recorded group preferences?\n"
        "This cannot be undone. Learned factor weights are not affected.",
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (reply != QMessageBox::Yes) {
        return;
    }
    prefs.clearPreferences();
    m_queue.scheduleRebuild();
    populateGroupPreferences();
}

void CurrentChoiceWidget::onQueueItemClicked(QTreeWidgetItem *item, int /*column*/)
{
    if (!item) return;
    int lid = item->data(0, Qt::UserRole).toInt();
    bool isLocked = item->data(0, Qt::UserRole + 1).toBool();

    LOG(QString("[Queue] Click lid=%1 locked=%2").arg(lid).arg(isLocked));

    if (isLocked) {
        for (const DeletionCandidate &c : m_queue.lockedFiles()) {
            if (c.lid == lid) {
                m_previewPin = PreviewPinKind::QueueItem;
                m_previewPinLid = lid;
                m_previewPinHistoryId = -1;
                showCandidateInAvsB(c, true);
                break;
            }
        }
        return;
    }

    const auto &candidates = m_queue.candidates();
    for (int i = 0; i < candidates.size(); ++i) {
        if (candidates[i].lid != lid) continue;
        const DeletionCandidate &c = candidates[i];

        LOG(QString("[Queue] Found candidate lid=%1 tier=%2 replacementLid=%3")
            .arg(c.lid).arg(c.tier).arg(c.replacementLid));

        m_previewPin = PreviewPinKind::QueueItem;
        m_previewPinLid = lid;
        m_previewPinHistoryId = -1;
        showQueueCandidate(c, i);
        break;
    }
}

void CurrentChoiceWidget::onHistoryItemClicked(QTreeWidgetItem *item, int /*column*/)
{
    if (!item) return;
    int historyId = item->data(0, Qt::UserRole).toInt();

    QList<DeletionHistoryEntry> entries = m_history.allEntries(5000);
    for (const DeletionHistoryEntry &e : entries) {
        if (e.id == historyId) {
            m_previewPin = PreviewPinKind::HistoryEntry;
            m_previewPinLid = -1;
            m_previewPinHistoryId = historyId;
            populateAvsBReadOnly(e);
            break;
        }
    }
}

void CurrentChoiceWidget::onHistoryFilterChanged()
{
    populateHistory();
}
