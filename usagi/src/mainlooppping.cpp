#include "mainlooppping.h"
#include "logger.h"
#include <QString>
#include <QThread>
#include <QDateTime>
#include <QTimeZone>
#include <QJsonDocument>

std::atomic<MainLoopPing *> MainLoopPing::s_instance{nullptr};

namespace {
thread_local const char* tlsActivePhase = nullptr;
thread_local qint64 tlsActivePhaseStartMs = 0;

struct PhaseHistoryInterval {
    QByteArray name;
    qint64 startMs = 0;
    qint64 endMs = 0;
    quint64 sequence = 0;
};

constexpr int kPhaseHistoryCapacity = 128;
thread_local PhaseHistoryInterval tlsPhaseHistory[kPhaseHistoryCapacity];
thread_local int tlsPhaseHistoryCount = 0;
thread_local int tlsPhaseHistoryNext = 0;
thread_local quint64 tlsPhaseHistorySequence = 0;

qint64 currentUtcMs()
{
    return QDateTime::currentDateTimeUtc().toMSecsSinceEpoch();
}

void recordPhaseInterval(const char* phaseName, qint64 startMs, qint64 endMs)
{
    if (phaseName == nullptr) {
        return;
    }
    PhaseHistoryInterval &slot = tlsPhaseHistory[tlsPhaseHistoryNext];
    slot.name = QByteArray(phaseName);
    slot.startMs = startMs;
    slot.endMs = endMs;
    slot.sequence = ++tlsPhaseHistorySequence;
    if (tlsPhaseHistoryCount < kPhaseHistoryCapacity) {
        ++tlsPhaseHistoryCount;
    }
    tlsPhaseHistoryNext = (tlsPhaseHistoryNext + 1) % kPhaseHistoryCapacity;
}

struct PhaseCandidateSelection {
    bool found = false;
    bool coversDeadline = false;
    qint64 overlapMs = 0;
    qint64 durationMs = 0;
    qint64 startMs = 0;
    quint64 sequence = 0;
    QByteArray name;
};

void considerPhaseInterval(PhaseCandidateSelection &best, const QByteArray &name,
                           qint64 startMs, qint64 endMs, quint64 sequence,
                           qint64 deadlineMs, qint64 wakeMs, qint64 minNonCoverOverlapMs)
{
    if (name.isEmpty() || endMs < startMs) {
        return;
    }
    const qint64 overlapStart = qMax(startMs, deadlineMs);
    const qint64 overlapEnd = qMin(endMs, wakeMs);
    const qint64 overlapMs = overlapEnd - overlapStart;
    if (overlapMs <= 0) {
        return;
    }
    const bool coversDeadline = (startMs <= deadlineMs && deadlineMs <= endMs);
    // Honesty threshold: a phase that does not cover the stall deadline must
    // account for a substantial portion of the stall window; tiny unrelated
    // overlaps must not be named.
    if (!coversDeadline && overlapMs < minNonCoverOverlapMs) {
        return;
    }
    const qint64 durationMs = qMax<qint64>(0, endMs - startMs);

    bool better = false;
    if (!best.found) {
        better = true;
    } else if (coversDeadline != best.coversDeadline) {
        better = coversDeadline;
    } else if (coversDeadline) {
        if (startMs != best.startMs) {
            better = startMs > best.startMs;
        } else {
            better = sequence > best.sequence;
        }
    } else if (overlapMs != best.overlapMs) {
        better = overlapMs > best.overlapMs;
    } else if (startMs != best.startMs) {
        better = startMs > best.startMs;
    } else {
        better = sequence > best.sequence;
    }

    if (better) {
        best.found = true;
        best.coversDeadline = coversDeadline;
        best.overlapMs = overlapMs;
        best.durationMs = durationMs;
        best.startMs = startMs;
        best.sequence = sequence;
        best.name = name;
    }
}
}

MainThreadPhaseGuard::MainThreadPhaseGuard(const char* phaseName)
    : m_phase(phaseName != nullptr ? phaseName : "unknown")
    , m_previousPhase(tlsActivePhase)
    , m_previousStartMs(tlsActivePhaseStartMs)
    , m_startMs(currentUtcMs())
{
    tlsActivePhase = m_phase;
    tlsActivePhaseStartMs = m_startMs;
}

MainThreadPhaseGuard::MainThreadPhaseGuard(const QString& phaseName)
    : m_ownedPhase(phaseName.toUtf8())
    , m_phase(m_ownedPhase.constData())
    , m_previousPhase(tlsActivePhase)
    , m_previousStartMs(tlsActivePhaseStartMs)
    , m_startMs(currentUtcMs())
{
    tlsActivePhase = m_phase;
    tlsActivePhaseStartMs = m_startMs;
}

MainThreadPhaseGuard::~MainThreadPhaseGuard()
{
    const qint64 endMs = currentUtcMs();
    recordPhaseInterval(m_phase, m_startMs, endMs);
    tlsActivePhase = m_previousPhase;
    tlsActivePhaseStartMs = m_previousStartMs;
}

QString MainLoopPing::activePhaseSummary()
{
    if (tlsActivePhase == nullptr) {
        return QStringLiteral("phase=none");
    }
    const qint64 elapsedMs = qMax<qint64>(0, currentUtcMs() - tlsActivePhaseStartMs);
    return QStringLiteral("phase=%1 phaseElapsedMs=%2")
        .arg(QString::fromUtf8(tlsActivePhase))
        .arg(elapsedMs);
}

QString MainLoopPing::phaseWindowSummary(qint64 deadlineMs, qint64 wakeMs)
{
    if (wakeMs < deadlineMs) {
        const qint64 swapMs = deadlineMs;
        deadlineMs = wakeMs;
        wakeMs = swapMs;
    }

    const qint64 windowMs = wakeMs - deadlineMs;
    const qint64 minNonCoverOverlapMs = qMax<qint64>(250, windowMs / 2);

    PhaseCandidateSelection best;
    for (int i = 0; i < tlsPhaseHistoryCount; ++i) {
        const PhaseHistoryInterval &interval = tlsPhaseHistory[i];
        considerPhaseInterval(best, interval.name, interval.startMs, interval.endMs,
                              interval.sequence, deadlineMs, wakeMs,
                              minNonCoverOverlapMs);
    }
    if (tlsActivePhase != nullptr) {
        const QByteArray activeName(tlsActivePhase);
        considerPhaseInterval(best, activeName, tlsActivePhaseStartMs, wakeMs,
                              tlsPhaseHistorySequence + 1, deadlineMs, wakeMs,
                              minNonCoverOverlapMs);
    }
    if (!best.found) {
        return QStringLiteral("phase=none");
    }
    return QStringLiteral("phase=%1 phaseElapsedMs=%2 phaseOverlapMs=%3")
        .arg(QString::fromUtf8(best.name))
        .arg(best.durationMs)
        .arg(best.overlapMs);
}

MainLoopPing::MainLoopPing(QObject* parent)
    : QObject(parent)
    , m_expected(0)
{
    m_clock.start();
    m_expected = m_clock.elapsed() + IntervalMs;
    m_nextStatsLogMs = m_clock.elapsed() + StatsLogIntervalMs;

    LOG(QStringLiteral("MainLoopPing started: intervalMs=%1 warnThresholdMs=%2 statsIntervalMs=%3")
            .arg(IntervalMs)
            .arg(WarnThreshold)
            .arg(StatsLogIntervalMs));

    m_timer.setInterval(IntervalMs);
    m_timer.setTimerType(Qt::PreciseTimer);

    connect(&m_timer, &QTimer::timeout, this, &MainLoopPing::onTimeout);

    m_timer.start();

    // Set singleton after full construction
    s_instance.store(this, std::memory_order_release);
}

MainLoopPing::~MainLoopPing()
{
    MainLoopPing *expected = this;
    s_instance.compare_exchange_strong(expected, nullptr, std::memory_order_release);
}

MainLoopPing *MainLoopPing::instance()
{
    return s_instance.load(std::memory_order_acquire);
}

void MainLoopPing::onTimeout()
{
    const qint64 now = m_clock.elapsed();
    const qint64 delay = now - m_expected;

    m_totalPings.fetch_add(1, std::memory_order_relaxed);
    m_lastPingTimestampMs.store(QDateTime::currentMSecsSinceEpoch(),
                                std::memory_order_relaxed);

    // Update worst delay (lock-free CAS loop)
    qint64 prev = m_worstDelayMs.load(std::memory_order_relaxed);
    while (delay > prev) {
        if (m_worstDelayMs.compare_exchange_weak(prev, delay,
                                                  std::memory_order_relaxed)) {
            break;
        }
    }

    if (delay > WarnThreshold) {
        m_warningCount.fetch_add(1, std::memory_order_relaxed);
        m_lastWarningTimestampMs.store(QDateTime::currentMSecsSinceEpoch(),
                                       std::memory_order_relaxed);

        QThread* mainThread = QThread::currentThread();
        QString threadName = mainThread->objectName();
        if (threadName.isEmpty()) {
            threadName = QStringLiteral("main");
        }

        QString message = QStringLiteral("Main loop blocked for ~%1 ms [thread: %2 (0x%3)]")
                   .arg(delay)
                   .arg(threadName)
                   .arg(reinterpret_cast<quintptr>(mainThread), 0, 16);

        // Diagnostic probe (stall-window attribution): the log timestamp is
        // the wake time; the stall covers [deadline, wake]. Emit both UTC
        // bounds so operation issue-to-completion walls can be correlated to
        // an exact stall window instead of a single wake timestamp.
        const QDateTime wakeUtc = QDateTime::currentDateTimeUtc();
        const QDateTime deadlineUtc = wakeUtc.addMSecs(-delay);
        message += QStringLiteral(" [deadline=%1 wake=%2]")
                       .arg(deadlineUtc.toString(Qt::ISODateWithMs),
                            wakeUtc.toString(Qt::ISODateWithMs));
        message += QStringLiteral(" [%1]").arg(
            phaseWindowSummary(deadlineUtc.toMSecsSinceEpoch(),
                               wakeUtc.toMSecsSinceEpoch()));

        // Add critical note for severe blocking (> 1 second)
        if (delay > 1000) {
            message += QStringLiteral(" - CRITICAL: Severe blocking detected! This needs immediate investigation and fix.");
        }

        LOG(message);
        // Reset expected time to avoid accumulating delays
        m_expected = now + IntervalMs;
    } else {
        // Normal case: increment expected time by interval
        m_expected += IntervalMs;
    }

    if (now >= m_nextStatsLogMs) {
        LOG(QStringLiteral("MainLoopPing stats: %1")
                .arg(QString::fromUtf8(QJsonDocument(toJson())
                                           .toJson(QJsonDocument::Compact))));
        m_nextStatsLogMs = now + StatsLogIntervalMs;
    }
}

QJsonObject MainLoopPing::toJson() const
{
    QJsonObject obj;
    obj[QStringLiteral("totalPings")]   = totalPings();
    obj[QStringLiteral("warningCount")] = warningCount();
    obj[QStringLiteral("worstDelayMs")] = worstDelayMs();

    qint64 lastPing = lastPingTimestampMs();
    if (lastPing > 0) {
        obj[QStringLiteral("lastPingTimestamp")] =
            QDateTime::fromMSecsSinceEpoch(lastPing, QTimeZone::UTC)
                .toString(Qt::ISODateWithMs);
    } else {
        obj[QStringLiteral("lastPingTimestamp")] = QJsonValue();
    }

    qint64 lastWarn = lastWarningTimestampMs();
    if (lastWarn > 0) {
        obj[QStringLiteral("lastWarningTimestamp")] =
            QDateTime::fromMSecsSinceEpoch(lastWarn, QTimeZone::UTC)
                .toString(Qt::ISODateWithMs);
    } else {
        obj[QStringLiteral("lastWarningTimestamp")] = QJsonValue();
    }

    return obj;
}

void MainLoopPing::reset()
{
    m_totalPings.store(0, std::memory_order_relaxed);
    m_warningCount.store(0, std::memory_order_relaxed);
    m_worstDelayMs.store(0, std::memory_order_relaxed);
    m_lastPingTimestampMs.store(0, std::memory_order_relaxed);
    m_lastWarningTimestampMs.store(0, std::memory_order_relaxed);
}

qint64 MainLoopPing::totalPings() const
{
    return m_totalPings.load(std::memory_order_relaxed);
}

qint64 MainLoopPing::warningCount() const
{
    return m_warningCount.load(std::memory_order_relaxed);
}

qint64 MainLoopPing::worstDelayMs() const
{
    return m_worstDelayMs.load(std::memory_order_relaxed);
}

qint64 MainLoopPing::lastPingTimestampMs() const
{
    return m_lastPingTimestampMs.load(std::memory_order_relaxed);
}

qint64 MainLoopPing::lastWarningTimestampMs() const
{
    return m_lastWarningTimestampMs.load(std::memory_order_relaxed);
}
