#include "logger.h"
#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QMutexLocker>
#include <QStandardPaths>
#include <QStringConverter>
#include <QTextStream>

// Static instance pointer and mutex for thread safety
// Note: The instance is intentionally never deleted as it should live for the
// application's lifetime. This is standard practice for application-level singletons.
static Logger* s_instance = nullptr;
// Using Q_GLOBAL_STATIC ensures proper construction and destruction order
Q_GLOBAL_STATIC(QMutex, s_instanceMutex)
Q_GLOBAL_STATIC(QMutex, s_logFileMutex)

Logger::Logger() : QObject(nullptr)
{
}

QString Logger::getLogFilePath()
{
    const QString logDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (logDir.isEmpty()) {
        return QString();
    }
    return logDir + "/usagi.log";
}

static void appendRuntimeLogLine(const QString &fullMessage)
{
    const QString logPath = Logger::getLogFilePath();
    if (logPath.isEmpty()) {
        return;
    }
    const QString logDir = QFileInfo(logPath).absolutePath();
    QMutexLocker locker(s_logFileMutex());
    if (!QDir(logDir).exists()) {
        QDir().mkpath(logDir);
    }
    QFile logFile(logPath);
    if (!logFile.open(QIODevice::Append)) {
        return;
    }
    QTextStream stream(&logFile);
    stream.setEncoding(QStringConverter::Utf8);
    stream.setGenerateByteOrderMark(false);
    stream << QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss.zzz")
           << " - " << fullMessage << "\n";
    logFile.close();
}

Logger* Logger::instance()
{
    // Double-checked locking pattern for thread-safe singleton
    // QMutex provides proper memory barriers ensuring correct memory ordering
    // across threads (see Qt documentation for QMutex memory ordering guarantees)
    if (!s_instance)
    {
        QMutexLocker locker(s_instanceMutex());
        if (!s_instance)
        {
            s_instance = new Logger();
        }
    }
    return s_instance;
}

void Logger::log(const QString &msg, const QString &file, int line)
{
    // MANDATORY: file and line parameters MUST be valid.
    // These assertions enforce correct usage of Logger::log.
    // If these assertions are hit at runtime, it means Logger::log is being called
    // INCORRECTLY and needs to be fixed. Use the LOG(msg) macro instead, which
    // automatically provides __FILE__ and __LINE__.
    assert(!file.isEmpty() && "Logger::log: file parameter is MANDATORY - use LOG(msg) macro instead");
    assert(line > 0 && "Logger::log: line parameter is MANDATORY - use LOG(msg) macro instead");
    // Build the full message
    QString fullMessage;

    //timestamp
    QString timestamp = QDateTime::currentDateTime().toString("HH:mm:ss.zzz");

    // If file and line are provided, include them in the message
    // Extract just the filename from the full path
    QString filename = file;
    int lastSlash = filename.lastIndexOf('/');
    if (lastSlash == -1)
    {
        lastSlash = filename.lastIndexOf('\\');
    }
    if (lastSlash >= 0)
    {
        filename = filename.mid(lastSlash + 1);
    }
    QString safeMsg = msg.contains("AUTH", Qt::CaseInsensitive)
                          ? "[REDACTED AUTH MESSAGE]"
                          : msg;

    fullMessage = QString("[%1] [%2:%3] %4")
                      .arg(timestamp, filename, QString::number(line), safeMsg);
    
    // 1. Output to console (for development and debugging)
    qDebug().noquote() << fullMessage;

    // 2. Persist to the pre-existing runtime/crash log file on disk
    appendRuntimeLogLine(fullMessage);

    // 3. Emit signal for UI log tab
    emit instance()->logMessage(fullMessage);
}
