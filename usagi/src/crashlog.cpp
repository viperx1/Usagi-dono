#include "crashlog.h"
#include <QDir>
#include <QStandardPaths>
#include <QSysInfo>
#include <QScreen>
#include <QGuiApplication>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cstdint>
#include <cstdio>
#include <cerrno>

#ifdef Q_OS_WIN
#include <windows.h>
#include <dbghelp.h>
#include <io.h>
#include <fcntl.h>
#include <sys/stat.h>
#else
#include <execinfo.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#endif

static const int kMaxCrashStackFrames = 64;

// Pre-formatted system information buffer for async-signal-safe crash logging.
// Populated at startup by initSystemInfoBuffers() and used by writeSafeCrashLog().
static char g_systemInfoBuffer[4096] = {0};
static bool g_systemInfoInitialized = false;

// Crash-handler scratch storage is kept off the failing thread's stack.
// A stack overflow leaves too little stack for large local arrays, and the
// handler must still be able to write useful diagnostics. The crash handler
// is serialized by g_crashHandlerActive, so these buffers are single-use.
static void* g_stackFrames[kMaxCrashStackFrames] = {0};

#ifdef Q_OS_WIN
static volatile LONG g_crashHandlerActive = 0;
static char g_modulePath[MAX_PATH] = {0};
#else
static volatile sig_atomic_t g_crashHandlerActive = 0;
#endif

struct CrashExtraInfo {
    bool hasException;
    unsigned long exceptionCode;
    unsigned long long exceptionAddress;
    int accessKind; // 0 = read, 1 = write, 8 = execute
    unsigned long long accessAddress;
    bool hasAccessAddress;
};

static bool beginCrashLogging()
{
#ifdef Q_OS_WIN
    return InterlockedCompareExchange(&g_crashHandlerActive, 1, 0) == 0;
#else
    if (g_crashHandlerActive) {
        return false;
    }
    g_crashHandlerActive = 1;
    return true;
#endif
}

// Safe byte-write helper for signal/exception handlers. Retries short writes
// and EINTR, and never uses buffered stdio or heap memory.
static void safeWriteN(int fd, const char* str, size_t len)
{
    if (!str || len == 0) {
        return;
    }

    size_t written = 0;
#ifdef Q_OS_WIN
    while (written < len) {
        int n = _write(fd, str + written, (unsigned int)(len - written));
        if (n <= 0) {
            break;
        }
        written += (size_t)n;
    }
#else
    while (written < len) {
        ssize_t n = write(fd, str + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        written += (size_t)n;
    }
#endif
}

static void safeWrite(int fd, const char* str)
{
    if (str) {
        safeWriteN(fd, str, strlen(str));
    }
}

static void writeUnsignedDecimal(int fd, unsigned long long value)
{
    char buffer[24];
    int pos = (int)sizeof(buffer);
    do {
        buffer[--pos] = (char)('0' + (value % 10));
        value /= 10;
    } while (value != 0);
    safeWriteN(fd, buffer + pos, sizeof(buffer) - (size_t)pos);
}

static void formatHexDigits(unsigned long long value, char* buffer, size_t bufSize, int minDigits)
{
    if (!buffer || bufSize == 0) {
        return;
    }
    if (minDigits < 1) {
        minDigits = 1;
    }

    int digits = 1;
    unsigned long long remaining = value;
    while (remaining >>= 4) {
        ++digits;
    }
    if (digits < minDigits) {
        digits = minDigits;
    }
    if ((size_t)digits + 1 > bufSize) {
        digits = (int)bufSize - 1;
    }
    if (digits <= 0) {
        buffer[0] = '\0';
        return;
    }

    const char hexDigits[] = "0123456789abcdef";
    buffer[digits] = '\0';
    for (int i = digits - 1; i >= 0; --i) {
        buffer[i] = hexDigits[value & 0xF];
        value >>= 4;
    }
}

static void writeHexValue(int fd, unsigned long long value, int minDigits)
{
    char buffer[24];
    formatHexDigits(value, buffer, sizeof(buffer), minDigits);
    safeWrite(fd, buffer);
}

static void writePointerHex(int fd, const void* ptr)
{
    safeWrite(fd, "0x");
    writeHexValue(fd, (unsigned long long)(uintptr_t)ptr, 16);
}

// Format timestamp: YYYY-MM-DD HH:MM:SS using local time.
static void formatTimestamp(char* buffer, size_t bufSize)
{
    if (!buffer || bufSize < 20) {
        return;
    }

    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int minute = 0;
    int second = 0;

#ifdef Q_OS_WIN
    SYSTEMTIME now;
    GetLocalTime(&now);
    year = now.wYear;
    month = now.wMonth;
    day = now.wDay;
    hour = now.wHour;
    minute = now.wMinute;
    second = now.wSecond;
#else
    time_t now = time(NULL);
    struct tm tmStorage;
    struct tm* tmInfo = localtime_r(&now, &tmStorage);
    if (!tmInfo) {
        const char* fallback = "Unknown";
        size_t len = strlen(fallback);
        if (len >= bufSize) {
            len = bufSize - 1;
        }
        memcpy(buffer, fallback, len);
        buffer[len] = '\0';
        return;
    }
    year = 1900 + tmInfo->tm_year;
    month = tmInfo->tm_mon + 1;
    day = tmInfo->tm_mday;
    hour = tmInfo->tm_hour;
    minute = tmInfo->tm_min;
    second = tmInfo->tm_sec;
#endif

    buffer[0] = (char)('0' + (year / 1000) % 10);
    buffer[1] = (char)('0' + (year / 100) % 10);
    buffer[2] = (char)('0' + (year / 10) % 10);
    buffer[3] = (char)('0' + year % 10);
    buffer[4] = '-';
    buffer[5] = (char)('0' + (month / 10) % 10);
    buffer[6] = (char)('0' + month % 10);
    buffer[7] = '-';
    buffer[8] = (char)('0' + (day / 10) % 10);
    buffer[9] = (char)('0' + day % 10);
    buffer[10] = ' ';
    buffer[11] = (char)('0' + (hour / 10) % 10);
    buffer[12] = (char)('0' + hour % 10);
    buffer[13] = ':';
    buffer[14] = (char)('0' + (minute / 10) % 10);
    buffer[15] = (char)('0' + minute % 10);
    buffer[16] = ':';
    buffer[17] = (char)('0' + (second / 10) % 10);
    buffer[18] = (char)('0' + second % 10);
    buffer[19] = '\0';
}

// Safe stack trace writer for signal/exception handlers.
static void writeSafeStackTrace(int fd)
{
#ifdef Q_OS_WIN
    const WORD frames = CaptureStackBackTrace(0, kMaxCrashStackFrames, g_stackFrames, NULL);

    safeWrite(fd, "\nStack Trace:\n");
    if (frames == 0) {
        safeWrite(fd, "  (no frames captured)\n");
        return;
    }

    // Do not call dbghelp/SymFromAddr here. During heap corruption or stack
    // exhaustion, dbghelp allocation can fault or deadlock. Report
    // module+offset pairs instead; they are safe to print and can be resolved
    // afterward with addr2line or a debugger against the matching executable.
    for (WORD i = 0; i < frames; ++i) {
        safeWrite(fd, "  [");
        writeUnsignedDecimal(fd, i);
        safeWrite(fd, "] ");

        HMODULE module = NULL;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)g_stackFrames[i], &module) &&
            module) {
            DWORD pathLen = GetModuleFileNameA(module, g_modulePath, MAX_PATH);
            if (pathLen > 0 && pathLen < MAX_PATH) {
                const char* moduleName = g_modulePath;
                for (DWORD j = 0; j < pathLen; ++j) {
                    if (g_modulePath[j] == '\\' || g_modulePath[j] == '/') {
                        moduleName = &g_modulePath[j + 1];
                    }
                }
                if (moduleName[0] != '\0') {
                    safeWrite(fd, moduleName);
                    safeWrite(fd, " + 0x");
                    uintptr_t offset = (uintptr_t)g_stackFrames[i] - (uintptr_t)module;
                    writeHexValue(fd, (unsigned long long)offset, 1);
                    safeWrite(fd, " (");
                    writePointerHex(fd, g_stackFrames[i]);
                    safeWrite(fd, ")\n");
                    continue;
                }
            }
        }

        writePointerHex(fd, g_stackFrames[i]);
        safeWrite(fd, "\n");
    }
#else
    const int frames = backtrace(g_stackFrames, kMaxCrashStackFrames);
    safeWrite(fd, "\nStack Trace:\n");
    if (frames <= 0) {
        safeWrite(fd, "  (no frames captured)\n");
        return;
    }
    backtrace_symbols_fd(g_stackFrames, frames, fd);
#endif
}

// Safe crash log function using only async-signal-safe operations.
static void writeSafeCrashLog(const char* reason, const CrashExtraInfo* extra)
{
    if (!reason) {
        reason = "Unknown";
    }

    char timestamp[32];
    formatTimestamp(timestamp, sizeof(timestamp));

    // Write to stderr first: this is the most important path and does not
    // depend on the crash log file being creatable.
    safeWrite(2, "\n=== CRASH DETECTED ===\n");
    safeWrite(2, "Timestamp: ");
    safeWrite(2, timestamp);
    safeWrite(2, "\nReason: ");
    safeWrite(2, reason);
    safeWrite(2, "\n");
    if (extra && extra->hasException) {
        safeWrite(2, "Exception Code: 0x");
        writeHexValue(2, extra->exceptionCode, 8);
        safeWrite(2, "\nException Address: ");
        writePointerHex(2, (const void*)(uintptr_t)extra->exceptionAddress);
        safeWrite(2, "\n");
    }
    safeWrite(2, "Application: Usagi-dono\nVersion: 1.0.0\n");
    safeWrite(2, "======================\n\n");

    const char* logPath = "crash.log";
#ifdef Q_OS_WIN
    int fd = _open(logPath, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    int fd = open(logPath, O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
#endif
    if (fd < 0) {
        safeWrite(2, "Failed to open crash.log\n");
        return;
    }

    safeWrite(fd, "=== CRASH LOG ===\n\n");
    safeWrite(fd, "Crash Reason: ");
    safeWrite(fd, reason);
    safeWrite(fd, "\n");
    if (extra && extra->hasException) {
        safeWrite(fd, "Exception Code: 0x");
        writeHexValue(fd, extra->exceptionCode, 8);
        safeWrite(fd, "\nException Address: ");
        writePointerHex(fd, (const void*)(uintptr_t)extra->exceptionAddress);
        safeWrite(fd, "\n");
        if (extra->hasAccessAddress) {
            safeWrite(fd, "Faulting Access: ");
            if (extra->accessKind == 0) {
                safeWrite(fd, "read");
            } else if (extra->accessKind == 1) {
                safeWrite(fd, "write");
            } else if (extra->accessKind == 8) {
                safeWrite(fd, "execute");
            } else {
                safeWrite(fd, "unknown");
            }
            safeWrite(fd, " at ");
            writePointerHex(fd, (const void*)(uintptr_t)extra->accessAddress);
            safeWrite(fd, "\n");
        }
    }
    safeWrite(fd, "Application: Usagi-dono\nVersion: 1.0.0\nTimestamp: ");
    safeWrite(fd, timestamp);
    safeWrite(fd, "\n");
#ifdef Q_OS_WIN
    safeWrite(fd, "Process ID: ");
    writeUnsignedDecimal(fd, (unsigned long long)GetCurrentProcessId());
    safeWrite(fd, "\nThread ID: ");
    writeUnsignedDecimal(fd, (unsigned long long)GetCurrentThreadId());
    safeWrite(fd, "\n");
#else
    safeWrite(fd, "Process ID: ");
    writeUnsignedDecimal(fd, (unsigned long long)getpid());
    safeWrite(fd, "\n");
#endif
    safeWrite(fd, "\n");

    // Write pre-formatted system information.
    if (g_systemInfoInitialized && g_systemInfoBuffer[0] != '\0') {
        safeWrite(fd, g_systemInfoBuffer);
        safeWrite(fd, "\n");
    }

    writeSafeStackTrace(fd);

    safeWrite(fd, "\n=== END OF CRASH LOG ===\n");
#ifdef Q_OS_WIN
    _close(fd);
#else
    close(fd);
#endif
    safeWrite(2, "Crash log saved to: crash.log\n");
}

// Signal handler function - MUST be async-signal-safe.
static void signalHandler(int signal)
{
    if (!beginCrashLogging()) {
        safeWrite(2, "\nReentrant crash detected while writing crash log; terminating.\n");
#ifdef Q_OS_WIN
        TerminateProcess(GetCurrentProcess(), 3);
#else
        _exit(128 + signal);
#endif
        return;
    }

    const char* reason;
    switch(signal)
    {
        case SIGSEGV:
            reason = "Segmentation Fault (SIGSEGV)";
            break;
        case SIGABRT:
            reason = "Abnormal Termination (SIGABRT)";
            break;
        case SIGFPE:
            reason = "Floating Point Exception (SIGFPE)";
            break;
        case SIGILL:
            reason = "Illegal Instruction (SIGILL)";
            break;
#ifndef Q_OS_WIN
        case SIGBUS:
            reason = "Bus Error (SIGBUS)";
            break;
        case SIGTRAP:
            reason = "Trace/Breakpoint Trap (SIGTRAP)";
            break;
#endif
        default:
            reason = "Unknown Signal";
            break;
    }

    writeSafeCrashLog(reason, nullptr);

    // Restore default handler and re-raise signal.
    std::signal(signal, SIG_DFL);
    std::raise(signal);
}

#ifdef Q_OS_WIN
// Windows exception handler - keeps diagnostics minimal and safe.
static LONG WINAPI windowsExceptionHandler(EXCEPTION_POINTERS* exceptionInfo)
{
    if (!beginCrashLogging()) {
        safeWrite(2, "\nReentrant crash detected while writing crash log; terminating.\n");
        TerminateProcess(GetCurrentProcess(), 3);
        return EXCEPTION_EXECUTE_HANDLER;
    }

    const EXCEPTION_RECORD* record = exceptionInfo ? exceptionInfo->ExceptionRecord : NULL;
    const DWORD code = record ? record->ExceptionCode : 0;
    const char* reason;
    switch(code)
    {
        case EXCEPTION_ACCESS_VIOLATION:
            reason = "Access Violation";
            break;
        case 0xC0000374UL: // STATUS_HEAP_CORRUPTION
            reason = "Heap Corruption";
            break;
        case 0xC0000409UL: // STATUS_STACK_BUFFER_OVERRUN / fast fail
            reason = "Stack Buffer Overrun / Fast Fail";
            break;
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:
            reason = "Array Bounds Exceeded";
            break;
        case EXCEPTION_BREAKPOINT:
            reason = "Breakpoint";
            break;
        case EXCEPTION_DATATYPE_MISALIGNMENT:
            reason = "Datatype Misalignment";
            break;
        case EXCEPTION_FLT_DENORMAL_OPERAND:
            reason = "Float Denormal Operand";
            break;
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:
            reason = "Float Divide by Zero";
            break;
        case EXCEPTION_FLT_INEXACT_RESULT:
            reason = "Float Inexact Result";
            break;
        case EXCEPTION_FLT_INVALID_OPERATION:
            reason = "Float Invalid Operation";
            break;
        case EXCEPTION_FLT_OVERFLOW:
            reason = "Float Overflow";
            break;
        case EXCEPTION_FLT_STACK_CHECK:
            reason = "Float Stack Check";
            break;
        case EXCEPTION_FLT_UNDERFLOW:
            reason = "Float Underflow";
            break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:
            reason = "Illegal Instruction";
            break;
        case EXCEPTION_IN_PAGE_ERROR:
            reason = "In Page Error";
            break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:
            reason = "Integer Divide by Zero";
            break;
        case EXCEPTION_INT_OVERFLOW:
            reason = "Integer Overflow";
            break;
        case EXCEPTION_INVALID_DISPOSITION:
            reason = "Invalid Disposition";
            break;
        case EXCEPTION_NONCONTINUABLE_EXCEPTION:
            reason = "Noncontinuable Exception";
            break;
        case EXCEPTION_PRIV_INSTRUCTION:
            reason = "Privileged Instruction";
            break;
        case EXCEPTION_SINGLE_STEP:
            reason = "Single Step";
            break;
        case EXCEPTION_STACK_OVERFLOW:
            reason = "Stack Overflow";
            break;
        default:
            reason = "Unknown Exception";
            break;
    }

    CrashExtraInfo extra = {};
    if (record) {
        extra.hasException = true;
        extra.exceptionCode = (unsigned long)record->ExceptionCode;
        extra.exceptionAddress = (unsigned long long)(uintptr_t)record->ExceptionAddress;
        if (code == EXCEPTION_ACCESS_VIOLATION && record->NumberParameters >= 2) {
            extra.accessKind = (int)record->ExceptionInformation[0];
            extra.accessAddress = (unsigned long long)record->ExceptionInformation[1];
            extra.hasAccessAddress = true;
        }
    }

    writeSafeCrashLog(reason, &extra);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// Initialize system information buffers at startup for async-signal-safe crash logging
// This must be called before any crash can occur
static void initSystemInfoBuffers()
{
    if (g_systemInfoInitialized) {
        return; // Already initialized
    }
    
    // Get system info using Qt functions (safe to use here, at startup)
    QString info;
    
    // Software Information
    info += "Qt Version: " + QString(qVersion()) + "\n";
    
    // Operating System Information
    info += "OS: " + QSysInfo::prettyProductName() + "\n";
    info += "Kernel Type: " + QSysInfo::kernelType() + "\n";
    info += "Kernel Version: " + QSysInfo::kernelVersion() + "\n";
    info += "Product Type: " + QSysInfo::productType() + "\n";
    info += "Product Version: " + QSysInfo::productVersion() + "\n";
    
    // Hardware Information
    info += "CPU Architecture: " + QSysInfo::currentCpuArchitecture() + "\n";
    info += "Build CPU Architecture: " + QSysInfo::buildCpuArchitecture() + "\n";
    
#ifdef Q_OS_WIN
    // Windows-specific: Get CPU and memory information
    SYSTEM_INFO sysInfo;
    GetSystemInfo(&sysInfo);
    info += QString("CPU Cores: %1\n").arg(sysInfo.dwNumberOfProcessors);
    
    MEMORYSTATUSEX memInfo;
    memInfo.dwLength = sizeof(MEMORYSTATUSEX);
    if (GlobalMemoryStatusEx(&memInfo))
    {
        qint64 totalPhysMem = memInfo.ullTotalPhys / (1024 * 1024); // Convert to MB
        qint64 availPhysMem = memInfo.ullAvailPhys / (1024 * 1024);
        info += QString("Total Physical Memory: %1 MB\n").arg(totalPhysMem);
        info += QString("Available Physical Memory: %1 MB\n").arg(availPhysMem);
    }
#else
    // Unix-like: Get CPU count
    long numCores = sysconf(_SC_NPROCESSORS_ONLN);
    if (numCores > 0)
    {
        info += QString("CPU Cores: %1\n").arg(numCores);
    }
    
    // Unix-like: Get memory information (Linux-specific)
#ifdef Q_OS_LINUX
    long pages = sysconf(_SC_PHYS_PAGES);
    long pageSize = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && pageSize > 0)
    {
        qint64 totalMem = (qint64)pages * pageSize / (1024 * 1024); // Convert to MB
        info += QString("Total Physical Memory: %1 MB\n").arg(totalMem);
    }
#endif
#endif
    
    // Display Information (if available)
    QList<QScreen*> screens = QGuiApplication::screens();
    if (!screens.isEmpty())
    {
        info += QString("\nDisplay Information:\n");
        for (int i = 0; i < screens.size(); ++i)
        {
            QScreen* screen = screens[i];
            QSize size = screen->size();
            qreal dpi = screen->logicalDotsPerInch();
            info += QString("  Screen %1: %2x%3 @ %4 DPI\n")
                .arg(i + 1)
                .arg(size.width())
                .arg(size.height())
                .arg(dpi, 0, 'f', 1);
        }
    }
    
    // Convert to C string and store in static buffer
    QByteArray infoBytes = info.toUtf8();
    size_t copyLen = qMin((size_t)infoBytes.size(), sizeof(g_systemInfoBuffer) - 1);
    memcpy(g_systemInfoBuffer, infoBytes.constData(), copyLen);
    g_systemInfoBuffer[copyLen] = '\0';
    
    g_systemInfoInitialized = true;
}

void CrashLog::install()
{
#ifdef Q_OS_WIN
    // On Windows, set stderr and stdout to binary mode immediately to prevent
    // text mode conversions that could cause UTF-16LE encoding issues.
    // This must be done before any crash can occur, and before initSystemInfoBuffers()
    // which might indirectly cause output (though it currently doesn't).
    _setmode(_fileno(stderr), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);

    // Reserve stack space on the current (UI/main) thread so the unhandled
    // exception handler can still run after a stack overflow instead of
    // faulting inside the handler itself.
    ULONG stackGuarantee = 128 * 1024;
    SetThreadStackGuarantee(&stackGuarantee);
#endif

    // Initialize system info buffers for async-signal-safe crash logging
    initSystemInfoBuffers();
    
#ifdef Q_OS_WIN
    // On Windows, let memory and hardware faults reach the unhandled
    // exception filter. The CRT's SIGSEGV translation loses the exception
    // code and faulting address, whereas the filter can include them. Keep a
    // signal handler for CRT abort() only.
    std::signal(SIGABRT, signalHandler);
    SetUnhandledExceptionFilter(windowsExceptionHandler);
#else
    // Install signal handlers
    std::signal(SIGSEGV, signalHandler);
    std::signal(SIGABRT, signalHandler);
    std::signal(SIGFPE, signalHandler);
    std::signal(SIGILL, signalHandler);
    std::signal(SIGBUS, signalHandler);
    std::signal(SIGTRAP, signalHandler);
#endif

    logMessage("Crash log handler installed successfully");
    
    // Log debug information about symbol resolution setup for troubleshooting
    logSymbolResolutionInfo();
}

QString CrashLog::getLogFilePath()
{
    QString logDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (!QDir(logDir).exists())
    {
        QDir().mkpath(logDir);
    }
    
    QString timestamp = QDateTime::currentDateTime().toString("yyyy-MM-dd_HH-mm-ss");
    return logDir + "/crash_" + timestamp + ".log";
}

void CrashLog::logMessage(const QString &message)
{
    QString logDir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    if (!QDir(logDir).exists())
    {
        QDir().mkpath(logDir);
    }
    
    QString logPath = logDir + "/usagi.log";
    QFile logFile(logPath);
    if (logFile.open(QIODevice::Append))
    {
        QTextStream stream(&logFile);
        // Explicitly set UTF-8 encoding to prevent UTF-16LE on Windows
        stream.setEncoding(QStringConverter::Utf8);
        // Explicitly disable BOM to ensure clean UTF-8 output
        stream.setGenerateByteOrderMark(false);
        stream << QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss") 
               << " - " << message << "\n";
        logFile.close();
    }
}

QString CrashLog::getSystemInfo()
{
    QString info;
    
    // Application Information
    info += "Application: " + QCoreApplication::applicationName() + "\n";
    info += "Version: " + QCoreApplication::applicationVersion() + "\n";
    info += "Timestamp: " + QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss") + "\n\n";
    
    // Software Information
    info += "Qt Version: " + QString(qVersion()) + "\n";
    
    // Operating System Information
    info += "OS: " + QSysInfo::prettyProductName() + "\n";
    info += "Kernel Type: " + QSysInfo::kernelType() + "\n";
    info += "Kernel Version: " + QSysInfo::kernelVersion() + "\n";
    info += "Product Type: " + QSysInfo::productType() + "\n";
    info += "Product Version: " + QSysInfo::productVersion() + "\n";
    
    // Hardware Information
    info += "CPU Architecture: " + QSysInfo::currentCpuArchitecture() + "\n";
    info += "Build CPU Architecture: " + QSysInfo::buildCpuArchitecture() + "\n";
    
#ifdef Q_OS_WIN
    // Windows-specific: Get CPU and memory information
    SYSTEM_INFO sysInfo;
    GetSystemInfo(&sysInfo);
    info += QString("CPU Cores: %1\n").arg(sysInfo.dwNumberOfProcessors);
    
    MEMORYSTATUSEX memInfo;
    memInfo.dwLength = sizeof(MEMORYSTATUSEX);
    if (GlobalMemoryStatusEx(&memInfo))
    {
        qint64 totalPhysMem = memInfo.ullTotalPhys / (1024 * 1024); // Convert to MB
        qint64 availPhysMem = memInfo.ullAvailPhys / (1024 * 1024);
        info += QString("Total Physical Memory: %1 MB\n").arg(totalPhysMem);
        info += QString("Available Physical Memory: %1 MB\n").arg(availPhysMem);
    }
#else
    // Unix-like: Get CPU count
    long numCores = sysconf(_SC_NPROCESSORS_ONLN);
    if (numCores > 0)
    {
        info += QString("CPU Cores: %1\n").arg(numCores);
    }
    
    // Unix-like: Get memory information (Linux-specific)
#ifdef Q_OS_LINUX
    long pages = sysconf(_SC_PHYS_PAGES);
    long pageSize = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && pageSize > 0)
    {
        qint64 totalMem = (qint64)pages * pageSize / (1024 * 1024); // Convert to MB
        info += QString("Total Physical Memory: %1 MB\n").arg(totalMem);
    }
#endif
#endif
    
    // Display Information (if available)
    QList<QScreen*> screens = QGuiApplication::screens();
    if (!screens.isEmpty())
    {
        info += QString("\nDisplay Information:\n");
        for (int i = 0; i < screens.size(); ++i)
        {
            QScreen* screen = screens[i];
            QSize size = screen->size();
            qreal dpi = screen->logicalDotsPerInch();
            info += QString("  Screen %1: %2x%3 @ %4 DPI\n")
                .arg(i + 1)
                .arg(size.width())
                .arg(size.height())
                .arg(dpi, 0, 'f', 1);
        }
    }
    
    info += "\n";
    
    return info;
}

QString CrashLog::getStackTrace()
{
    QString trace;
    
#ifdef Q_OS_WIN
    // Windows stack trace using SymFromAddr
    const int maxFrames = 64;
    void* stack[maxFrames];
    HANDLE process = GetCurrentProcess();
    
    // Configure symbol options for better symbol resolution
    // SYMOPT_UNDNAME: Undecorate (demangle) symbol names
    // SYMOPT_DEFERRED_LOADS: Load symbols only when needed
    // SYMOPT_LOAD_LINES: Load line number information
    // SYMOPT_FAIL_CRITICAL_ERRORS: Don't display system error message boxes
    // SYMOPT_NO_PROMPTS: Don't prompt for symbol search paths
    // SYMOPT_INCLUDE_32BIT_MODULES: Include 32-bit modules in 64-bit process enumeration
    // SYMOPT_AUTO_PUBLICS: Automatically search public symbols if private symbols not found
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | 
                  SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                  SYMOPT_INCLUDE_32BIT_MODULES | SYMOPT_AUTO_PUBLICS);
    
    // Build comprehensive symbol search path
    // Include: executable path, executable directory, current directory
    char exePath[MAX_PATH];
    char exeDir[MAX_PATH];
    char currentDir[MAX_PATH];
    char searchPath[MAX_PATH * 4];
    searchPath[0] = '\0'; // Initialize to empty string
    
    // Get the full executable path
    DWORD pathLen = GetModuleFileNameA(NULL, exePath, MAX_PATH);
    if (pathLen > 0 && pathLen < MAX_PATH)
    {
        // Copy full executable path to searchPath (includes filename)
        size_t len = strlen(exePath);
        if (len < sizeof(searchPath) - 1)
        {
            memcpy(searchPath, exePath, len);
            searchPath[len] = '\0';
        }
        
        // Also get the directory by finding the last backslash
        char* lastSlash = NULL;
        for (DWORD i = 0; i < pathLen; i++)
        {
            if (exePath[i] == '\\' || exePath[i] == '/')
            {
                lastSlash = &exePath[i];
            }
        }
        if (lastSlash)
        {
            // Copy directory path to exeDir
            size_t dirLen = lastSlash - exePath;
            if (dirLen < MAX_PATH)
            {
                memcpy(exeDir, exePath, dirLen);
                exeDir[dirLen] = '\0';
                
                // Append directory to search path
                size_t currentLen = strlen(searchPath);
                if (currentLen > 0 && currentLen < sizeof(searchPath) - 2)
                {
                    searchPath[currentLen] = ';';
                    searchPath[currentLen + 1] = '\0';
                    currentLen++;
                }
                size_t remainingSpace = sizeof(searchPath) - currentLen - 1;
                if (dirLen < remainingSpace)
                {
                    memcpy(searchPath + currentLen, exeDir, dirLen);
                    searchPath[currentLen + dirLen] = '\0';
                }
            }
        }
    }
    
    // Add current directory to search path
    DWORD cwdLen = GetCurrentDirectoryA(MAX_PATH, currentDir);
    if (cwdLen > 0 && cwdLen < MAX_PATH)
    {
        size_t currentLen = strlen(searchPath);
        // Add semicolon separator if we already have paths
        if (currentLen > 0 && currentLen < sizeof(searchPath) - 2)
        {
            searchPath[currentLen] = ';';
            searchPath[currentLen + 1] = '\0';
            currentLen++;
        }
        // Append current directory
        size_t remainingSpace = sizeof(searchPath) - currentLen - 1;
        if (cwdLen < remainingSpace)
        {
            memcpy(searchPath + currentLen, currentDir, cwdLen);
            searchPath[currentLen + cwdLen] = '\0';
        }
    }
    
    // Initialize symbol handler with comprehensive search path
    // This ensures debug symbols are found whether in PDB files or embedded in executable
    // TRUE parameter: automatically enumerate and load symbols for all loaded modules
    // This allows resolving symbols from Qt libraries and other DLLs in the stack trace
    [[maybe_unused]] BOOL symInitResult = SymInitialize(process, searchPath[0] != '\0' ? searchPath : NULL, TRUE);
    
    WORD frames = CaptureStackBackTrace(0, maxFrames, stack, NULL);
    
    trace += "\nStack Trace:\n";
    
    // Track symbol resolution for diagnostics
    int resolvedSymbols = 0;
    
    for (WORD i = 0; i < frames; i++)
    {
        DWORD64 address = (DWORD64)(stack[i]);
        
        char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME * sizeof(TCHAR)];
        PSYMBOL_INFO symbol = (PSYMBOL_INFO)buffer;
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = MAX_SYM_NAME;
        
        DWORD64 displacement = 0;
        if (SymFromAddr(process, address, &displacement, symbol))
        {
            trace += QString("  [%1] %2 + 0x%3\n")
                .arg(i)
                .arg(QString::fromLatin1(symbol->Name))
                .arg(displacement, 0, 16);
            resolvedSymbols++;
        }
        else
        {
            trace += QString("  [%1] 0x%2\n")
                .arg(i)
                .arg(address, 0, 16);
        }
    }
    
    // Add symbol resolution diagnostics
    trace += QString("\nSymbol resolution: %1 of %2 frames resolved\n")
        .arg(resolvedSymbols).arg(frames);
    
    if (searchPath[0] != '\0')
    {
        trace += QString("Symbol search path: %1\n").arg(QString::fromLatin1(searchPath));
    }
    
    if (resolvedSymbols == 0 && frames > 0)
    {
        trace += "\nNote: No symbols resolved. This usually means:\n";
        trace += "  - Debug symbols are missing or not embedded in executable\n";
        trace += "  - Executable was built without debug information\n";
    }
    else if (resolvedSymbols > 0 && resolvedSymbols < frames / 2)
    {
        trace += "\nNote: Few symbols resolved. Check if debug symbols exist alongside executable.\n";
    }
    
    SymCleanup(process);
#else
    // Unix-like stack trace using backtrace
    const int maxFrames = 64;
    void* buffer[maxFrames];
    int frames = backtrace(buffer, maxFrames);
    char** symbols = backtrace_symbols(buffer, frames);
    
    trace += "\nStack Trace:\n";
    for (int i = 0; i < frames; i++)
    {
        trace += QString("  [%1] %2\n").arg(i).arg(QString::fromLatin1(symbols[i]));
    }
    
    free(symbols);
#endif
    
    return trace;
}

void CrashLog::generateCrashLog(const QString &reason)
{
    QString logPath = getLogFilePath();
    QFile logFile(logPath);
    
    if (logFile.open(QIODevice::WriteOnly))
    {
        QTextStream stream(&logFile);
        // Explicitly set UTF-8 encoding to prevent UTF-16LE on Windows
        stream.setEncoding(QStringConverter::Utf8);
        // Explicitly disable BOM to ensure clean UTF-8 output
        stream.setGenerateByteOrderMark(false);
        
        stream << "=== CRASH LOG ===\n\n";
        stream << "Crash Reason: " << reason << "\n\n";
        stream << getSystemInfo();
        stream << getStackTrace();
        stream << "\n=== END OF CRASH LOG ===\n";
        
        logFile.close();
        
        // Also log to stderr
        fprintf(stderr, "\n=== CRASH DETECTED ===\n");
        fprintf(stderr, "Crash log saved to: %s\n", logPath.toUtf8().constData());
        fprintf(stderr, "Reason: %s\n", reason.toUtf8().constData());
        fprintf(stderr, "======================\n\n");
    }
}

void CrashLog::logSymbolResolutionInfo()
{
    QString info;
    info += "=== Symbol Resolution Debug Information ===\n";
    
#ifdef Q_OS_WIN
    // Get executable path and directory
    char exePath[MAX_PATH];
    char exeDir[MAX_PATH];
    char currentDir[MAX_PATH];
    
    DWORD pathLen = GetModuleFileNameA(NULL, exePath, MAX_PATH);
    if (pathLen > 0 && pathLen < MAX_PATH)
    {
        info += QString("Executable path: %1\n").arg(QString::fromLatin1(exePath));
        
        // Extract directory path
        char* lastSlash = NULL;
        for (DWORD i = 0; i < pathLen; i++)
        {
            if (exePath[i] == '\\' || exePath[i] == '/')
            {
                lastSlash = &exePath[i];
            }
        }
        if (lastSlash)
        {
            size_t dirLen = lastSlash - exePath;
            if (dirLen < MAX_PATH)
            {
                memcpy(exeDir, exePath, dirLen);
                exeDir[dirLen] = '\0';
                info += QString("Executable directory: %1\n").arg(QString::fromLatin1(exeDir));
            }
        }
    }
    else
    {
        info += "Warning: Could not get executable path\n";
    }
    
    // Get current working directory
    DWORD cwdLen = GetCurrentDirectoryA(MAX_PATH, currentDir);
    if (cwdLen > 0 && cwdLen < MAX_PATH)
    {
        info += QString("Current working directory: %1\n").arg(QString::fromLatin1(currentDir));
    }
    else
    {
        info += "Warning: Could not get current working directory\n";
    }
    
    // Test symbol handler initialization
    HANDLE process = GetCurrentProcess();
    
    // Build the same search path that will be used during crash
    char searchPath[MAX_PATH * 4];
    searchPath[0] = '\0';
    
    if (pathLen > 0 && pathLen < MAX_PATH)
    {
        size_t len = strlen(exePath);
        if (len < sizeof(searchPath) - 1)
        {
            memcpy(searchPath, exePath, len);
            searchPath[len] = '\0';
        }
        
        // Also add directory
        char* lastSlash = NULL;
        for (DWORD i = 0; i < pathLen; i++)
        {
            if (exePath[i] == '\\' || exePath[i] == '/')
            {
                lastSlash = &exePath[i];
            }
        }
        if (lastSlash)
        {
            size_t dirLen = lastSlash - exePath;
            if (dirLen < MAX_PATH)
            {
                size_t currentLen = strlen(searchPath);
                if (currentLen > 0 && currentLen < sizeof(searchPath) - 2)
                {
                    searchPath[currentLen] = ';';
                    searchPath[currentLen + 1] = '\0';
                    currentLen++;
                }
                size_t remainingSpace = sizeof(searchPath) - currentLen - 1;
                if (dirLen < remainingSpace)
                {
                    memcpy(searchPath + currentLen, exeDir, dirLen);
                    searchPath[currentLen + dirLen] = '\0';
                }
            }
        }
    }
    
    // Add current directory
    if (cwdLen > 0 && cwdLen < MAX_PATH)
    {
        size_t currentLen = strlen(searchPath);
        if (currentLen > 0 && currentLen < sizeof(searchPath) - 2)
        {
            searchPath[currentLen] = ';';
            searchPath[currentLen + 1] = '\0';
            currentLen++;
        }
        size_t remainingSpace = sizeof(searchPath) - currentLen - 1;
        if (cwdLen < remainingSpace)
        {
            memcpy(searchPath + currentLen, currentDir, cwdLen);
            searchPath[currentLen + cwdLen] = '\0';
        }
    }
    
    info += QString("Symbol search path: %1\n").arg(QString::fromLatin1(searchPath));
    
    // Configure symbol options
    DWORD symOptions = SymGetOptions();
    info += QString("Default symbol options: 0x%1\n").arg(symOptions, 0, 16);
    
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | 
                  SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS |
                  SYMOPT_INCLUDE_32BIT_MODULES | SYMOPT_AUTO_PUBLICS);
    
    DWORD newSymOptions = SymGetOptions();
    info += QString("Configured symbol options: 0x%1\n").arg(newSymOptions, 0, 16);
    info += "Symbol option flags:\n";
    info += QString("  SYMOPT_UNDNAME (demangle): %1\n").arg((newSymOptions & SYMOPT_UNDNAME) ? "enabled" : "disabled");
    info += QString("  SYMOPT_DEFERRED_LOADS: %1\n").arg((newSymOptions & SYMOPT_DEFERRED_LOADS) ? "enabled" : "disabled");
    info += QString("  SYMOPT_LOAD_LINES: %1\n").arg((newSymOptions & SYMOPT_LOAD_LINES) ? "enabled" : "disabled");
    info += QString("  SYMOPT_FAIL_CRITICAL_ERRORS: %1\n").arg((newSymOptions & SYMOPT_FAIL_CRITICAL_ERRORS) ? "enabled" : "disabled");
    info += QString("  SYMOPT_NO_PROMPTS: %1\n").arg((newSymOptions & SYMOPT_NO_PROMPTS) ? "enabled" : "disabled");
    info += QString("  SYMOPT_INCLUDE_32BIT_MODULES: %1\n").arg((newSymOptions & SYMOPT_INCLUDE_32BIT_MODULES) ? "enabled" : "disabled");
    info += QString("  SYMOPT_AUTO_PUBLICS: %1\n").arg((newSymOptions & SYMOPT_AUTO_PUBLICS) ? "enabled" : "disabled");
    
    // Try to initialize symbol handler
    BOOL symInitResult = SymInitialize(process, searchPath[0] != '\0' ? searchPath : NULL, TRUE);
    
    if (symInitResult)
    {
        info += "Symbol handler initialization: SUCCESS\n";
        
        // Get information about loaded modules
        info += "Loaded modules with symbols:\n";
        
        // Enumerate loaded modules - we'll use a simple approach to log the main executable
        DWORD64 baseAddress = SymGetModuleBase64(process, (DWORD64)&CrashLog::install);
        if (baseAddress != 0)
        {
            IMAGEHLP_MODULE64 moduleInfo;
            memset(&moduleInfo, 0, sizeof(moduleInfo));
            moduleInfo.SizeOfStruct = sizeof(IMAGEHLP_MODULE64);
            
            if (SymGetModuleInfo64(process, baseAddress, &moduleInfo))
            {
                info += QString("  Main executable: %1\n").arg(QString::fromLatin1(moduleInfo.ImageName));
                info += QString("    Base address: 0x%1\n").arg(baseAddress, 0, 16);
                info += QString("    Symbol type: %1\n").arg(moduleInfo.SymType);
                info += QString("    Symbol type name: ");
                
                switch(moduleInfo.SymType)
                {
                    case SymNone:
                        info += "SymNone (No symbols available)\n";
                        break;
                    case SymCoff:
                        info += "SymCoff (COFF symbols)\n";
                        break;
                    case SymCv:
                        info += "SymCv (CodeView symbols)\n";
                        break;
                    case SymPdb:
                        info += "SymPdb (PDB symbols)\n";
                        break;
                    case SymExport:
                        info += "SymExport (Export table only)\n";
                        break;
                    case SymDeferred:
                        info += "SymDeferred (Symbols not loaded yet)\n";
                        break;
                    case SymSym:
                        info += "SymSym (SYM file)\n";
                        break;
                    case SymDia:
                        info += "SymDia (DIA symbols)\n";
                        break;
                    case SymVirtual:
                        info += "SymVirtual (Virtual module)\n";
                        break;
                    default:
                        info += QString("Unknown (%1)\n").arg(moduleInfo.SymType);
                        break;
                }
                
                info += QString("    Loaded image name: %1\n").arg(QString::fromLatin1(moduleInfo.LoadedImageName));
                info += QString("    Loaded PDB name: %1\n").arg(QString::fromLatin1(moduleInfo.LoadedPdbName));
                
                if (moduleInfo.SymType == SymNone || moduleInfo.SymType == SymExport)
                {
                    info += "    WARNING: No debug symbols loaded for main executable!\n";
                    info += "    This means crash logs will only show memory addresses, not function names.\n";
                    info += "    For MSVC builds: Ensure the PDB file exists alongside the executable.\n";
                    info += "    For GCC/Clang/LLVM builds: Ensure the executable was built with -g flag.\n";
                }
                else if (moduleInfo.SymType == SymDeferred)
                {
                    info += "    Note: Symbols are marked as deferred. They will be loaded on first use.\n";
                }
                else
                {
                    info += "    Symbols appear to be loaded successfully.\n";
                }
                
                // Try to resolve a symbol from our own code
                DWORD64 testAddress = (DWORD64)&CrashLog::install;
                char buffer[sizeof(SYMBOL_INFO) + MAX_SYM_NAME * sizeof(TCHAR)];
                PSYMBOL_INFO symbol = (PSYMBOL_INFO)buffer;
                symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
                symbol->MaxNameLen = MAX_SYM_NAME;
                
                DWORD64 displacement = 0;
                if (SymFromAddr(process, testAddress, &displacement, symbol))
                {
                    info += QString("  Test symbol resolution for CrashLog::install: SUCCESS\n");
                    info += QString("    Resolved name: %1\n").arg(QString::fromLatin1(symbol->Name));
                    info += QString("    Address: 0x%1\n").arg(testAddress, 0, 16);
                    info += QString("    Displacement: +0x%1\n").arg(displacement, 0, 16);
                }
                else
                {
                    DWORD error = GetLastError();
                    info += QString("  Test symbol resolution for CrashLog::install: FAILED\n");
                    info += QString("    Error code: %1\n").arg(error);
                    info += "    This indicates debug symbols are not accessible.\n";
                }
            }
            else
            {
                info += "  Could not get module info for main executable\n";
            }
        }
        else
        {
            info += "  Could not get base address for main executable\n";
        }
        
        SymCleanup(process);
    }
    else
    {
        DWORD error = GetLastError();
        info += QString("Symbol handler initialization: FAILED (error code: %1)\n").arg(error);
        info += "This may prevent crash logs from showing function names.\n";
    }
    
#else
    // Unix-like systems
    info += "Platform: Unix/Linux (using backtrace)\n";
    info += "Symbol resolution on Unix-like systems uses backtrace_symbols().\n";
    info += "Function names depend on:\n";
    info += "  - Debug symbols embedded in executable (compile with -g)\n";
    info += "  - Dynamic symbol table (not stripped)\n";
    info += "  - External tools like addr2line for detailed resolution\n";
    
    // Get executable path
    char exePath[1024];
    ssize_t len = readlink("/proc/self/exe", exePath, sizeof(exePath) - 1);
    if (len != -1)
    {
        exePath[len] = '\0';
        info += QString("Executable path: %1\n").arg(QString::fromLatin1(exePath));
    }
    else
    {
        info += "Warning: Could not get executable path\n";
    }
    
    // Get current working directory
    char cwd[1024];
    if (getcwd(cwd, sizeof(cwd)) != NULL)
    {
        info += QString("Current working directory: %1\n").arg(QString::fromLatin1(cwd));
    }
    else
    {
        info += "Warning: Could not get current working directory\n";
    }
#endif
    
    info += "=== End of Symbol Resolution Debug Information ===\n";
    
    logMessage(info);
}

