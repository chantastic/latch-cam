#pragma once
// The window's state and actions. QML shows what this holds and calls what this offers; nothing is decided in QML.
#include "controller.h"
#include "library.h"

#include <QDate>
#include <QHash>
#include <functional>
#include <QImage>
#include <QObject>
#include <QTimer>
#include <QVariantList>
#include <QVariantMap>

class Backend : public QObject {
    Q_OBJECT
    Q_PROPERTY(QString projectName READ projectName NOTIFY projectChanged)
    Q_PROPERTY(QStringList projectNames READ projectNames NOTIFY projectChanged)
    Q_PROPERTY(QVariantList screens READ screens NOTIFY sourcesChanged)
    Q_PROPERTY(QVariantList cameras READ cameras NOTIFY sourcesChanged)
    Q_PROPERTY(QVariantList mics READ mics NOTIFY sourcesChanged)
    Q_PROPERTY(bool systemAudio READ systemAudio NOTIFY sourcesChanged)
    Q_PROPERTY(QVariantList previews READ previews NOTIFY sourcesChanged)
    Q_PROPERTY(QVariantMap levels READ levels NOTIFY levelsChanged)
    Q_PROPERTY(bool recording READ recording NOTIFY recordingChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool canRecord READ canRecord NOTIFY sourcesChanged)
    Q_PROPERTY(QString elapsedText READ elapsedText NOTIFY ticked)
    Q_PROPERTY(QString footerText READ footerText NOTIFY ticked)
    Q_PROPERTY(QString message READ message NOTIFY messageChanged)
    Q_PROPERTY(bool messageIsError READ messageIsError NOTIFY messageChanged)
    Q_PROPERTY(QVariantList takes READ takes NOTIFY takesChanged)
    Q_PROPERTY(QString takeFilter READ takeFilter WRITE setTakeFilter NOTIFY takesChanged)
    Q_PROPERTY(QString searchText READ searchText WRITE setSearchText NOTIFY takesChanged)

public:
    explicit Backend(Library *library, QObject *parent = nullptr);
    ~Backend() override;
    static Backend *instance() { return s_instance; }

    QString projectName() const { return m_project.name; }
    QStringList projectNames() const;
    QVariantList screens() const { return m_screens; }
    QVariantList cameras() const { return m_cameras; }
    QVariantList mics() const { return m_mics; }
    bool systemAudio() const { return m_systemAudio; }
    QVariantList previews() const { return m_previews; }
    QVariantMap levels() const { return m_levels; }
    bool recording() const { return m_controller.isRecording(); }
    bool busy() const { return m_busy; }
    bool canRecord() const { return !m_controller.openedScene().outputs.isEmpty(); }
    QString elapsedText() const;
    QString footerText() const { return m_footer; }
    QString message() const { return m_message; }
    bool messageIsError() const { return m_messageIsError; }
    QVariantList takes() const { return m_takes; }
    QString takeFilter() const { return m_takeFilter; }
    void setTakeFilter(const QString &filter);
    QString searchText() const { return m_search; }
    void setSearchText(const QString &text);

    QImage frame(const QString &key) const { return m_frames.value(key); }

    // Opens the current project's sources. Called once the window is up, so it appears at once.
    Q_INVOKABLE void start();
    Q_INVOKABLE void refreshDevices();
    Q_INVOKABLE void addScreen();
    Q_INVOKABLE void removeSource(const QString &key);
    Q_INVOKABLE void toggleCamera(const QString &id);
    Q_INVOKABLE void toggleMic(const QString &id);
    Q_INVOKABLE void toggleSystemAudio();
    Q_INVOKABLE void setScreenFps(const QString &key, int fps);
    Q_INVOKABLE void toggleRecording();
    Q_INVOKABLE void stopAsBad();
    Q_INVOKABLE void addMarker();
    Q_INVOKABLE void newProject(const QString &name);
    Q_INVOKABLE void switchProject(const QString &name);
    Q_INVOKABLE void rateTake(int number, const QString &rating);
    Q_INVOKABLE void trashTake(int number);
    Q_INVOKABLE void showTake(int number);
    Q_INVOKABLE void playTake(int number);
    Q_INVOKABLE void dismissMessage();

signals:
    void projectChanged();
    void sourcesChanged();
    void levelsChanged();
    void recordingChanged();
    void busyChanged();
    void ticked();
    void messageChanged();
    void takesChanged();
    void frameChanged(const QString &key);

private:
    void reopen();
    void rebuildLists();
    void reloadTakes();
    void changeScene(const std::function<bool(Scene &, QString *)> &edit);
    void say(const QString &text, bool isError = false);
    void tick();
    void setBusy(bool busy);

    static Backend *s_instance;
    Library *m_library;
    Controller m_controller;
    Project m_project;
    QList<SourceEntry> m_deviceCameras, m_deviceMics;
    QVariantList m_screens, m_cameras, m_mics, m_previews, m_takes;
    bool m_systemAudio = false;
    QVariantMap m_levels;
    QHash<QString, QImage> m_frames;
    QHash<QString, bool> m_heard; // microphones that have picked up something as loud as a voice
    bool m_busy = false;
    bool m_silenceWarned = false;
    QString m_footer, m_message, m_takeFilter, m_search;
    bool m_messageIsError = false;
    QTimer m_timer;
    int m_ticks = 0;
};
