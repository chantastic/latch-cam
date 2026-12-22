// The `latch` command: everything the app does, from a terminal.
#include "controller.h"
#include "library.h"
#include "mcp.h"
#include "portal.h"
#include "recorder.h"
#include "sceneedit.h"
#include "sources.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QStandardPaths>
#include <QTextStream>
#include <QTimer>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <unistd.h>

namespace {

constexpr int kOk = 0, kFailed = 1, kWithProblems = 3;

struct Args {
    QStringList positional;
    SceneOptions options; // every --option, with its values
    bool has(const char *name) const { return options.contains(QLatin1String(name)); }
    QString value(const char *name) const { return options.value(QLatin1String(name)).value(0); }
    bool json() const { return has("json"); }
};

// Options that stand alone. Every other option takes the next word as its value.
const QStringList kFlags = {"json", "status-json", "no-post", "no-activity", "yes", "raw", "force", "help", "version", "request",
                            "system", "no-system", "repick", "screen-8bit", "screen-10bit", "test-video", "test-audio", "bad", "all", "missing"};

void out(const QString &text) { QTextStream(stdout) << text << Qt::endl; }
void err(const QString &text) { QTextStream(stderr) << text << Qt::endl; }
void printJson(const QJsonObject &o) { QTextStream(stdout) << QString::fromUtf8(QJsonDocument(o).toJson(QJsonDocument::Indented)); }

int fail(const QString &why)
{
    err(QStringLiteral("latch: %1").arg(why));
    return kFailed;
}

bool parse(const QStringList &words, Args *args, QString *error)
{
    for (int i = 0; i < words.size(); ++i) {
        const QString w = words[i];
        if (!w.startsWith(QLatin1String("--")) || w == QLatin1String("--")) {
            args->positional << w;
            continue;
        }
        QString name = w.mid(2), value;
        const int eq = name.indexOf(QLatin1Char('='));
        const bool inlineValue = eq >= 0;
        if (inlineValue) {
            value = name.mid(eq + 1);
            name = name.left(eq);
        }
        if (!kFlags.contains(name) && !inlineValue) {
            if (i + 1 >= words.size()) {
                *error = QStringLiteral("--%1 needs a value").arg(name);
                return false;
            }
            value = words[++i];
        }
        // An option given twice is refused, rather than one of them being quietly ignored.
        if (args->options.contains(name) && name != QLatin1String("audio-in")) {
            *error = QStringLiteral("--%1 was given twice").arg(name);
            return false;
        }
        args->options[name] << value;
    }
    return true;
}

// The options of `args` that describe a scene, checked against the ones this command also takes.
bool sceneOptions(const Args &args, const QStringList &alsoAllowed, SceneOptions *scene, QString *error)
{
    QStringList known;
    for (const SceneOptionSpec &s : sceneOptionSpecs())
        known << QLatin1String(s.name);
    for (auto it = args.options.constBegin(); it != args.options.constEnd(); ++it) {
        if (known.contains(it.key()))
            scene->insert(it.key(), it.value());
        else if (!alsoAllowed.contains(it.key())) {
            *error = QStringLiteral("unknown option --%1 (see latch --help)").arg(it.key());
            return false;
        }
    }
    return true;
}

bool onlyOptions(const Args &args, const QStringList &allowed, QString *error)
{
    for (auto it = args.options.constBegin(); it != args.options.constEnd(); ++it)
        if (!allowed.contains(it.key())) {
            *error = QStringLiteral("unknown option --%1 (see latch --help)").arg(it.key());
            return false;
        }
    return true;
}

QString clock(double seconds)
{
    const int s = int(seconds);
    return s >= 3600 ? QStringLiteral("%1:%2:%3").arg(s / 3600).arg(s / 60 % 60, 2, 10, QLatin1Char('0')).arg(s % 60, 2, 10, QLatin1Char('0'))
                     : QStringLiteral("%1:%2").arg(s / 60).arg(s % 60, 2, 10, QLatin1Char('0'));
}

bool projectFor(Library &lib, const Args &args, Project *p, QString *error)
{
    const QString name = args.value("project");
    *p = name.isEmpty() ? lib.currentProject() : lib.findProject(name, error);
    if (!p->valid() && name.isEmpty())
        *error = QStringLiteral("there are no projects yet. Make one with: latch project new NAME");
    return p->valid();
}

bool takeFor(Library &lib, const Project &p, const QString &word, Take *t, QString *error)
{
    bool ok = false;
    const int number = word.toInt(&ok);
    if (!ok || number <= 0) {
        *error = QStringLiteral("\"%1\" is not a take number").arg(word);
        return false;
    }
    *t = lib.take(p.id, number);
    if (!t->valid())
        *error = QStringLiteral("%1 has no take %2").arg(p.name).arg(number);
    return t->valid();
}

std::atomic<int> g_signal{0};
void onSignal(int sig) { g_signal = sig; }

const char *kHelp = R"(latch: record every screen, camera and mic at once, each to its own file, all in sync.

Projects and scenes
  latch project new NAME [--folder PATH]   make a project and switch to it
  latch project list | use NAME | show | open PATH
  latch sources                            what can be recorded now
  latch scene                              the current project's sources and settings
  latch scene set OPTIONS                  change them (options below)

Recording
  latch record [--seconds N] [--project NAME] [OPTIONS] [--bad]
                                            record a take; Ctrl-C stops. Options change this take only.
  latch preview [NAME] [--out FILE]        save a JPEG of what a screen or camera sees now

Takes
  latch takes [--project NAME]             list them (✓ good, ✗ bad, · unrated)
  latch take show N | rate N good|bad|clear [--note TEXT] | trash N [--yes]
  latch search QUERY [--project NAME] [--raw]
  latch rescan                             rebuild the take list from the folders on disk
  latch recover                            finish takes cut off by a crash or power cut

Other
  latch doctor                             check that this computer can record
  latch mcp                                the MCP server, for AI agents
  latch skill [install [FOLDER]]           instructions that teach an agent to use latch
  latch config [projects-folder PATH]

Scene options (for `scene set` and `record`)
)";

QString helpText()
{
    QString text = QString::fromUtf8(kHelp);
    for (const SceneOptionSpec &s : sceneOptionSpecs()) {
        if (QLatin1String(s.name).startsWith(QLatin1String("test-")))
            continue;
        const QString name = QStringLiteral("--%1%2").arg(QLatin1String(s.name), s.takesValue ? QStringLiteral(" VALUE") : QString());
        text += QStringLiteral("  %1 %2\n").arg(name, -25).arg(QString::fromUtf8(s.help));
    }
    text += QStringLiteral("\nFor scripts: --json prints results as JSON; `record --status-json` prints a line of JSON a second.\n"
                           "Exit status: 0 it worked, 1 it failed, 3 it worked with something to report.\n");
    return text;
}

// ---- commands ---------------------------------------------------------------------------------------------------

int cmdProject(Library &lib, const Args &a)
{
    const QString sub = a.positional.value(1, QStringLiteral("show"));
    QString why;
    if (!onlyOptions(a, {"json", "folder"}, &why))
        return fail(why);
    if (sub == QLatin1String("new")) {
        if (a.positional.size() < 3)
            return fail(QStringLiteral("a project needs a name: latch project new NAME"));
        const Project p = lib.createProject(a.positional[2], a.value("folder"), &why);
        if (!p.valid())
            return fail(why);
        lib.useProject(p);
        if (a.json())
            printJson({{"name", p.name}, {"folder", p.folder}});
        else
            out(QStringLiteral("Made %1 in %2").arg(p.name, p.folder));
        return kOk;
    }
    if (sub == QLatin1String("list")) {
        const QList<Project> all = lib.projects();
        if (a.json()) {
            QJsonArray arr;
            for (int i = 0; i < all.size(); ++i)
                arr << QJsonObject{{"name", all[i].name}, {"folder", all[i].folder}, {"current", i == 0}, {"takes", lib.takes(all[i].id).size()}};
            printJson({{"projects", arr}});
        } else if (all.isEmpty()) {
            out(QStringLiteral("No projects yet. Make one with: latch project new NAME"));
        } else {
            for (int i = 0; i < all.size(); ++i)
                out(QStringLiteral("%1 %2  %3 takes  %4").arg(i == 0 ? QStringLiteral("›") : QStringLiteral(" "), all[i].name).arg(lib.takes(all[i].id).size()).arg(all[i].folder));
        }
        return kOk;
    }
    if (sub == QLatin1String("use")) {
        if (a.positional.size() < 3)
            return fail(QStringLiteral("which project? latch project use NAME"));
        const Project p = lib.findProject(a.positional[2], &why);
        if (!p.valid())
            return fail(why);
        lib.useProject(p);
        out(QStringLiteral("Now in %1").arg(p.name));
        return kOk;
    }
    if (sub == QLatin1String("open")) {
        if (a.positional.size() < 3)
            return fail(QStringLiteral("which folder? latch project open PATH"));
        const Project p = lib.openProjectFolder(a.positional[2], &why);
        if (!p.valid())
            return fail(why);
        lib.useProject(p);
        out(QStringLiteral("Opened %1 (%2 takes)").arg(p.name).arg(lib.takes(p.id).size()));
        return kOk;
    }
    if (sub == QLatin1String("show")) {
        const Project p = lib.currentProject();
        if (!p.valid())
            return fail(QStringLiteral("there are no projects yet. Make one with: latch project new NAME"));
        if (a.json())
            printJson({{"name", p.name}, {"folder", p.folder}, {"takes", lib.takes(p.id).size()}, {"scene", describeScene(p.scene, p.folder)}});
        else
            out(QStringLiteral("%1\n%2\n%3 takes\n%4").arg(p.name, p.folder).arg(lib.takes(p.id).size()).arg(sceneText(p.scene, p.folder).chopped(1)));
        return kOk;
    }
    return fail(QStringLiteral("unknown: latch project %1").arg(sub));
}

int cmdSources(const Args &a)
{
    const QList<SourceEntry> displays = SourceCatalog::displays(), cameras = SourceCatalog::cameras(), mics = SourceCatalog::microphones(),
                             windows = SourceCatalog::windows();
    const SourceEntry system = SourceCatalog::systemAudio();
    if (a.json()) {
        auto arr = [](const QList<SourceEntry> &l) {
            QJsonArray x;
            for (const SourceEntry &e : l)
                x << e.toJson();
            return x;
        };
        printJson({{"displays", arr(displays)}, {"cameras", arr(cameras)}, {"microphones", arr(mics)}, {"systemAudio", system.toJson()}, {"windows", arr(windows)}});
        return kOk;
    }
    auto group = [](const QString &title, const QList<SourceEntry> &l, const QString &none) {
        out(title);
        if (l.isEmpty())
            out(QStringLiteral("  %1").arg(none));
        for (const SourceEntry &e : l)
            out(QStringLiteral("  %1%2").arg(e.name, e.detail.isEmpty() ? QString() : QStringLiteral("  (%1)").arg(e.detail)));
    };
    group(QStringLiteral("Cameras  (--camera NAME)"), cameras, QStringLiteral("none connected"));
    group(QStringLiteral("Microphones  (--mic NAME)"), mics, QStringLiteral("none connected"));
    out(QStringLiteral("System audio  (--system)\n  %1").arg(system.detail.isEmpty() ? system.name : system.detail));
    out(QStringLiteral("Screens and windows  (--display pick)"));
    out(QStringLiteral("  The desktop's screen-sharing window asks which one, the first time you record."));
    for (const SourceEntry &e : displays)
        out(QStringLiteral("  display: %1  (%2)").arg(e.name, e.detail));
    for (const SourceEntry &e : windows)
        out(QStringLiteral("  window:  %1  \"%2\"").arg(e.name, e.detail));
    return kOk;
}

int cmdScene(Library &lib, const Args &a)
{
    QString why;
    Project p;
    if (!projectFor(lib, a, &p, &why))
        return fail(why);
    if (a.positional.value(1) == QLatin1String("set")) {
        SceneOptions opts;
        if (!sceneOptions(a, {"json", "project"}, &opts, &why))
            return fail(why);
        if (opts.isEmpty())
            return fail(QStringLiteral("nothing to change. See the scene options in latch --help"));
        Scene scene = p.scene;
        if (!applySceneOptions(scene, opts, &why))
            return fail(why);
        lib.saveScene(p, scene);
    } else if (a.positional.size() > 1) {
        return fail(QStringLiteral("unknown: latch scene %1").arg(a.positional[1]));
    } else if (!onlyOptions(a, {"json", "project"}, &why)) {
        return fail(why);
    }
    if (a.json())
        printJson(describeScene(p.scene, p.folder));
    else
        QTextStream(stdout) << QStringLiteral("%1 records:\n%2").arg(p.name, sceneText(p.scene, p.folder));
    return kOk;
}

QString statusLine(const QJsonObject &s)
{
    QStringList parts{clock(s.value("seconds").toDouble())};
    for (const QJsonValue &v : s.value("videos").toArray()) {
        const QJsonObject o = v.toObject();
        QString part = QStringLiteral("%1 %2 fps").arg(o.value("source").toString()).arg(o.value("fps").toDouble(), 0, 'f', 0);
        if (o.value("backlogMs").toInt() > 500)
            part += QStringLiteral(" (encoder %1 ms behind)").arg(o.value("backlogMs").toInt());
        parts << part;
    }
    for (const QJsonValue &v : s.value("audios").toArray()) {
        const QJsonObject o = v.toObject();
        parts << QStringLiteral("%1 %2 dB").arg(o.value("source").toString()).arg(o.value("peakDb").toDouble(), 0, 'f', 0);
    }
    if (s.contains("diskHoursLeft"))
        parts << QStringLiteral("%1 h left").arg(s.value("diskHoursLeft").toDouble(), 0, 'f', 1);
    return parts.join(QStringLiteral("  ·  "));
}

int cmdRecord(Library &lib, const Args &a)
{
    QString why;
    SceneOptions opts;
    if (!sceneOptions(a, {"json", "status-json", "seconds", "project", "no-post", "no-activity", "bad"}, &opts, &why))
        return fail(why);
    double seconds = 0;
    if (a.has("seconds")) {
        bool ok = false;
        seconds = a.value("seconds").toDouble(&ok);
        // A value that isn't a number fails, rather than recording until the disk is full.
        if (!ok || seconds <= 0)
            return fail(QStringLiteral("--seconds needs a number of seconds, not \"%1\"").arg(a.value("seconds")));
    }
    Project p;
    if (!projectFor(lib, a, &p, &why))
        return fail(why);
    if (!applySceneOptions(p.scene, opts, &why)) // this take only: the project's scene is not saved
        return fail(why);
    if (p.scene.outputs.isEmpty())
        return fail(QStringLiteral("%1 has nothing to record. Choose sources with: latch scene set --display pick --camera NAME --mic NAME --system").arg(p.name));

    Controller::recover(&lib, p.id);
    Controller controller(&lib);
    bool needsPick = false;
    for (const SceneOutput &o : p.scene.outputs)
        needsPick = needsPick || (o.isScreen() && o.restoreToken.isEmpty());
    if (needsPick)
        err(QStringLiteral("Choose what to record in the desktop's screen-sharing window…"));
    if (!controller.open(p, true, &why))
        return fail(why);
    if (!controller.startTake(&why))
        return fail(why);
    lib.useProject(p);

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::signal(SIGHUP, onSignal);
    const Take take = controller.currentTake();
    const bool tty = isatty(STDERR_FILENO);
    err(QStringLiteral("Recording take %1 of %2%3").arg(take.number).arg(p.name, seconds > 0 ? QString() : QStringLiteral(". Ctrl-C stops.")));

    QEventLoop loop;
    QTimer tick;
    int ticks = 0;
    QObject::connect(&tick, &QTimer::timeout, &loop, [&] {
        const double elapsed = controller.recorder()->elapsed();
        if (g_signal || (seconds > 0 && elapsed >= seconds)) {
            loop.quit();
            return;
        }
        if (++ticks % 10 == 0) {
            const QJsonObject s = controller.status();
            if (a.has("status-json")) {
                QTextStream(stdout) << QString::fromUtf8(QJsonDocument(s).toJson(QJsonDocument::Compact)) << Qt::endl;
            } else if (tty) {
                fprintf(stderr, "\r\033[K%s", qPrintable(statusLine(s)));
                fflush(stderr);
            }
        }
    });
    QObject::connect(&controller, &Controller::sourceFailed, &loop, [&](const QString &name, const QString &message) {
        err(QStringLiteral("\n%1 failed: %2").arg(name, message));
    });
    tick.start(100);
    loop.exec();
    tick.stop();
    if (tty)
        fprintf(stderr, "\r\033[K");

    const QJsonObject report = controller.stopTake(a.has("bad"));
    controller.close();
    const QJsonArray problems = report.value("problems").toArray();
    if (a.json()) {
        printJson(report);
    } else {
        out(QStringLiteral("Take %1: %2, starts at %3").arg(report.value("take").toInt()).arg(clock(report.value("durationSeconds").toDouble()), report.value("startTimecode").toString()));
        out(report.value("folder").toString());
        for (const QJsonValue &v : report.value("files").toArray()) {
            const QJsonObject f = v.toObject();
            QString detail;
            if (f.value("kind").toString() == QLatin1String("video"))
                detail = QStringLiteral("%1×%2, %3 frames at %4 fps, %5").arg(f.value("width").toInt()).arg(f.value("height").toInt()).arg(f.value("frames").toInt())
                             .arg(f.value("fps").toDouble(), 0, 'g', 4).arg(f.value("encoder").toString());
            else
                detail = QStringLiteral("%1 s, peak %2 dB, clock %3 ppm").arg(f.value("seconds").toDouble(), 0, 'f', 2).arg(f.value("peakDb").toDouble(), 0, 'f', 0)
                             .arg(f.value("driftPPM").toDouble(), 0, 'f', 1);
            out(QStringLiteral("  %1 %2 MB  %3").arg(f.value("name").toString(), -18).arg(f.value("bytes").toDouble() / 1e6, 7, 'f', 1).arg(detail));
        }
        for (const QJsonValue &v : problems)
            out(QStringLiteral("  ! %1").arg(v.toString()));
    }
    return problems.isEmpty() ? kOk : kWithProblems;
}

int cmdPreview(Library &lib, const Args &a)
{
    QString why;
    if (!onlyOptions(a, {"out", "project", "json"}, &why))
        return fail(why);
    Project p;
    if (!projectFor(lib, a, &p, &why))
        return fail(why);
    const QString wanted = a.positional.value(1);
    Controller controller(&lib);
    if (!controller.open(p, false, &why))
        return fail(why);
    Scene scene = controller.openedScene();
    const SceneOutput *source = nullptr;
    for (const SceneOutput &o : scene.outputs) {
        if (!o.isVideo() || source)
            continue;
        const bool kindMatch = (wanted == QLatin1String("screen") && o.isScreen()) || (wanted == QLatin1String("camera") && o.kind == QLatin1String("camera"));
        if (wanted.isEmpty() || kindMatch || o.name.compare(wanted, Qt::CaseInsensitive) == 0)
            source = &o;
    }
    if (!source)
        return fail(controller.warnings().isEmpty() ? QStringLiteral("no screen or camera %1in %2's scene").arg(wanted.isEmpty() ? QString() : QStringLiteral("called \"%1\" ").arg(wanted), p.name)
                                                    : controller.warnings().join(QStringLiteral("; ")));
    controller.recorder()->waitReady(8000);
    const QByteArray jpeg = controller.recorder()->previewJpeg(source->key, 0, &why);
    if (jpeg.isEmpty())
        return fail(why);
    const QString path = a.has("out") ? a.value("out") : QDir::current().filePath(source->name + QStringLiteral(".jpg"));
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly) || f.write(jpeg) != jpeg.size())
        return fail(QStringLiteral("can't write %1: %2").arg(path, f.errorString()));
    if (a.json())
        printJson({{"source", source->name}, {"file", QFileInfo(path).absoluteFilePath()}});
    else
        out(QFileInfo(path).absoluteFilePath());
    return kOk;
}

QString takeLine(const Take &t)
{
    const QString mark = t.rating == QLatin1String("good") ? QStringLiteral("✓") : t.rating == QLatin1String("bad") ? QStringLiteral("✗") : QStringLiteral("·");
    QString line = QStringLiteral("%1 %2  %3  %4").arg(mark).arg(t.number, 3).arg(t.started.toString(QStringLiteral("yyyy-MM-dd HH:mm"))).arg(clock(t.duration), 7);
    if (t.status != QLatin1String("complete"))
        line += QStringLiteral("  [%1]").arg(t.status);
    if (t.problems > 0)
        line += QStringLiteral("  ! %1 problem%2").arg(t.problems).arg(t.problems == 1 ? QString() : QStringLiteral("s"));
    if (!t.title.isEmpty())
        line += QStringLiteral("  %1").arg(t.title);
    if (!t.note.isEmpty())
        line += QStringLiteral("  — %1").arg(t.note);
    return line;
}

int cmdTakes(Library &lib, const Args &a)
{
    QString why;
    if (!onlyOptions(a, {"json", "project"}, &why))
        return fail(why);
    Project p;
    if (!projectFor(lib, a, &p, &why))
        return fail(why);
    const QList<Take> takes = lib.takes(p.id);
    if (a.json()) {
        QJsonArray arr;
        for (const Take &t : takes)
            arr << t.summaryJson();
        printJson({{"project", p.name}, {"takes", arr}});
        return kOk;
    }
    if (takes.isEmpty())
        out(QStringLiteral("%1 has no takes yet. Record one with: latch record").arg(p.name));
    for (const Take &t : takes)
        out(takeLine(t));
    return kOk;
}

int cmdTake(Library &lib, const Args &a)
{
    QString why;
    if (!onlyOptions(a, {"json", "project", "note", "yes"}, &why))
        return fail(why);
    Project p;
    if (!projectFor(lib, a, &p, &why))
        return fail(why);
    const QString sub = a.positional.value(1);
    Take t;
    if (a.positional.size() < 3 || !takeFor(lib, p, a.positional[2], &t, &why))
        return fail(why.isEmpty() ? QStringLiteral("which take? latch take %1 N").arg(sub.isEmpty() ? QStringLiteral("show") : sub) : why);
    if (sub == QLatin1String("show")) {
        QJsonObject m = t.manifest();
        if (a.json()) {
            m.insert("folder", t.folder);
            printJson(m);
            return kOk;
        }
        out(takeLine(t));
        out(t.folder);
        out(QStringLiteral("starts at %1").arg(m.value("startTimecode").toString()));
        for (const QJsonValue &v : m.value("files").toArray())
            out(QStringLiteral("  %1").arg(v.toObject().value("name").toString()));
        for (const QJsonValue &v : m.value("markers").toArray())
            out(QStringLiteral("  marker at %1 %2").arg(clock(v.toObject().value("seconds").toDouble()), v.toObject().value("label").toString()));
        for (const QJsonValue &v : m.value("problems").toArray())
            out(QStringLiteral("  ! %1").arg(v.toString()));
        return kOk;
    }
    if (sub == QLatin1String("rate")) {
        const QString rating = a.positional.value(3);
        if (rating != QLatin1String("good") && rating != QLatin1String("bad") && rating != QLatin1String("clear"))
            return fail(QStringLiteral("a rating is good, bad or clear: latch take rate %1 good").arg(t.number));
        if (!lib.rateTake(t, rating, a.value("note"), a.has("note")))
            return fail(QStringLiteral("can't write %1/take.json").arg(t.folder));
        if (a.json())
            printJson(t.summaryJson());
        else
            out(takeLine(t));
        return kOk;
    }
    if (sub == QLatin1String("trash")) {
        if (!a.has("yes")) {
            if (!isatty(STDIN_FILENO))
                return fail(QStringLiteral("add --yes to move take %1 to the Trash without asking").arg(t.number));
            QTextStream(stderr) << QStringLiteral("Move take %1 (%2) to the Trash? [y/N] ").arg(t.number).arg(clock(t.duration)) << Qt::flush;
            const QString answer = QTextStream(stdin).readLine().trimmed().toLower();
            if (answer != QLatin1String("y") && answer != QLatin1String("yes")) {
                out(QStringLiteral("Kept."));
                return kOk;
            }
        }
        if (!lib.trashTake(t, &why))
            return fail(why);
        out(QStringLiteral("Take %1 is in the Trash.").arg(t.number));
        return kOk;
    }
    return fail(QStringLiteral("unknown: latch take %1").arg(sub));
}

int cmdSearch(Library &lib, const Args &a)
{
    QString why;
    if (!onlyOptions(a, {"json", "project", "raw"}, &why))
        return fail(why);
    if (a.positional.size() < 2)
        return fail(QStringLiteral("search for what? latch search WORDS"));
    qint64 only = 0;
    if (a.has("project")) {
        Project p;
        if (!projectFor(lib, a, &p, &why))
            return fail(why);
        only = p.id;
    }
    const QList<Take> hits = lib.search(a.positional.mid(1).join(QLatin1Char(' ')), only, a.has("raw"), &why);
    if (!why.isEmpty())
        return fail(why);
    if (a.json()) {
        QJsonArray arr;
        for (const Take &t : hits) {
            QJsonObject o = t.summaryJson();
            o.insert("project", lib.project(t.projectId).name);
            arr << o;
        }
        printJson({{"takes", arr}});
        return kOk;
    }
    if (hits.isEmpty())
        out(QStringLiteral("Nothing found. Only takes with a transcript.txt can be searched."));
    for (const Take &t : hits)
        out(QStringLiteral("%1  %2").arg(lib.project(t.projectId).name, takeLine(t)));
    return kOk;
}

int cmdDoctor(const Args &a)
{
    Recorder::initGStreamer();
    QJsonArray checks;
    bool allOk = true;
    auto check = [&](const QString &what, bool ok, const QString &detail, bool needed = true) {
        checks << QJsonObject{{"check", what}, {"ok", ok}, {"detail", detail}, {"needed", needed}};
        if (!ok && needed)
            allOk = false;
        if (!a.json())
            out(QStringLiteral("%1 %2: %3").arg(ok ? QStringLiteral("✓") : needed ? QStringLiteral("✗") : QStringLiteral("·"), what, detail));
    };
    QString why;
    const bool portal = ScreenShare::available(&why);
    check(QStringLiteral("Screens"), portal, portal ? QStringLiteral("the desktop's screen-sharing portal answers") : why);
    const QList<SourceEntry> cams = SourceCatalog::cameras();
    QStringList names;
    for (const SourceEntry &e : cams)
        names << e.name;
    check(QStringLiteral("Cameras"), !cams.isEmpty(), cams.isEmpty() ? QStringLiteral("none connected") : names.join(QStringLiteral(", ")), false);
    const QList<SourceEntry> mics = SourceCatalog::microphones();
    names.clear();
    for (const SourceEntry &e : mics)
        names << e.name;
    check(QStringLiteral("Microphones"), !mics.isEmpty(), mics.isEmpty() ? QStringLiteral("none found: is PipeWire (with pipewire-pulse) or PulseAudio running?") : names.join(QStringLiteral(", ")), false);
    for (const char *codec : {"hevc", "h264", "proresProxy"}) {
        const QString enc = Recorder::encoderFor(QLatin1String(codec));
        const bool needed = QLatin1String(codec) == QLatin1String("hevc");
        const bool software = enc.startsWith(QLatin1String("x26")) || enc == QLatin1String("openh264enc");
        check(QStringLiteral("%1 encoder").arg(QLatin1String(codec)), !enc.isEmpty(),
              enc.isEmpty() ? QStringLiteral("none (install gst-plugins-bad for NVIDIA, gst-plugin-va for Intel and AMD, or gst-plugins-ugly and gst-libav for software)")
                            : software ? QStringLiteral("%1 (software: fine for one 1080p source, slow for more)").arg(enc) : enc,
              needed);
    }
    const bool ffmpeg = !QStandardPaths::findExecutable(QStringLiteral("ffmpeg")).isEmpty();
    check(QStringLiteral("ffmpeg"), ffmpeg, ffmpeg ? QStringLiteral("found (used to tidy takes cut off by a crash)") : QStringLiteral("not installed: takes cut off by a crash stay as fragmented movies"), false);
    if (a.json())
        printJson({{"ok", allOk}, {"checks", checks}});
    return allOk ? kOk : kFailed;
}

int cmdSkill(const Args &a)
{
    QFile f(QStringLiteral(":/skill.md"));
    if (!f.open(QIODevice::ReadOnly))
        return fail(QStringLiteral("the skill text is missing from this build"));
    const QByteArray text = f.readAll();
    if (a.positional.value(1) != QLatin1String("install")) {
        QTextStream(stdout) << QString::fromUtf8(text);
        return kOk;
    }
    const QString root = a.positional.value(2, QDir::homePath() + QStringLiteral("/.claude/skills"));
    const QString dir = root + QStringLiteral("/latch-cam");
    if (!QDir().mkpath(dir))
        return fail(QStringLiteral("can't make %1").arg(dir));
    QFile outFile(dir + QStringLiteral("/SKILL.md"));
    if (!outFile.open(QIODevice::WriteOnly) || outFile.write(text) != text.size())
        return fail(QStringLiteral("can't write %1").arg(outFile.fileName()));
    out(QStringLiteral("Installed %1").arg(outFile.fileName()));
    return kOk;
}

} // namespace

int main(int argc, char **argv)
{
    Q_INIT_RESOURCE(core); // resources in a static library are dropped by the linker unless something names them
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("latch-cam"));
    QCoreApplication::setApplicationVersion(QStringLiteral(LATCH_VERSION));

    Args args;
    QString why;
    if (!parse(app.arguments().mid(1), &args, &why))
        return fail(why);
    const QString cmd = args.positional.value(0);
    if (args.has("version")) {
        out(QStringLiteral("latch %1 (Linux)").arg(QStringLiteral(LATCH_VERSION)));
        return kOk;
    }
    if (cmd.isEmpty() || cmd == QLatin1String("help") || args.has("help")) {
        QTextStream(stdout) << helpText();
        return kOk;
    }
    if (cmd == QLatin1String("sources"))
        return cmdSources(args);
    if (cmd == QLatin1String("doctor") || cmd == QLatin1String("permissions"))
        return cmdDoctor(args);
    if (cmd == QLatin1String("skill"))
        return cmdSkill(args);

    Library lib;
    if (!lib.open(&why))
        return fail(why);
    if (cmd == QLatin1String("project"))
        return cmdProject(lib, args);
    if (cmd == QLatin1String("scene"))
        return cmdScene(lib, args);
    if (cmd == QLatin1String("record"))
        return cmdRecord(lib, args);
    if (cmd == QLatin1String("preview"))
        return cmdPreview(lib, args);
    if (cmd == QLatin1String("takes"))
        return cmdTakes(lib, args);
    if (cmd == QLatin1String("take"))
        return cmdTake(lib, args);
    if (cmd == QLatin1String("search"))
        return cmdSearch(lib, args);
    if (cmd == QLatin1String("rescan")) {
        Project p;
        if (!projectFor(lib, args, &p, &why))
            return fail(why);
        const QStringList skipped = lib.rescan(p);
        if (args.json())
            printJson({{"takes", lib.takes(p.id).size()}, {"skipped", QJsonArray::fromStringList(skipped)}});
        else {
            out(QStringLiteral("%1 has %2 takes.").arg(p.name).arg(lib.takes(p.id).size()));
            for (const QString &s : skipped)
                out(QStringLiteral("  skipped %1").arg(s));
        }
        return kOk;
    }
    if (cmd == QLatin1String("recover")) {
        const QJsonArray done = Controller::recover(&lib);
        if (args.json())
            printJson({{"recovered", done}});
        else if (done.isEmpty())
            out(QStringLiteral("No takes were cut off."));
        for (const QJsonValue &v : done) {
            const QJsonObject o = v.toObject();
            if (!args.json())
                out(QStringLiteral("%1 take %2: %3").arg(o.value("project").toString()).arg(o.value("take").toInt())
                        .arg(o.value("recovered").toBool() ? QStringLiteral("saved %1").arg(clock(o.value("durationSeconds").toDouble())) : QStringLiteral("nothing could be saved")));
        }
        return kOk;
    }
    if (cmd == QLatin1String("config")) {
        if (args.positional.value(1) == QLatin1String("projects-folder") && args.positional.size() > 2) {
            const QString path = QFileInfo(args.positional[2]).absoluteFilePath();
            if (!QDir().mkpath(path))
                return fail(QStringLiteral("can't make %1").arg(path));
            lib.setSetting(QStringLiteral("projectsFolder"), path);
        } else if (args.positional.size() > 1) {
            return fail(QStringLiteral("unknown: latch config %1").arg(args.positional.mid(1).join(QLatin1Char(' '))));
        }
        if (args.json())
            printJson({{"projectsFolder", lib.projectsFolder()}, {"library", Library::home()}});
        else
            out(QStringLiteral("projects-folder  %1\nlibrary          %2").arg(lib.projectsFolder(), Library::home()));
        return kOk;
    }
    if (cmd == QLatin1String("mcp")) {
        McpServer server(&lib);
        QObject::connect(&server, &McpServer::finished, &app, &QCoreApplication::quit);
        server.start();
        return app.exec();
    }
    return fail(QStringLiteral("unknown command \"%1\" (see latch --help)").arg(cmd));
}
