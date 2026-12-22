// Latch Cam: record every screen, camera and mic at once, each to its own file, all in sync.

#include <QGuiApplication>
#include <QIcon>
#include <QKeySequence>
#include <QLocalServer>
#include <QLocalSocket>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QTimer>
#include <QUrl>
#include <cstdio>
#include <unistd.h>

#include "backend.h"
#include "previewitem.h"
#include "theme.h"

// One Latch Cam at a time: two can't share a camera. A second launch hands its request to the first and leaves,
// which is also how a desktop key binding starts and stops a take: `latch-cam --toggle`.
static QString socketName() { return QStringLiteral("latch-cam-%1").arg(getuid()); }

static bool sendToRunning(const QString &command)
{
    QLocalSocket socket;
    socket.connectToServer(socketName());
    if (!socket.waitForConnected(300))
        return false;
    socket.write(command.toUtf8() + '\n');
    socket.waitForBytesWritten(500);
    socket.disconnectFromServer();
    return true;
}

int main(int argc, char *argv[])
{
    QString command = QStringLiteral("raise");
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QLatin1String("--toggle") || arg == QLatin1String("--bad") || arg == QLatin1String("--marker"))
            command = arg.mid(2);
        else if (arg == QLatin1String("--help") || arg == QLatin1String("-h")) {
            puts("latch-cam            open Latch Cam\n"
                 "latch-cam --toggle   start or stop a take in the open Latch Cam (bind this to a key)\n"
                 "latch-cam --bad      stop the take and mark it bad\n"
                 "latch-cam --marker   add a marker to the take\n"
                 "For the command line and agents, see: latch --help");
            return 0;
        }
    }
    const bool look = qEnvironmentVariableIsSet("OMARCHY_LOOK_SCREENSHOT");
    if (!look && sendToRunning(command))
        return 0;
    if (command != QLatin1String("raise")) {
        fputs("latch-cam: Latch Cam is not open\n", stderr);
        return 1;
    }

    QGuiApplication app(argc, argv);
    app.setApplicationName("latch-cam");
    app.setApplicationVersion(LATCH_VERSION);
    // Matches the window to latch-cam.desktop, so the compositor and the launcher pick up the installed icon.
    app.setDesktopFileName("latch-cam");
    app.setWindowIcon(QIcon::fromTheme("latch-cam", QIcon(":/latch-cam.svg")));
    QQuickStyle::setStyle("Material");

    Library library;
    QString why;
    if (!library.open(&why)) {
        fprintf(stderr, "latch-cam: %s\n", qPrintable(why));
        return 1;
    }
    Theme theme;
    Backend backend(&library);
    qmlRegisterType<PreviewItem>("LatchCam", 1, 0, "PreviewItem");

    QQmlApplicationEngine engine;
    engine.rootContext()->setContextProperty("theme", &theme);
    engine.rootContext()->setContextProperty("backend", &backend);
    engine.load(QUrl("qrc:/Main.qml"));
    if (engine.rootObjects().isEmpty())
        return 1;
    auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().constFirst());

    QLocalServer server;
    if (!look) {
        QLocalServer::removeServer(socketName()); // a socket left by a crash
        server.listen(socketName());
        QObject::connect(&server, &QLocalServer::newConnection, &app, [&] {
            QLocalSocket *client = server.nextPendingConnection();
            QObject::connect(client, &QLocalSocket::readyRead, client, [client, &backend, window] {
                const QByteArray request = client->readLine().trimmed();
                if (request == "toggle")
                    backend.toggleRecording();
                else if (request == "bad")
                    backend.stopAsBad();
                else if (request == "marker")
                    backend.addMarker();
                else if (window) {
                    window->show();
                    window->requestActivate();
                }
            });
            QObject::connect(client, &QLocalSocket::disconnected, client, &QObject::deleteLater);
        });
        // The devices open once the window is on screen, so it appears at once.
        QTimer::singleShot(0, &backend, &Backend::start);
    }

    // `omarchy agent look app` runs the app offscreen with these set, to see the window without a display. Devices
    // are not opened then: LATCH_HOME decides which library it shows.
    if (const QString shot = qEnvironmentVariable("OMARCHY_LOOK_SCREENSHOT"); !shot.isEmpty()) {
        if (qEnvironmentVariableIsSet("LATCH_LOOK_DEVICES"))
            QTimer::singleShot(0, &backend, &Backend::start);
        else
            backend.refreshDevices();
        const QStringList size = qEnvironmentVariable("OMARCHY_LOOK_SIZE").split('x');
        if (window && size.size() == 2)
            window->resize(size[0].toInt(), size[1].toInt());
        const QStringList keys = qEnvironmentVariable("OMARCHY_LOOK_KEYS").split(' ', Qt::SkipEmptyParts);
        for (int i = 0; i < keys.size(); ++i) {
            QTimer::singleShot(800 + i * 300, &app, [&engine, key = QKeySequence(keys[i])] {
                for (QObject *shortcut : engine.rootObjects().constFirst()->findChildren<QObject *>()) {
                    if (qstrcmp(shortcut->metaObject()->className(), "QQuickShortcut") == 0 && shortcut->property("enabled").toBool()
                        && QKeySequence(shortcut->property("sequence").toString()) == key) {
                        QMetaObject::invokeMethod(shortcut, "activated");
                        break;
                    }
                }
            });
        }
        const int delay = qEnvironmentVariableIsSet("OMARCHY_LOOK_DELAY_MS") ? qEnvironmentVariableIntValue("OMARCHY_LOOK_DELAY_MS") : 1500;
        QTimer::singleShot(800 + keys.size() * 300 + delay, &app, [window, shot] {
            if (window)
                window->grabWindow().save(shot);
            QCoreApplication::quit();
        });
    }
    return app.exec();
}
