#include "mcp.h"

#include "sceneedit.h"
#include "sources.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSocketNotifier>
#include <cstdio>
#include <unistd.h>

namespace {
QJsonObject schema(const QJsonObject &properties, const QStringList &required = {})
{
    QJsonObject s{{"type", "object"}, {"properties", properties}};
    if (!required.isEmpty())
        s.insert("required", QJsonArray::fromStringList(required));
    return s;
}
QJsonObject str(const char *description) { return {{"type", "string"}, {"description", description}}; }
QJsonObject num(const char *description) { return {{"type", "number"}, {"description", description}}; }
QJsonObject flag(const char *description) { return {{"type", "boolean"}, {"description", description}}; }
QJsonObject strings(const char *description) { return {{"type", "array"}, {"items", QJsonObject{{"type", "string"}}}, {"description", description}}; }
QJsonObject tool(const char *name, const char *description, const QJsonObject &properties = {}, const QStringList &required = {})
{
    return {{"name", name}, {"description", description}, {"inputSchema", schema(properties, required)}};
}
const char *kProject = "A project's name, or the start of it. Without one, the current project.";
const char *kTake = "The take's number.";
}

QJsonArray McpServer::tools()
{
    const QJsonObject project = str(kProject), take = num(kTake);
    return {
        tool("list_sources", "Lists connected cameras, microphones and system audio with the names to use in update_scene, and the displays and open windows the desktop can share."),
        tool("list_projects", "Lists projects (most recently used first) with their scenes and take counts."),
        tool("create_project", "Creates a project folder (default ~/Videos/Latch Cam/NAME) and makes it current. It starts with the current project's scene. A folder that already holds a project is added back with its own scene and takes instead.",
             {{"name", str("The project's name; also its folder's name.")}, {"folder", str("Put the project in this folder instead.")}}, {"name"}),
        tool("switch_project", "Makes a project current. Accepts a unique start or part of the name.", {{"name", str("The project's name.")}}, {"name"}),
        tool("get_scene", "The project's sources and encoding settings, and the estimated size of 10 minutes of recording next to the free disk space.", {{"project", project}}),
        tool("update_scene",
             "Chooses what the project records. Only the settings given change. Screens can't be chosen by name on Linux: `displays` is how many "
             "screens or windows to record, and the desktop's own screen-sharing window asks the person which, the first time a take or preview needs them. Not while recording.",
             {{"project", project},
              {"displays", num("How many screens or windows to record. 0 for none.")},
              {"repick", flag("Forget the chosen screens so the desktop asks again.")},
              {"cameras", strings("Camera names (a unique part is enough). An empty list for none.")},
              {"mics", strings("Microphone names. An empty list for none.")},
              {"system", flag("Record what the computer plays.")},
              {"area", str("Record part of the first screen: WxH+X+Y in its pixels, NAME@WxH+X+Y for another screen, or none.")},
              {"audio_in", QJsonObject{{"type", "object"}, {"description", "Which audio each movie carries: {\"SCREEN\": [\"MIC\"], \"TALKING HEAD\": []}. \"all\" for every source."}}},
              {"screen_fps", num("30 or 60.")},
              {"screen_long_edge", num("Longest side of screen movies in pixels.")},
              {"screen_size", str("native or auto.")},
              {"screen_codec", str("hevc, h264, proresProxy or proresLT.")},
              {"camera_codec", str("hevc, h264, proresProxy or proresLT.")},
              {"screen_mbps", num("Megabits a second for screens; 0 chooses from the size.")},
              {"camera_mbps", num("Megabits a second for cameras; 0 is 45.")},
              {"screen_10bit", flag("10-bit color for screens.")},
              {"screen_name", str("File name of the first screen.")},
              {"camera_name", str("File name of the first camera.")},
              {"mic_name", str("File name of the first mic.")}}),
        tool("start_recording", "Starts a take in the project. Every source goes to its own file; all start at the same instant. Set max_seconds so it stops by itself if you forget.",
             {{"project", project}, {"max_seconds", num("Stop by itself after this many seconds.")}}),
        tool("stop_recording", "Stops the take, finishes every file and returns the report (durations, drift, problems).", {{"bad", flag("Rate the take bad straight away.")}}),
        tool("add_marker", "Flags the current moment of the running take (e.g. \"retake from here\"). Saved in take.json.", {{"label", str("What the marker is for.")}}),
        tool("get_status", "Whether a take is running, and the live health of each source: frame rate, encoder backlog, audio peaks, measured clock drift, disk time left."),
        tool("list_takes", "Takes in a project with number, time, duration, rating, note and problem count.",
             {{"project", project}, {"rating", str("Only good, bad or unrated takes.")}}),
        tool("get_take", "A take's full manifest: files, sources, start timecode, health report and problems.", {{"project", project}, {"take", take}}, {"take"}),
        tool("rate_take", "Marks a take good or bad (or clear), with an optional note. Stored in take.json too.",
             {{"project", project}, {"take", take}, {"rating", str("good, bad or clear.")}, {"note", str("A note, such as \"use this intro\".")}}, {"take", "rating"}),
        tool("trash_take", "Moves a take's folder to the Trash (recoverable) and removes it from the list. Only when the user asked to delete this take: confirm the take number with them first, then pass confirm: true.",
             {{"project", project}, {"take", take}, {"confirm", flag("Must be true.")}}, {"take", "confirm"}),
        tool("rescan_project", "Rebuilds the project's take list from the take.json files on disk (after moving, renaming or copying folders by hand). `skipped` lists folders that were left out and why.", {{"project", project}}),
        tool("get_transcript", "A take's transcript text and title, when it has been transcribed; with words=true also word-level timings (seconds from take start).",
             {{"project", project}, {"take", take}, {"words", flag("Include the time of every word.")}}, {"take"}),
        tool("search_transcripts", "Full-text search over what was said in every take: takes containing all the words; \"exact phrase\" and prefix* work.",
             {{"query", str("The words to find.")}, {"project", str("Only this project. Without one, every project.")}}, {"query"}),
        tool("get_preview_frame", "A picture of what a screen or camera sees now, to check the framing. Opens the project's sources if they are not open.",
             {{"project", project}, {"source", str("The source's file name without extension (SCREEN, TALKING HEAD…). Without one, the first video source.")}}),
        tool("recover_takes", "Finishes takes interrupted by a crash or power loss (runs automatically at startup). Returns the takes that were recovered."),
    };
}

McpServer::McpServer(Library *library, QObject *parent) : QObject(parent), m_library(library), m_controller(library)
{
    m_autoStop.setSingleShot(true);
    connect(&m_autoStop, &QTimer::timeout, this, [this] {
        if (m_controller.isRecording())
            m_controller.stopTake();
    });
}

void McpServer::start()
{
    Controller::recover(m_library);
    m_notifier = new QSocketNotifier(STDIN_FILENO, QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, &McpServer::readInput);
}

void McpServer::readInput()
{
    char chunk[65536];
    const ssize_t n = ::read(STDIN_FILENO, chunk, sizeof chunk);
    if (n <= 0) {
        m_notifier->setEnabled(false);
        m_controller.close(); // a take in progress is finished properly, not abandoned
        emit finished();
        return;
    }
    m_buffer.append(chunk, n);
    for (int nl; (nl = m_buffer.indexOf('\n')) >= 0;) {
        const QByteArray line = m_buffer.left(nl).trimmed();
        m_buffer.remove(0, nl + 1);
        if (line.isEmpty())
            continue;
        QJsonParseError err;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &err);
        QJsonObject reply;
        if (err.error != QJsonParseError::NoError || !doc.isObject())
            reply = QJsonObject{{"jsonrpc", "2.0"}, {"id", QJsonValue()}, {"error", QJsonObject{{"code", -32700}, {"message", "that was not JSON"}}}};
        else
            reply = handle(doc.object());
        if (!reply.isEmpty()) {
            const QByteArray out = QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n';
            fwrite(out.constData(), 1, size_t(out.size()), stdout);
            fflush(stdout);
        }
    }
}

QJsonObject McpServer::handle(const QJsonObject &request)
{
    const QString method = request.value("method").toString();
    const QJsonValue id = request.value("id");
    if (!request.contains("id"))
        return {}; // a notification: nothing to answer
    auto result = [&](const QJsonObject &r) { return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"result", r}}; };
    if (method == QLatin1String("initialize")) {
        const QString wanted = request.value("params").toObject().value("protocolVersion").toString();
        return result({{"protocolVersion", wanted.isEmpty() ? QStringLiteral("2025-06-18") : wanted},
                       {"capabilities", QJsonObject{{"tools", QJsonObject()}}},
                       {"serverInfo", QJsonObject{{"name", "latch-cam"}, {"version", LATCH_VERSION}}},
                       {"instructions", "Latch Cam records screens, cameras, mics and system audio to separate, synced files. Typical flow: list_sources, "
                                        "update_scene, start_recording (with max_seconds), stop_recording, then list_takes / rate_take."}});
    }
    if (method == QLatin1String("ping"))
        return result({});
    if (method == QLatin1String("tools/list"))
        return result({{"tools", tools()}});
    if (method == QLatin1String("tools/call")) {
        const QJsonObject params = request.value("params").toObject();
        bool isError = false;
        QJsonArray extra;
        const QJsonObject out = callTool(params.value("name").toString(), params.value("arguments").toObject(), &isError, &extra);
        QJsonArray content{QJsonObject{{"type", "text"}, {"text", isError ? out.value("error").toString()
                                                                         : QString::fromUtf8(QJsonDocument(out).toJson(QJsonDocument::Indented))}}};
        for (const QJsonValue &v : extra)
            content << v;
        QJsonObject r{{"content", content}};
        if (isError)
            r.insert("isError", true);
        return result(r);
    }
    return QJsonObject{{"jsonrpc", "2.0"}, {"id", id}, {"error", QJsonObject{{"code", -32601}, {"message", QStringLiteral("unknown method %1").arg(method)}}}};
}

bool McpServer::projectFor(const QJsonObject &args, Project *project, QString *error)
{
    const QString name = args.value("project").toString();
    *project = name.isEmpty() ? m_library->currentProject() : m_library->findProject(name, error);
    if (!project->valid() && name.isEmpty())
        *error = QStringLiteral("there are no projects yet: make one with create_project");
    return project->valid();
}

bool McpServer::takeFor(const QJsonObject &args, const Project &project, Take *take, QString *error)
{
    const int number = args.value("take").toInt();
    *take = m_library->take(project.id, number);
    if (!take->valid())
        *error = QStringLiteral("%1 has no take %2").arg(project.name).arg(number);
    return take->valid();
}

bool McpServer::ensureOpen(const Project &project, QString *error)
{
    if (m_controller.isOpen() && m_controller.project().id == project.id)
        return true;
    if (m_controller.isRecording()) {
        *error = QStringLiteral("a take is being recorded in %1: stop it first").arg(m_controller.project().name);
        return false;
    }
    return m_controller.open(project, true, error);
}

QJsonObject McpServer::callTool(const QString &name, const QJsonObject &args, bool *isError, QJsonArray *extra)
{
    QString why;
    auto fail = [&](const QString &message) {
        *isError = true;
        return QJsonObject{{"error", message}};
    };
    Project project;
    Take take;

    if (name == QLatin1String("list_sources")) {
        QJsonObject out;
        auto group = [](const QList<SourceEntry> &list) {
            QJsonArray a;
            for (const SourceEntry &e : list)
                a << e.toJson();
            return a;
        };
        out.insert("cameras", group(SourceCatalog::cameras()));
        out.insert("microphones", group(SourceCatalog::microphones()));
        out.insert("systemAudio", SourceCatalog::systemAudio().toJson());
        out.insert("displays", group(SourceCatalog::displays()));
        out.insert("windows", group(SourceCatalog::windows()));
        out.insert("note", "Displays and windows are listed for reference. The desktop's screen-sharing window chooses which is recorded: set `displays` to a count in update_scene.");
        return out;
    }
    if (name == QLatin1String("list_projects")) {
        QJsonArray a;
        bool first = true;
        for (const Project &p : m_library->projects()) {
            a << QJsonObject{{"name", p.name}, {"folder", p.folder}, {"current", first}, {"takes", m_library->takes(p.id).size()},
                             {"scene", describeScene(p.scene, p.folder).value("outputs")}};
            first = false;
        }
        return {{"projects", a}};
    }
    if (name == QLatin1String("create_project")) {
        if (m_controller.isRecording())
            return fail(QStringLiteral("a take is being recorded: stop it first"));
        project = m_library->createProject(args.value("name").toString(), args.value("folder").toString(), &why);
        if (!project.valid())
            return fail(why);
        m_library->useProject(project);
        m_controller.close();
        return {{"name", project.name}, {"folder", project.folder}};
    }
    if (name == QLatin1String("switch_project")) {
        if (m_controller.isRecording())
            return fail(QStringLiteral("a take is being recorded: stop it first"));
        project = m_library->findProject(args.value("name").toString(), &why);
        if (!project.valid())
            return fail(why);
        m_library->useProject(project);
        m_controller.close();
        return {{"name", project.name}, {"folder", project.folder}};
    }
    if (name == QLatin1String("recover_takes"))
        return {{"recovered", Controller::recover(m_library)}};
    if (name == QLatin1String("get_status")) {
        QJsonObject s = m_controller.status();
        if (!m_controller.isOpen())
            s.insert("project", m_library->currentProject().name);
        return s;
    }
    if (name == QLatin1String("stop_recording")) {
        if (!m_controller.isRecording())
            return fail(QStringLiteral("no take is being recorded"));
        m_autoStop.stop();
        return m_controller.stopTake(args.value("bad").toBool());
    }
    if (name == QLatin1String("add_marker")) {
        double at = 0;
        if (!m_controller.addMarker(args.value("label").toString(), &at))
            return fail(QStringLiteral("no take is being recorded"));
        return {{"seconds", at}};
    }
    if (name == QLatin1String("search_transcripts")) {
        qint64 only = 0;
        if (!args.value("project").toString().isEmpty()) {
            if (!projectFor(args, &project, &why))
                return fail(why);
            only = project.id;
        }
        QJsonArray hits;
        const QList<Take> found = m_library->search(args.value("query").toString(), only, false, &why);
        if (!why.isEmpty())
            return fail(why);
        for (const Take &t : found) {
            QJsonObject o = t.summaryJson();
            o.insert("project", m_library->project(t.projectId).name);
            hits << o;
        }
        return {{"takes", hits}};
    }

    // Everything below works on one project.
    if (!projectFor(args, &project, &why))
        return fail(why);

    if (name == QLatin1String("get_scene"))
        return describeScene(project.scene, project.folder);
    if (name == QLatin1String("update_scene")) {
        if (m_controller.isRecording())
            return fail(QStringLiteral("the scene can't change while a take is being recorded"));
        SceneOptions options;
        if (!sceneOptionsFromJson(args, &options, &why))
            return fail(why);
        Scene scene = project.scene;
        if (!applySceneOptions(scene, options, &why))
            return fail(why);
        m_library->saveScene(project, scene);
        m_controller.close(); // reopened with the new sources when they are next needed
        return describeScene(scene, project.folder);
    }
    if (name == QLatin1String("start_recording")) {
        if (m_controller.isRecording())
            return fail(QStringLiteral("a take is already being recorded"));
        if (project.scene.outputs.isEmpty())
            return fail(QStringLiteral("%1 has nothing to record: choose sources with update_scene").arg(project.name));
        if (!ensureOpen(project, &why) || !m_controller.startTake(&why))
            return fail(why);
        m_library->useProject(project);
        const double max = args.value("max_seconds").toDouble();
        if (max > 0)
            m_autoStop.start(int(max * 1000));
        const Take t = m_controller.currentTake();
        QJsonObject out{{"take", t.number}, {"folder", t.folder}, {"project", project.name}};
        if (max > 0)
            out.insert("stopsAfterSeconds", max);
        return out;
    }
    if (name == QLatin1String("get_preview_frame")) {
        if (!ensureOpen(project, &why))
            return fail(why);
        Scene scene = m_controller.openedScene();
        const QString wanted = args.value("source").toString();
        SceneOutput *source = nullptr;
        for (SceneOutput &o : scene.outputs)
            if (o.isVideo() && !source && (wanted.isEmpty() || o.name.compare(wanted, Qt::CaseInsensitive) == 0))
                source = &o;
        if (!source)
            return fail(wanted.isEmpty() ? QStringLiteral("%1 records no screen or camera").arg(project.name) : QStringLiteral("no screen or camera called \"%1\"").arg(wanted));
        m_controller.recorder()->waitReady(8000);
        const QByteArray jpeg = m_controller.recorder()->previewJpeg(source->key, 720, &why);
        if (jpeg.isEmpty())
            return fail(why);
        extra->append(QJsonObject{{"type", "image"}, {"mimeType", "image/jpeg"}, {"data", QString::fromLatin1(jpeg.toBase64())}});
        const QSize size = m_controller.recorder()->videoSize(source->key);
        return {{"source", source->name}, {"width", size.width()}, {"height", size.height()}};
    }
    if (name == QLatin1String("list_takes")) {
        QJsonArray a;
        for (const Take &t : m_library->takes(project.id, args.value("rating").toString()))
            a << t.summaryJson();
        return {{"project", project.name}, {"takes", a}};
    }
    if (name == QLatin1String("rescan_project"))
        return {{"takes", m_library->takes(project.id).size()}, {"skipped", QJsonArray::fromStringList(m_library->rescan(project))}};

    if (!takeFor(args, project, &take, &why))
        return fail(why);

    if (name == QLatin1String("get_take")) {
        QJsonObject m = take.manifest();
        m.insert("folder", take.folder);
        if (!take.title.isEmpty())
            m.insert("title", take.title);
        return m;
    }
    if (name == QLatin1String("rate_take")) {
        const QString rating = args.value("rating").toString();
        if (rating != QLatin1String("good") && rating != QLatin1String("bad") && rating != QLatin1String("clear"))
            return fail(QStringLiteral("a rating is good, bad or clear"));
        if (!m_library->rateTake(take, rating, args.value("note").toString(), args.contains("note")))
            return fail(QStringLiteral("can't write take %1's take.json").arg(take.number));
        return take.summaryJson();
    }
    if (name == QLatin1String("trash_take")) {
        if (!args.value("confirm").toBool())
            return fail(QStringLiteral("ask the person first, then pass confirm: true"));
        if (m_controller.isRecording() && m_controller.currentTake().id == take.id)
            return fail(QStringLiteral("that take is still being recorded"));
        if (!m_library->trashTake(take, &why))
            return fail(why);
        return {{"trashed", take.number}};
    }
    if (name == QLatin1String("get_transcript")) {
        QFile text(take.folder + QStringLiteral("/transcript.txt"));
        if (!text.open(QIODevice::ReadOnly))
            return fail(QStringLiteral("take %1 has no transcript yet").arg(take.number));
        QJsonObject out{{"take", take.number}, {"title", take.title}, {"text", QString::fromUtf8(text.readAll())}};
        if (args.value("words").toBool())
            out.insert("words", readJsonFile(take.folder + QStringLiteral("/transcript.json")).value("words"));
        return out;
    }
    return fail(QStringLiteral("unknown tool %1").arg(name));
}
