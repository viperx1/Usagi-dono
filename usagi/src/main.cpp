#include <QtWidgets/QApplication>
#include <QJsonDocument>
#include "window.h"
#include "crashlog.h"
#include "logger.h"
#include "mainlooppping.h"
//#include "main.h"

//myAniDBApi *adbapi;
Window *window;

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    
    // Set application metadata for crash logs
    app.setApplicationName("Usagi-dono");
    app.setApplicationVersion("1.0.0");
    
    // Install crash log handler
    CrashLog::install();
    
    // Monitor the Qt event loop for main-thread stalls.
    MainLoopPing mainLoopPing(&app);
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&mainLoopPing]() {
        LOG(QString("MainLoopPing summary: %1")
            .arg(QString::fromUtf8(QJsonDocument(mainLoopPing.toJson())
                                       .toJson(QJsonDocument::Compact))));
    });
    
    app.addLibraryPath(".\\plugins");
    window = new Window;
    window->show();
    return app.exec();
}
