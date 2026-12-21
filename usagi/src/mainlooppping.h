#ifndef MAINLOOPPING_H
#define MAINLOOPPING_H

#include <QObject>
#include <QTimer>
#include <QElapsedTimer>
#include <QJsonObject>
#include <QDateTime>
#include <QByteArray>
#include <QString>
#include <atomic>

/**
 * @brief Diagnostic main-thread active-phase marker (no behavior change).
 *
 * Records the coarse main-thread operation currently executing so a
 * MainLoopPing warning fired after a block can name the active phase and its
 * elapsed time instead of only the raw stall window. Nested guards restore the
 * enclosing phase. Must only be created/destroyed on the main thread.
 */
class MainThreadPhaseGuard
{
public:
    explicit MainThreadPhaseGuard(const char* phaseName);
    explicit MainThreadPhaseGuard(const QString& phaseName);
    ~MainThreadPhaseGuard();

    MainThreadPhaseGuard(const MainThreadPhaseGuard&) = delete;
    MainThreadPhaseGuard& operator=(const MainThreadPhaseGuard&) = delete;

private:
    QByteArray m_ownedPhase;
    const char* m_phase;
    const char* m_previousPhase;
    qint64 m_previousStartMs;
    qint64 m_startMs;
};

/**
 * @brief Event-loop liveness monitor.
 *
 * Fires a QTimer at 500 ms intervals and logs a warning when the
 * measured delay exceeds the WarnThreshold.  Collects statistics
 * (total pings, warning count, worst delay, timestamps) and
 * exposes them via toJson().
 */
class MainLoopPing : public QObject
{
    Q_OBJECT

public:
    explicit MainLoopPing(QObject* parent = nullptr);
    ~MainLoopPing() override;

    /** Singleton-style accessor (set by the constructor). */
    static MainLoopPing *instance();

    /** Serialise current statistics into a JSON object. */
    QJsonObject toJson() const;

    /**
     * Diagnostic active main-thread phase summary
     * ("phase=<name> phaseElapsedMs=<ms>" or "phase=none").
     */
    static QString activePhaseSummary();

    /**
     * Diagnostic completed/active phase summary covering the stall window
     * [deadlineMs, wakeMs] ("phase=<name> phaseElapsedMs=<ms>
     * phaseOverlapMs=<ms>" or "phase=none"). Considers bounded main-thread
     * phase history plus any currently active phase guard.
     */
    static QString phaseWindowSummary(qint64 deadlineMs, qint64 wakeMs);

    /** Reset all counters (useful for tests). */
    void reset();

    qint64 totalPings() const;
    qint64 warningCount() const;
    qint64 worstDelayMs() const;
    qint64 lastPingTimestampMs() const;
    qint64 lastWarningTimestampMs() const;

private slots:
    void onTimeout();

private:
    QTimer m_timer;
    QElapsedTimer m_clock;
    qint64 m_expected;
    qint64 m_nextStatsLogMs = 0;

    // Statistics
    std::atomic<qint64> m_totalPings{0};
    std::atomic<qint64> m_warningCount{0};
    std::atomic<qint64> m_worstDelayMs{0};
    std::atomic<qint64> m_lastPingTimestampMs{0};
    std::atomic<qint64> m_lastWarningTimestampMs{0};

    static std::atomic<MainLoopPing *> s_instance;

    static constexpr qint64 IntervalMs = 500;
    static constexpr qint64 NoiseFloorMs = 50;
    static constexpr qint64 WarnThreshold = 500;
    static constexpr qint64 StatsLogIntervalMs = 60000;
};

#endif // MAINLOOPPING_H
