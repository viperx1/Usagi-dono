#include <QTest>
#include <QJsonObject>
#include <QThread>
#include <QDateTime>
#include "../usagi/src/mainlooppping.h"

/**
 * Tests for the ported TradingBot MainLoopPing event-loop liveness monitor
 * and its MainThreadPhaseGuard phase-attribution diagnostics.
 */
class TestMainLoopPing : public QObject
{
    Q_OBJECT

private slots:
    void testInstanceIsSetAndCleared();
    void testCountsAfterTicks();
    void testReset();
    void testActivePhaseAttribution();
    void testPhaseWindowAttributionAfterGuardExit();
    void testPhaseWindowIgnoresTinyOverlap();
};

void TestMainLoopPing::testInstanceIsSetAndCleared()
{
    MainLoopPing *prev = MainLoopPing::instance();
    Q_UNUSED(prev);
    {
        MainLoopPing ping;
        QVERIFY(MainLoopPing::instance() == &ping);
    }
    // After destruction the singleton is cleared (assuming no other instance).
    QVERIFY(MainLoopPing::instance() == nullptr);
}

void TestMainLoopPing::testCountsAfterTicks()
{
    MainLoopPing ping;
    QCOMPARE(ping.totalPings(), static_cast<qint64>(0));
    QCOMPARE(ping.warningCount(), static_cast<qint64>(0));

    // Let the 500 ms timer fire a few times.
    QTest::qWait(1200);

    QVERIFY(ping.totalPings() >= 1);
    QCOMPARE(ping.warningCount(), static_cast<qint64>(0)); // no blocking in test
    QVERIFY(ping.lastPingTimestampMs() > 0);

    QJsonObject json = ping.toJson();
    QVERIFY(json.contains("totalPings"));
    QVERIFY(json.contains("warningCount"));
    QVERIFY(json.contains("worstDelayMs"));
    QVERIFY(json.contains("lastPingTimestamp"));
    QVERIFY(json.contains("lastWarningTimestamp"));
    QCOMPARE(json.value("totalPings").toInteger(), ping.totalPings());
}

void TestMainLoopPing::testReset()
{
    MainLoopPing ping;
    QTest::qWait(700);
    QVERIFY(ping.totalPings() >= 1);

    ping.reset();
    QCOMPARE(ping.totalPings(), static_cast<qint64>(0));
    QCOMPARE(ping.warningCount(), static_cast<qint64>(0));
    QCOMPARE(ping.worstDelayMs(), static_cast<qint64>(0));
    QCOMPARE(ping.lastPingTimestampMs(), static_cast<qint64>(0));
    QCOMPARE(ping.lastWarningTimestampMs(), static_cast<qint64>(0));
}

void TestMainLoopPing::testActivePhaseAttribution()
{
    QCOMPARE(MainLoopPing::activePhaseSummary(), QStringLiteral("phase=none"));
    {
        const MainThreadPhaseGuard outer(QStringLiteral("unit_outer_phase"));
        const QString outerSummary = MainLoopPing::activePhaseSummary();
        QVERIFY2(outerSummary.startsWith(QStringLiteral("phase=unit_outer_phase phaseElapsedMs=")),
                 qPrintable(outerSummary));
        {
            const MainThreadPhaseGuard inner(QStringLiteral("unit_inner_phase"));
            const QString innerSummary = MainLoopPing::activePhaseSummary();
            QVERIFY2(innerSummary.startsWith(QStringLiteral("phase=unit_inner_phase phaseElapsedMs=")),
                     qPrintable(innerSummary));
        }
        const QString restoredSummary = MainLoopPing::activePhaseSummary();
        QVERIFY2(restoredSummary.startsWith(QStringLiteral("phase=unit_outer_phase phaseElapsedMs=")),
                 qPrintable(restoredSummary));
    }
    QCOMPARE(MainLoopPing::activePhaseSummary(), QStringLiteral("phase=none"));
}

void TestMainLoopPing::testPhaseWindowAttributionAfterGuardExit()
{
    qint64 innerDeadlineMs = 0;
    {
        const MainThreadPhaseGuard outer(QStringLiteral("unit_window_outer"));
        QThread::msleep(10);
        {
            const MainThreadPhaseGuard inner(QStringLiteral("unit_window_inner"));
            innerDeadlineMs = QDateTime::currentMSecsSinceEpoch();
            QThread::msleep(15);
        }
        QThread::msleep(5);
    }

    // Both guards have exited; the retained interval history must still
    // attribute the completed inner phase covering the stall window.
    const QString afterExit = MainLoopPing::phaseWindowSummary(innerDeadlineMs,
                                                               innerDeadlineMs + 1);
    QVERIFY2(afterExit.startsWith(QStringLiteral("phase=unit_window_inner ")),
             qPrintable(afterExit));
    QVERIFY2(afterExit.contains(QStringLiteral("phaseElapsedMs=")), qPrintable(afterExit));
    QVERIFY2(afterExit.contains(QStringLiteral("phaseOverlapMs=")), qPrintable(afterExit));

    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    QCOMPARE(MainLoopPing::phaseWindowSummary(nowMs - 200000, nowMs - 199999),
             QStringLiteral("phase=none"));
}

void TestMainLoopPing::testPhaseWindowIgnoresTinyOverlap()
{
    const qint64 deadlineMs = QDateTime::currentMSecsSinceEpoch();
    // Start the guarded interval after the deadline so it overlaps the stall
    // window without covering the deadline (the misattribution shape).
    QThread::msleep(10);
    {
        const MainThreadPhaseGuard tiny(QStringLiteral("unit_tiny_overlap"));
        QThread::msleep(2);
    }
    const qint64 wakeMs = deadlineMs + 4000;
    QCOMPARE(MainLoopPing::phaseWindowSummary(deadlineMs, wakeMs),
             QStringLiteral("phase=none"));

    qint64 coverDeadlineMs = 0;
    {
        const MainThreadPhaseGuard covering(QStringLiteral("unit_covering_phase"));
        QThread::msleep(5);
        coverDeadlineMs = QDateTime::currentMSecsSinceEpoch();
        QThread::msleep(15);
    }
    const QString coveringSummary =
        MainLoopPing::phaseWindowSummary(coverDeadlineMs, coverDeadlineMs + 200);
    QVERIFY2(coveringSummary.startsWith(QStringLiteral("phase=unit_covering_phase ")),
             qPrintable(coveringSummary));
}

QTEST_MAIN(TestMainLoopPing)
#include "test_mainloop_ping.moc"
