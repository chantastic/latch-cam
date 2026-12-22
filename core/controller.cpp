#include "controller.h"

#include "sources.h"
#include "wavwriter.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QStandardPaths>
#include <QStorageInfo>
#include <cmath>
#include <csignal>

Controller::Controller(Library *library, QObject *parent) : QObject(parent), m_library(library)
{
    connect(&m_recorder, &Recorder::sourceFailed, this, &Controller::sourceFailed);
}

Controller::~Controller() { close(); }

void Controller::close()
{
    if (m_recorder.isRecording())
        stopTake();
    m_recorder.close();
    qDeleteAll(m_shares);
    m_shares.clear();
    m_cameraModes.clear();
}

bool Controller::open(const Project &project, bool strict, QString *error)
{
    close();
    m_project = project;
    m_warnings.clear();
    Scene scene = project.scene;
    QList<VideoInput> videos;
    QList<AudioInput> audios;
    Scene opened;
    bool tokensChanged = false;

    auto skip = [&](const SceneOutput &o, const QString &why) {
        m_warnings << QStringLiteral("%1: %2").arg(o.name, why);
    };

    for (SceneOutput &o : scene.outputs) {
        if (o.isScreen()) {
            auto *share = new ScreenShare(this);
            QString why;
            if (!share->open(o.restoreToken, 120000, &why)) {
                delete share;
                skip(o, why);
                continue;
            }
            m_shares << share;
            if (share->restoreToken() != o.restoreToken) {
                o.restoreToken = share->restoreToken();
                tokensChanged = true;
            }
            VideoInput in;
            in.key = o.key;
            in.camera = false;
            in.pipewireFd = share->fd();
            in.pipewireNode = share->node();
            videos << in;
            opened.outputs << o;
        } else if (o.kind == QLatin1String("camera")) {
            SourceEntry cam;
            if (!SourceCatalog::resolveCamera(o.sourceId, o.sourceName, &cam)) {
                skip(o, QStringLiteral("the camera \"%1\" is not connected").arg(o.sourceName));
                continue;
            }
            VideoInput in;
            in.key = o.key;
            in.device = cam.id;
            in.width = cam.mode.width;
            in.height = cam.mode.height;
            in.fpsN = cam.mode.fpsN;
            in.fpsD = cam.mode.fpsD;
            in.mjpeg = cam.mode.mjpeg;
            m_cameraModes.insert(o.key, cam.mode);
            videos << in;
            opened.outputs << o;
        } else if (o.kind == QLatin1String("testVideo")) {
            VideoInput in;
            in.key = o.key;
            if (o.sourceId.startsWith(QLatin1String("pipewire:"))) {
                // For tests: any PipeWire video node, read the way a shared screen is.
                in.camera = false;
                in.pipewireNode = o.sourceId.mid(9).toUInt();
            } else {
                in.testPattern = o.sourceId.isEmpty() ? QStringLiteral("ball") : o.sourceId;
            }
            in.width = 1280;
            in.height = 720;
            in.fpsN = 30;
            videos << in;
            opened.outputs << o;
        } else if (o.kind == QLatin1String("microphone")) {
            SourceEntry mic;
            if (!SourceCatalog::resolveMicrophone(o.sourceId, o.sourceName, &mic)) {
                skip(o, QStringLiteral("the microphone \"%1\" is not connected").arg(o.sourceName));
                continue;
            }
            audios << AudioInput{o.key, mic.id, mic.channels, false};
            opened.outputs << o;
        } else if (o.kind == QLatin1String("systemAudio")) {
            audios << AudioInput{o.key, QStringLiteral("@DEFAULT_MONITOR@"), 2, false};
            opened.outputs << o;
        } else if (o.kind == QLatin1String("testAudio")) {
            audios << AudioInput{o.key, QString(), 2, true};
            opened.outputs << o;
        }
    }
    if (tokensChanged) {
        // Remember the screens, so next time the desktop doesn't have to ask.
        m_library->saveScene(m_project, scene);
    }
    if (strict && !m_warnings.isEmpty()) {
        if (error)
            *error = m_warnings.join(QStringLiteral("; "));
        close();
        return false;
    }
    m_opened = opened;
    if (videos.isEmpty() && audios.isEmpty())
        return true; // an empty scene is open, with nothing to show
    QString why;
    if (!m_recorder.open(videos, audios, &why)) {
        if (error)
            *error = why;
        close();
        return false;
    }
    return true;
}

double Controller::hoursLeft(const QString &folder, double bytesPerSecond)
{
    QString path = folder;
    while (!QFileInfo::exists(path) && path.contains(QLatin1Char('/')))
        path = path.left(path.lastIndexOf(QLatin1Char('/')));
    const QStorageInfo disk(path.isEmpty() ? QStringLiteral("/") : path);
    if (!disk.isValid() || bytesPerSecond <= 0)
        return -1;
    return double(disk.bytesAvailable()) / bytesPerSecond / 3600.0;
}

bool Controller::startTake(QString *error)
{
    auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    if (!m_recorder.isOpen())
        return fail(m_opened.outputs.isEmpty() ? QStringLiteral("nothing to record: choose a source first") : QStringLiteral("the sources are not open"));
    if (m_recorder.isRecording())
        return fail(QStringLiteral("a take is already being recorded"));
    QStringList missing;
    if (!m_recorder.waitReady(8000, &missing)) {
        QStringList names;
        for (const QString &key : missing)
            if (SceneOutput *o = m_opened.find(key))
                names << o->name;
        return fail(QStringLiteral("no signal from %1").arg(names.join(QStringLiteral(", "))));
    }

    // Many cameras run at 29.97 or 59.94 rather than 30 or 60. When the first one does, the screens are paced at the
    // matching rate, so the whole take has one frame rate and an editor never drops or repeats a frame.
    bool ntsc = false;
    for (const SceneOutput &o : m_opened.outputs)
        if (o.kind == QLatin1String("camera")) {
            ntsc = m_cameraModes.value(o.key).fpsD == 1001;
            break;
        }

    const QDateTime started = QDateTime::currentDateTime();
    QJsonArray files;
    for (const SceneOutput &o : m_opened.outputs) {
        QJsonObject f{{"name", o.fileName()}, {"kind", o.isVideo() ? QStringLiteral("video") : QStringLiteral("audio")},
                      {"source", QJsonObject{{"kind", o.kind}, {"id", o.sourceId}, {"name", o.sourceName}, {"detail", o.detail}}}};
        if (o.isVideo())
            f.insert("embeddedAudio", QJsonArray::fromStringList(m_opened.audioFor(o)));
        files << f;
    }
    m_manifest = QJsonObject{{"version", 1}, {"status", "recording"}, {"startedAt", started.toString(Qt::ISODateWithMs)},
                             {"files", files}, {"pid", qint64(QCoreApplication::applicationPid())}, {"markers", QJsonArray()},
                             {"problems", QJsonArray()}, {"platform", "linux"}};
    QString why;
    m_take = m_library->createTake(m_project, started, m_manifest, &why);
    if (!m_take.valid())
        return fail(why);
    m_manifest.insert("number", m_take.number);

    QList<MovieOutput> movies;
    QList<WavOutput> wavs;
    for (const SceneOutput &o : m_opened.outputs) {
        if (o.isAudio()) {
            wavs << WavOutput{o.key, m_take.folder + QLatin1Char('/') + o.fileName()};
            continue;
        }
        MovieOutput m;
        m.source = o.key;
        m.path = m_take.folder + QLatin1Char('/') + o.fileName();
        m.codec = o.codec;
        m.tenBit = o.tenBit;
        m.crop = o.area;
        const QSize size = m_recorder.videoSize(o.key);
        if (o.kind == QLatin1String("camera")) {
            const CameraMode mode = m_cameraModes.value(o.key);
            m.fpsN = mode.fpsN;
            m.fpsD = mode.fpsD;
            m.maxLongEdge = 0; // a camera is recorded at its own size
        } else {
            m.fpsN = ntsc ? o.fps * 1000 : o.fps;
            m.fpsD = ntsc ? 1001 : 1;
            m.maxLongEdge = o.maxLongEdge;
        }
        const QSize picture = o.area.isEmpty() ? size : o.area.size();
        m.bitrateKbps = Scene::defaultMbps(o, picture.width(), picture.height()) * 1000;
        for (const QString &name : m_opened.audioFor(o))
            if (SceneOutput *a = m_opened.find(name))
                m.audio << a->key;
        movies << m;
    }

    if (!m_recorder.startTake(movies, wavs, &m_start, &why)) {
        // Nothing was recorded: leave no empty take behind.
        QDir(m_take.folder).removeRecursively();
        m_library->rescan(m_project);
        m_take = Take();
        return fail(why);
    }
    m_manifest.insert("startedAt", m_start.startedAt.toString(Qt::ISODateWithMs));
    m_manifest.insert("startTimecode", m_start.timecode);
    m_manifest.insert("originHostSeconds", m_start.origin);
    m_manifest.insert("frameRate", QStringLiteral("%1/%2").arg(m_start.fpsN).arg(m_start.fpsD));
    m_library->writeManifest(m_take, m_manifest);
    return true;
}

bool Controller::addMarker(const QString &label, double *seconds)
{
    if (!m_recorder.isRecording())
        return false;
    const double at = std::round(m_recorder.elapsed() * 100) / 100;
    QJsonArray markers = m_manifest.value("markers").toArray();
    QJsonObject marker{{"seconds", at}};
    if (!label.isEmpty())
        marker.insert("label", label);
    markers << marker;
    m_manifest.insert("markers", markers);
    m_library->writeManifest(m_take, m_manifest);
    if (seconds)
        *seconds = at;
    return true;
}

QJsonObject Controller::stopTake(bool bad)
{
    if (!m_recorder.isRecording())
        return {};
    const QJsonObject report = m_recorder.stopTake();
    // What the recorder knows by source key, the take's files know by name.
    QJsonArray files;
    for (const QJsonValue &v : report.value("files").toArray()) {
        QJsonObject f = v.toObject();
        if (SceneOutput *o = m_opened.find(f.value("source").toString())) {
            f.insert("source", o->name);
            if (!f.contains("name"))
                continue; // audio that was only carried inside movies
            f.insert("bytes", QFileInfo(m_take.folder + QLatin1Char('/') + f.value("name").toString()).size());
        }
        files << f;
    }
    QJsonArray problems;
    for (const QJsonValue &v : report.value("problems").toArray()) {
        QString text = v.toString();
        for (const SceneOutput &o : m_opened.outputs)
            if (text.startsWith(o.key + QLatin1Char(' ')) || text.startsWith(o.key + QLatin1Char(':')))
                text = o.name + text.mid(o.key.size());
        problems << text;
    }
    // A microphone that heard nothing at all is almost always the wrong one, or muted. Silence from the computer's
    // own sound is ordinary: nothing was playing.
    for (const QJsonValue &v : files) {
        const QJsonObject f = v.toObject();
        SceneOutput *o = m_opened.find(f.value("source").toString());
        if (o && o->kind == QLatin1String("microphone") && f.value("peakDb").toDouble() < -80)
            problems << QStringLiteral("%1 was silent for the whole take: is it the right microphone, and unmuted?").arg(o->name);
    }
    m_manifest.insert("status", "complete");
    m_manifest.insert("durationSeconds", report.value("durationSeconds"));
    m_manifest.insert("report", QJsonObject{{"files", files}});
    m_manifest.insert("problems", problems);
    m_manifest.remove("pid");
    if (bad)
        m_manifest.insert("rating", "bad");
    m_library->writeManifest(m_take, m_manifest);
    m_library->refreshTake(m_take);

    QJsonObject out{{"take", m_take.number}, {"folder", m_take.folder}, {"durationSeconds", report.value("durationSeconds")},
                    {"startTimecode", m_manifest.value("startTimecode")}, {"files", files}, {"problems", problems}};
    if (bad)
        out.insert("rating", "bad");
    return out;
}

QJsonObject Controller::status()
{
    QJsonObject s = m_recorder.isOpen() ? m_recorder.health() : QJsonObject{{"recording", false}};
    // Sources by the names people gave them, not by key.
    for (const char *group : {"videos", "audios"}) {
        QJsonArray renamed;
        for (const QJsonValue &v : s.value(QLatin1String(group)).toArray()) {
            QJsonObject o = v.toObject();
            if (SceneOutput *out = m_opened.find(o.value("source").toString()))
                o.insert("source", out->name);
            renamed << o;
        }
        if (s.contains(QLatin1String(group)))
            s.insert(QLatin1String(group), renamed);
    }
    s.insert("project", m_project.name);
    if (m_recorder.isRecording()) {
        s.insert("take", m_take.number);
        s.insert("folder", m_take.folder);
    }
    const double left = hoursLeft(m_project.folder, m_opened.estimatedBytesPerSecond());
    if (left >= 0)
        s.insert("diskHoursLeft", std::round(left * 10) / 10);
    if (!m_warnings.isEmpty())
        s.insert("warnings", QJsonArray::fromStringList(m_warnings));
    const QStringList problems = m_recorder.problems();
    if (!problems.isEmpty())
        s.insert("problems", QJsonArray::fromStringList(problems));
    return s;
}

// ---- recovery ---------------------------------------------------------------------------------------------------

static double probeSeconds(const QString &file)
{
    QProcess p;
    p.start(QStringLiteral("ffprobe"), {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
                                        QStringLiteral("-of"), QStringLiteral("csv=p=0"), file});
    if (!p.waitForFinished(20000))
        return -1;
    bool ok = false;
    const double d = QString::fromUtf8(p.readAllStandardOutput()).trimmed().toDouble(&ok);
    return ok ? d : -1;
}

static double probeRate(const QString &file)
{
    QProcess p;
    p.start(QStringLiteral("ffprobe"), {QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-select_streams"), QStringLiteral("v:0"),
                                        QStringLiteral("-show_entries"), QStringLiteral("stream=r_frame_rate"), QStringLiteral("-of"), QStringLiteral("csv=p=0"), file});
    if (!p.waitForFinished(20000))
        return 0;
    const QStringList parts = QString::fromUtf8(p.readAllStandardOutput()).trimmed().split(QLatin1Char('/'));
    const double n = parts.value(0).toDouble(), d = parts.value(1, QStringLiteral("1")).toDouble();
    return d > 0 ? n / d : 0;
}

// The take's start timecode counts frames at the take's rate; a movie at another rate needs its own frame number.
static QString timecodeFor(const QString &takeTimecode, const QString &takeRate, double movieRate)
{
    const QStringList tc = takeTimecode.split(QLatin1Char(':'));
    const QStringList rate = takeRate.split(QLatin1Char('/'));
    if (tc.size() != 4 || movieRate <= 0)
        return takeTimecode;
    const double takeFps = rate.value(1, QStringLiteral("1")).toDouble() > 0 ? rate.value(0).toDouble() / rate.value(1, QStringLiteral("1")).toDouble() : 0;
    const int takeNominal = std::max(1, int(std::lround(takeFps > 0 ? takeFps : movieRate)));
    const int movieNominal = std::max(1, int(std::lround(movieRate)));
    const int frame = std::min(movieNominal - 1, tc[3].toInt() * movieNominal / takeNominal);
    return QStringLiteral("%1:%2:%3:%4").arg(tc[0], tc[1], tc[2]).arg(frame, 2, 10, QLatin1Char('0'));
}

QJsonArray Controller::recover(Library *library, qint64 projectId)
{
    QJsonArray done;
    const bool haveFfmpeg = !QStandardPaths::findExecutable(QStringLiteral("ffmpeg")).isEmpty();
    for (const Project &p : library->projects()) {
        if (projectId && p.id != projectId)
            continue;
        for (Take t : library->takes(p.id)) {
            if (t.status != QLatin1String("recording") && t.status != QLatin1String("interrupted"))
                continue;
            QJsonObject m = t.manifest();
            const qint64 pid = qint64(m.value("pid").toDouble());
            // Never touch a take that a live process is still recording.
            if (t.status == QLatin1String("recording") && pid > 0 && ::kill(pid_t(pid), 0) == 0)
                continue;
            QStringList notes;
            double longest = 0;
            bool anyFile = false, allOk = true;
            for (const QJsonValue &v : m.value("files").toArray()) {
                const QString name = v.toObject().value("name").toString();
                const QString path = t.folder + QLatin1Char('/') + name;
                if (!QFileInfo::exists(path) || QFileInfo(path).size() == 0) {
                    notes << QStringLiteral("%1 was never written").arg(name);
                    allOk = false;
                    continue;
                }
                if (name.endsWith(QLatin1String(".wav"), Qt::CaseInsensitive)) {
                    QString why;
                    const qint64 frames = WavWriter::repair(path, &why);
                    if (frames < 0) {
                        notes << QStringLiteral("%1: %2").arg(name, why);
                        allOk = false;
                        continue;
                    }
                    longest = std::max(longest, frames / 48000.0);
                    anyFile = true;
                    continue;
                }
                // The movie was written in fragments and plays as it is. Rewriting it as an ordinary movie makes
                // editors happier, and puts the timecode back.
                if (haveFfmpeg) {
                    const QString fixed = path + QStringLiteral(".recovering.mov");
                    QStringList args{QStringLiteral("-v"), QStringLiteral("error"), QStringLiteral("-y"), QStringLiteral("-i"), path,
                                     QStringLiteral("-map"), QStringLiteral("0:v"), QStringLiteral("-map"), QStringLiteral("0:a?"), QStringLiteral("-c"), QStringLiteral("copy")};
                    const QString tc = timecodeFor(m.value("startTimecode").toString(), m.value("frameRate").toString(), probeRate(path));
                    if (!tc.isEmpty())
                        args << QStringLiteral("-timecode") << tc;
                    args << fixed;
                    QProcess ff;
                    ff.start(QStringLiteral("ffmpeg"), args);
                    if (ff.waitForFinished(600000) && ff.exitCode() == 0 && QFileInfo(fixed).size() > 0) {
                        QFile::remove(path);
                        QFile::rename(fixed, path);
                    } else {
                        QFile::remove(fixed);
                        notes << QStringLiteral("%1 was left as it was cut off").arg(name);
                    }
                }
                const double secs = probeSeconds(path);
                if (secs <= 0) {
                    notes << QStringLiteral("%1 can't be read").arg(name);
                    allOk = false;
                    continue;
                }
                longest = std::max(longest, secs);
                anyFile = true;
            }
            QJsonArray problems = m.value("problems").toArray();
            const QString cut = QStringLiteral("the take was cut off; %1 s were saved").arg(longest, 0, 'f', 1);
            bool had = false;
            for (const QJsonValue &pv : problems)
                had = had || pv.toString().startsWith(QLatin1String("the take was cut off"));
            if (!had)
                problems.prepend(cut);
            for (const QString &n : notes)
                if (!problems.contains(n))
                    problems << n;
            m.insert("problems", problems);
            m.insert("status", anyFile ? "recovered" : "interrupted");
            m.insert("durationSeconds", longest);
            m.remove("pid");
            library->writeManifest(t, m);
            done << QJsonObject{{"project", p.name}, {"take", t.number}, {"folder", t.folder}, {"recovered", anyFile}, {"complete", allOk},
                                {"durationSeconds", longest}, {"notes", QJsonArray::fromStringList(notes)}};
        }
    }
    return done;
}
