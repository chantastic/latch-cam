#pragma once
// What this computer can record right now: cameras, microphones, the sound it plays, and (through the desktop's
// screen-sharing portal) its screens and windows.
#include <QJsonArray>
#include <QList>
#include <QSize>
#include <QString>
#include <QStringList>

struct CameraMode {
    int width = 0, height = 0;
    int fpsN = 30, fpsD = 1;
    bool mjpeg = false;
    double fps() const { return fpsD ? double(fpsN) / fpsD : 0; }
};

struct SourceEntry {
    QString kind;   // camera, microphone, systemAudio, display, window
    QString id;     // camera: /dev/videoN; audio: the PipeWire source's name
    QString name;
    QString detail; // "1920×1080 at 60 fps", "2 channels"
    int channels = 2;
    CameraMode mode; // cameras: the mode they are recorded in
    QJsonObject toJson() const;
};

class SourceCatalog {
public:
    static QList<SourceEntry> cameras();
    static QList<SourceEntry> microphones();
    static SourceEntry systemAudio();
    // Screens and windows, for showing only: on Wayland the desktop decides what an app may record, through its
    // screen-sharing window, so these can't be chosen by name. Filled on Hyprland; empty elsewhere.
    static QList<SourceEntry> displays();
    static QList<SourceEntry> windows();
    static QList<SourceEntry> all();

    // The one entry a name picks: exact first, then a unique part of the name. Sets `error` when none or several match.
    static bool match(const QList<SourceEntry> &entries, const QString &name, SourceEntry *found, QString *error);
    // A camera's mode again, when it is plugged into another port or its name was saved without one.
    static bool resolveCamera(const QString &id, const QString &name, SourceEntry *found);
    static bool resolveMicrophone(const QString &id, const QString &name, SourceEntry *found);
};
