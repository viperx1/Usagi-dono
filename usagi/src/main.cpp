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
    
    app.addLibraryPath(".\\plugins");
    window = new Window;
    window->show();

    // Monitor the Qt event loop for main-thread stalls. Create it after the
    // window constructor/show so startup construction time is not reported as
    // an event-loop stall before app.exec() has even started.
    MainLoopPing mainLoopPing(&app);
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [&mainLoopPing]() {
        LOG(QString("MainLoopPing summary: %1")
            .arg(QString::fromUtf8(QJsonDocument(mainLoopPing.toJson())
                                       .toJson(QJsonDocument::Compact))));
    });
    return app.exec();
}
