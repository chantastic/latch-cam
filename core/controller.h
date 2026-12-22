#pragma once
// Runs takes: opens a project's sources, starts and stops the recorder, and keeps take.json and the library in step.
// The app, the `latch` command and the MCP server all record through this.
#include "library.h"
#include "portal.h"
#include "recorder.h"
#include "sources.h"

#include <QJsonObject>
#include <QObject>
#include <memory>

class Controller : public QObject {
    Q_OBJECT
public:
    explicit Controller(Library *library, QObject *parent = nullptr);
    ~Controller() override;

    // Opens every source of the project's scene. Screens may bring up the desktop's screen-sharing window the first
    // time. With `strict`, a source that can't be opened fails the call; without, it is left out and listed in
    // warnings().
    bool open(const Project &project, bool strict, QString *error);
    void close();
    bool isOpen() const { return m_recorder.isOpen(); }
    Project project() const { return m_project; }
    QStringList warnings() const { return m_warnings; }
    Recorder *recorder() { return &m_recorder; }
    const Recorder *recorder() const { return &m_recorder; }
    // The scene as opened: screens have their tokens, and the outputs that could not be opened are gone.
    Scene openedScene() const { return m_opened; }

    bool startTake(QString *error);
    // Finishes the files and returns the take's report. `bad` rates it bad straight away.
    QJsonObject stopTake(bool bad = false);
    bool isRecording() const { return m_recorder.isRecording(); }
    Take currentTake() const { return m_take; }
    bool addMarker(const QString &label, double *seconds = nullptr);
    QJsonObject status();

    // Finishes takes that a crash or a power cut left as "recording". Returns what was done to each.
    static QJsonArray recover(Library *library, qint64 projectId = 0);
    // Hours of recording left on the disk that holds `folder`, at `bytesPerSecond`.
    static double hoursLeft(const QString &folder, double bytesPerSecond);

signals:
    void sourceFailed(const QString &name, const QString &message);

private:
    Library *m_library;
    Recorder m_recorder;
    Project m_project;
    Scene m_opened;
    QStringList m_warnings;
    QList<ScreenShare *> m_shares;
    QMap<QString, CameraMode> m_cameraModes; // by output key
    Take m_take;
    QJsonObject m_manifest;
    TakeStart m_start;
};
