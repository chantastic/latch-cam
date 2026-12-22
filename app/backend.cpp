#include "backend.h"

#include "sceneedit.h"
#include "sources.h"

#include <QDesktopServices>
#include <QDir>
#include <QJsonArray>
#include <QUrl>
#include <cmath>

Backend *Backend::s_instance = nullptr;

static QString clockText(double seconds)
{
    const int s = int(seconds);
    return s >= 3600 ? QStringLiteral("%1:%2:%3").arg(s / 3600).arg(s / 60 % 60, 2, 10, QLatin1Char('0')).arg(s % 60, 2, 10, QLatin1Char('0'))
                     : QStringLiteral("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QLatin1Char('0'));
}

Backend::Backend(Library *library, QObject *parent) : QObject(parent), m_library(library), m_controller(library)
{
    s_instance = this;
    m_project = m_library->currentProject();
    connect(m_controller.recorder(), &Recorder::previewFrame, this, [this](const QString &key, const QByteArray &rgba, int width, int height) {
        // The bytes belong to the recorder's thread; the image keeps its own copy.
        m_frames.insert(key, QImage(reinterpret_cast<const uchar *>(rgba.constData()), width, height, width * 4, QImage::Format_RGBA8888).copy());
        emit frameChanged(key);
    });
    connect(&m_controller, &Controller::sourceFailed, this, [this](const QString &name, const QString &text) {
        QString who = name;
        Scene scene = m_controller.openedScene();
        if (SceneOutput *o = scene.find(name))
            who = o->name;
        say(tr("%1 stopped: %2").arg(who, text), true);
    });
    m_timer.setInterval(100);
    connect(&m_timer, &QTimer::timeout, this, &Backend::tick);
    rebuildLists();
    reloadTakes();
}

Backend::~Backend()
{
    m_controller.close();
    s_instance = nullptr;
}

QStringList Backend::projectNames() const
{
    QStringList names;
    for (const Project &p : m_library->projects())
        names << p.name;
    return names;
}

QString Backend::elapsedText() const
{
    return clockText(m_controller.isRecording() ? m_controller.recorder()->elapsed() : 0);
}

void Backend::say(const QString &text, bool isError)
{
    m_message = text;
    m_messageIsError = isError;
    emit messageChanged();
}

void Backend::dismissMessage() { say(QString()); }

void Backend::setBusy(bool busy)
{
    if (busy == m_busy)
        return;
    m_busy = busy;
    emit busyChanged();
}

void Backend::start()
{
    // A project to record into, before the first one is made by hand: named after today.
    if (!m_project.valid()) {
        QString why;
        m_project = m_library->createProject(QDate::currentDate().toString(QStringLiteral("yyyy-MM-dd")), QString(), &why);
        if (!m_project.valid()) {
            say(why, true);
            return;
        }
        m_library->useProject(m_project);
        emit projectChanged();
    }
    const QJsonArray recovered = Controller::recover(m_library);
    if (!recovered.isEmpty())
        say(recovered.size() == 1 ? tr("A take that was cut off has been finished.") : tr("%1 takes that were cut off have been finished.").arg(recovered.size()));
    refreshDevices();
    reopen();
    m_timer.start();
}

void Backend::refreshDevices()
{
    m_deviceCameras = SourceCatalog::cameras();
    m_deviceMics = SourceCatalog::microphones();
    rebuildLists();
}

// The lists the window shows: every connected device with whether it is chosen, and every chosen thing that is gone.
void Backend::rebuildLists()
{
    const Scene scene = m_project.scene;
    const QStringList warnings = m_controller.warnings();
    auto warningFor = [&](const SceneOutput &o) {
        for (const QString &w : warnings)
            if (w.startsWith(o.name + QLatin1Char(':')))
                return w.mid(o.name.size() + 2);
        return QString();
    };
    m_screens.clear();
    m_cameras.clear();
    m_mics.clear();
    m_previews.clear();
    m_systemAudio = false;

    for (const SceneOutput &o : scene.outputs) {
        if (o.isScreen() || o.kind == QLatin1String("testVideo")) {
            const QSize size = m_controller.recorder()->videoSize(o.key);
            m_screens << QVariantMap{{"key", o.key}, {"name", o.name}, {"fps", o.fps}, {"warning", warningFor(o)},
                                     {"detail", size.isValid() && size.width() > 0 ? QStringLiteral("%1×%2").arg(size.width()).arg(size.height()) : QString()}};
        }
        if (o.kind == QLatin1String("systemAudio"))
            m_systemAudio = true;
    }
    for (const SourceEntry &e : m_deviceCameras) {
        QVariantMap row{{"id", e.id}, {"name", e.name}, {"detail", e.detail}, {"on", false}, {"file", QString()}, {"warning", QString()}};
        for (const SceneOutput &o : scene.outputs)
            if (o.kind == QLatin1String("camera") && o.sourceName == e.name) {
                row["on"] = true;
                row["file"] = o.name;
                row["warning"] = warningFor(o);
            }
        m_cameras << row;
    }
    for (const SourceEntry &e : m_deviceMics) {
        QVariantMap row{{"id", e.id}, {"name", e.name}, {"detail", e.detail}, {"on", false}, {"file", QString()}, {"warning", QString()}};
        for (const SceneOutput &o : scene.outputs)
            if (o.kind == QLatin1String("microphone") && o.sourceId == e.id) {
                row["on"] = true;
                row["file"] = o.name;
                row["warning"] = warningFor(o);
            }
        m_mics << row;
    }
    // Chosen, but unplugged: still listed, so it can be seen and switched off.
    for (const SceneOutput &o : scene.outputs) {
        const bool camera = o.kind == QLatin1String("camera"), mic = o.kind == QLatin1String("microphone");
        if (!camera && !mic)
            continue;
        bool listed = false;
        for (const QVariant &v : camera ? m_cameras : m_mics)
            listed = listed || v.toMap().value("file").toString() == o.name;
        if (listed)
            continue;
        const QVariantMap row{{"id", camera ? o.sourceName : o.sourceId}, {"name", o.sourceName}, {"detail", QString()}, {"on", true}, {"file", o.name},
                              {"warning", tr("not connected")}};
        (camera ? m_cameras : m_mics) << row;
    }
    const Scene opened = m_controller.openedScene();
    for (const SceneOutput &o : opened.outputs) {
        if (!o.isVideo())
            continue;
        const QStringList audio = opened.audioFor(o);
        m_previews << QVariantMap{{"key", o.key}, {"name", o.name}, {"audio", audio.isEmpty() ? tr("no audio") : QStringLiteral("♪ ") + audio.join(QStringLiteral(" + "))}};
    }
    emit sourcesChanged();
}

void Backend::reopen()
{
    if (m_controller.isRecording())
        return;
    setBusy(true);
    m_frames.clear();
    m_heard.clear();
    QString why;
    const bool ok = m_controller.open(m_project, false, &why);
    // The scene may have gained screen tokens while opening.
    m_project = m_library->project(m_project.id);
    if (!ok) {
        say(why, true);
    } else {
        // A screen nobody chose (the sharing window was closed) is taken out again, or it would ask every time.
        Scene scene = m_project.scene;
        bool dropped = false;
        for (int i = scene.outputs.size() - 1; i >= 0; --i)
            if (scene.outputs[i].isScreen() && scene.outputs[i].restoreToken.isEmpty() && !m_controller.openedScene().find(scene.outputs[i].key)) {
                scene.outputs.removeAt(i);
                dropped = true;
            }
        if (dropped)
            m_library->saveScene(m_project, scene);
        const Scene opened = m_controller.openedScene();
        for (const SceneOutput &o : opened.outputs)
            if (o.isVideo())
                m_controller.recorder()->setPreview(o.key, true, 360);
        const QStringList warnings = m_controller.warnings();
        if (!warnings.isEmpty())
            say(warnings.join(QStringLiteral("\n")), true);
    }
    rebuildLists();
    setBusy(false);
}

void Backend::changeScene(const std::function<bool(Scene &, QString *)> &edit)
{
    if (m_controller.isRecording()) {
        say(tr("Sources can't change while a take is being recorded."), true);
        return;
    }
    Scene scene = m_project.scene;
    QString why;
    if (!edit(scene, &why)) {
        say(why, true);
        return;
    }
    m_library->saveScene(m_project, scene);
    dismissMessage();
    reopen();
}

void Backend::addScreen()
{
    changeScene([](Scene &scene, QString *) {
        SceneOutput o;
        o.kind = QStringLiteral("display");
        o.key = scene.freeKey();
        o.name = scene.freeName(o.kind);
        o.sourceName = QStringLiteral("Chosen in the desktop's screen-sharing window");
        scene.outputs.prepend(o);
        return true;
    });
}

void Backend::removeSource(const QString &key)
{
    changeScene([key](Scene &scene, QString *) {
        for (int i = 0; i < scene.outputs.size(); ++i)
            if (scene.outputs[i].key == key)
                scene.outputs.removeAt(i);
        return true;
    });
}

void Backend::toggleCamera(const QString &id)
{
    changeScene([this, id](Scene &scene, QString *) {
        QString name = id;
        for (const SourceEntry &e : m_deviceCameras)
            if (e.id == id)
                name = e.name;
        for (int i = 0; i < scene.outputs.size(); ++i)
            if (scene.outputs[i].kind == QLatin1String("camera") && scene.outputs[i].sourceName == name) {
                scene.outputs.removeAt(i);
                return true;
            }
        for (const SourceEntry &e : m_deviceCameras)
            if (e.id == id) {
                SceneOutput o;
                o.kind = QStringLiteral("camera");
                o.key = scene.freeKey();
                o.name = scene.freeName(o.kind);
                o.sourceId = e.id;
                o.sourceName = e.name;
                o.detail = e.detail;
                scene.outputs << o;
            }
        return true;
    });
}

void Backend::toggleMic(const QString &id)
{
    changeScene([this, id](Scene &scene, QString *) {
        for (int i = 0; i < scene.outputs.size(); ++i)
            if (scene.outputs[i].kind == QLatin1String("microphone") && scene.outputs[i].sourceId == id) {
                scene.outputs.removeAt(i);
                return true;
            }
        for (const SourceEntry &e : m_deviceMics)
            if (e.id == id) {
                SceneOutput o;
                o.kind = QStringLiteral("microphone");
                o.key = scene.freeKey();
                o.name = scene.freeName(o.kind);
                o.sourceId = e.id;
                o.sourceName = e.name;
                o.detail = e.detail;
                scene.outputs << o;
            }
        return true;
    });
}

void Backend::toggleSystemAudio()
{
    const bool on = !m_systemAudio;
    changeScene([on](Scene &scene, QString *why) {
        return applySceneOptions(scene, {{on ? QStringLiteral("system") : QStringLiteral("no-system"), {QString()}}}, why);
    });
}

void Backend::setScreenFps(const QString &key, int fps)
{
    changeScene([key, fps](Scene &scene, QString *) {
        if (SceneOutput *o = scene.find(key))
            o->fps = fps == 60 ? 60 : 30;
        return true;
    });
}

void Backend::toggleRecording()
{
    if (m_busy)
        return;
    if (m_controller.isRecording()) {
        setBusy(true);
        const QJsonObject report = m_controller.stopTake(false);
        setBusy(false);
        emit recordingChanged();
        const QJsonArray problems = report.value("problems").toArray();
        QStringList lines{tr("Take %1 saved: %2").arg(report.value("take").toInt()).arg(clockText(report.value("durationSeconds").toDouble()))};
        for (const QJsonValue &v : problems)
            lines << v.toString();
        say(lines.join(QStringLiteral("\n")), !problems.isEmpty());
        reloadTakes();
        return;
    }
    QString why;
    if (!m_controller.isOpen() && m_project.scene.outputs.isEmpty()) {
        say(tr("Choose something to record first: a screen, a camera or a microphone."), true);
        return;
    }
    if (!m_controller.startTake(&why)) {
        say(why, true);
        return;
    }
    m_silenceWarned = false;
    dismissMessage();
    emit recordingChanged();
    reloadTakes();
}

void Backend::stopAsBad()
{
    if (!m_controller.isRecording())
        return;
    const QJsonObject report = m_controller.stopTake(true);
    emit recordingChanged();
    say(tr("Take %1 marked bad.").arg(report.value("take").toInt()));
    reloadTakes();
}

void Backend::addMarker()
{
    double at = 0;
    if (m_controller.addMarker(QString(), &at))
        say(tr("Marker at %1").arg(clockText(at)));
}

void Backend::newProject(const QString &name)
{
    if (m_controller.isRecording()) {
        say(tr("Stop the take before changing project."), true);
        return;
    }
    QString why;
    const Project p = m_library->createProject(name, QString(), &why);
    if (!p.valid()) {
        say(why, true);
        return;
    }
    m_library->useProject(p);
    m_project = p;
    emit projectChanged();
    dismissMessage();
    reopen();
    reloadTakes();
}

void Backend::switchProject(const QString &name)
{
    if (m_controller.isRecording()) {
        say(tr("Stop the take before changing project."), true);
        return;
    }
    QString why;
    const Project p = m_library->findProject(name, &why);
    if (!p.valid()) {
        say(why, true);
        return;
    }
    if (p.id == m_project.id)
        return;
    m_library->useProject(p);
    m_project = p;
    emit projectChanged();
    dismissMessage();
    reopen();
    reloadTakes();
}

void Backend::setTakeFilter(const QString &filter)
{
    m_takeFilter = filter;
    reloadTakes();
}

void Backend::setSearchText(const QString &text)
{
    m_search = text;
    reloadTakes();
}

void Backend::reloadTakes()
{
    m_takes.clear();
    if (m_project.valid()) {
        QList<Take> list;
        if (m_search.trimmed().isEmpty()) {
            list = m_library->takes(m_project.id, m_takeFilter);
        } else {
            QString why;
            list = m_library->search(m_search, m_project.id, false, &why);
        }
        // Newest first.
        for (int i = list.size() - 1; i >= 0; --i) {
            const Take &t = list[i];
            m_takes << QVariantMap{{"number", t.number}, {"when", t.started.toString(QStringLiteral("d MMM HH:mm"))}, {"duration", clockText(t.duration)},
                                   {"rating", t.rating}, {"note", t.note}, {"problems", t.problems}, {"status", t.status}, {"title", t.title}};
        }
    }
    emit takesChanged();
}

void Backend::rateTake(int number, const QString &rating)
{
    Take t = m_library->take(m_project.id, number);
    if (!t.valid())
        return;
    // Pressing the same rating again clears it.
    m_library->rateTake(t, t.rating == rating ? QStringLiteral("clear") : rating, QString(), false);
    reloadTakes();
}

void Backend::trashTake(int number)
{
    const Take t = m_library->take(m_project.id, number);
    if (!t.valid())
        return;
    if (m_controller.isRecording() && m_controller.currentTake().id == t.id) {
        say(tr("That take is still being recorded."), true);
        return;
    }
    QString why;
    if (!m_library->trashTake(t, &why))
        say(why, true);
    else
        say(tr("Take %1 is in the Trash.").arg(number));
    reloadTakes();
}

void Backend::showTake(int number)
{
    const Take t = m_library->take(m_project.id, number);
    if (t.valid())
        QDesktopServices::openUrl(QUrl::fromLocalFile(t.folder));
}

void Backend::playTake(int number)
{
    const Take t = m_library->take(m_project.id, number);
    if (!t.valid())
        return;
    // The first movie, or the first WAV of a take with no picture.
    QString file;
    for (const QJsonValue &v : t.manifest().value("files").toArray()) {
        const QString name = v.toObject().value("name").toString();
        if (file.isEmpty() || (name.endsWith(QLatin1String(".mov")) && !file.endsWith(QLatin1String(".mov"))))
            file = name;
    }
    if (!file.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(t.folder + QLatin1Char('/') + file));
}

void Backend::tick()
{
    ++m_ticks;
    if (m_controller.isRecording())
        emit ticked();
    if (m_ticks % 2 != 0 || !m_controller.isOpen())
        return;
    const QJsonObject s = m_controller.status();
    QVariantMap levels;
    QStringList deaf;
    for (const QJsonValue &v : s.value("audios").toArray()) {
        const QJsonObject o = v.toObject();
        const QString name = o.value("source").toString();
        const double db = o.value("peakDb").toDouble(-120);
        // -60 dB is an empty meter, 0 dB a full one.
        levels.insert(name, std::clamp((db + 60.0) / 60.0, 0.0, 1.0));
        if (db > -45)
            m_heard.insert(name, true);
        Scene scene = m_controller.openedScene();
        if (SceneOutput *out = scene.find(name))
            if (out->kind == QLatin1String("microphone") && !m_heard.value(name))
                deaf << name;
    }
    levels.insert(QStringLiteral("__deaf"), deaf);
    m_levels = levels;
    emit levelsChanged();

    // Ten seconds into a take, a microphone that still hasn't heard anything is almost certainly the wrong one.
    if (m_controller.isRecording() && !m_silenceWarned && !deaf.isEmpty() && m_controller.recorder()->elapsed() > 10) {
        m_silenceWarned = true;
        say(tr("%1 hasn't heard anything yet. Is it the right microphone, and unmuted?").arg(deaf.join(QStringLiteral(", "))), true);
    }

    if (m_ticks % 10 == 0 || m_footer.isEmpty()) {
        const double bps = m_controller.openedScene().estimatedBytesPerSecond();
        const double hours = s.value("diskHoursLeft").toDouble(-1);
        QString footer;
        if (m_controller.isRecording() && hours >= 0)
            footer = hours >= 1 ? tr("%1 h left on the disk").arg(hours, 0, 'f', 1) : tr("%1 min left on the disk").arg(int(hours * 60));
        else if (bps > 0)
            footer = tr("10 minutes ≈ %1 GB").arg(bps * 600 / 1e9, 0, 'f', 1) + (hours >= 0 ? tr(" · %1 h fit on the disk").arg(hours, 0, 'f', 1) : QString());
        if (footer != m_footer) {
            m_footer = footer;
            emit ticked();
        }
    }
}
