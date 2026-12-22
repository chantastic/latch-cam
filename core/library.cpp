#include "library.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSqlError>
#include <QSqlQuery>
#include <QStandardPaths>
#include <QUuid>
#include <cmath>

// ---- JSON files -------------------------------------------------------------------------------------------------

bool writeJsonFile(const QString &path, const QJsonObject &o)
{
    // Written beside the file and renamed over it, so a crash mid-write never leaves half a file.
    QSaveFile f(path);
    f.setDirectWriteFallback(false);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(QJsonDocument(o).toJson(QJsonDocument::Indented));
    return f.commit();
}

QJsonObject readJsonFile(const QString &path, bool *ok)
{
    QFile f(path);
    if (ok)
        *ok = false;
    if (!f.open(QIODevice::ReadOnly))
        return {};
    QJsonParseError err;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject())
        return {};
    if (ok)
        *ok = true;
    return doc.object();
}

// ---- scenes -----------------------------------------------------------------------------------------------------

QJsonObject SceneOutput::toJson() const
{
    QJsonObject o{{"key", key}, {"kind", kind}, {"name", name},
                  {"source", QJsonObject{{"kind", kind}, {"id", sourceId}, {"name", sourceName}, {"detail", detail}}}};
    if (isVideo()) {
        o.insert("codec", codec);
        o.insert("bitrate", mbps);
        o.insert("fps", fps);
        o.insert("maxLongEdge", maxLongEdge);
        o.insert("tenBit", tenBit);
        if (!audioAll)
            o.insert("audio", QJsonArray::fromStringList(audio));
        if (!area.isEmpty())
            o.insert("area", QJsonObject{{"x", area.x()}, {"y", area.y()}, {"width", area.width()}, {"height", area.height()}});
        if (!restoreToken.isEmpty())
            o.insert("restoreToken", restoreToken);
    }
    return o;
}

SceneOutput SceneOutput::fromJson(const QJsonObject &o)
{
    SceneOutput s;
    s.key = o.value("key").toString();
    s.kind = o.value("kind").toString();
    s.name = o.value("name").toString();
    const QJsonObject src = o.value("source").toObject();
    s.sourceId = src.value("id").toString();
    s.sourceName = src.value("name").toString();
    s.detail = src.value("detail").toString();
    s.codec = o.value("codec").toString(QStringLiteral("hevc"));
    s.mbps = o.value("bitrate").toInt(0);
    s.fps = o.value("fps").toInt(30);
    s.maxLongEdge = o.value("maxLongEdge").toInt(3840);
    s.tenBit = o.value("tenBit").toBool(false);
    s.audioAll = !o.contains("audio");
    for (const QJsonValue &v : o.value("audio").toArray())
        s.audio << v.toString();
    const QJsonObject a = o.value("area").toObject();
    if (!a.isEmpty())
        s.area = QRect(a.value("x").toInt(), a.value("y").toInt(), a.value("width").toInt(), a.value("height").toInt());
    s.restoreToken = o.value("restoreToken").toString();
    return s;
}

QJsonObject Scene::toJson() const
{
    QJsonArray a;
    for (const SceneOutput &o : outputs)
        a << o.toJson();
    return {{"outputs", a}};
}

Scene Scene::fromJson(const QJsonObject &o)
{
    Scene s;
    for (const QJsonValue &v : o.value("outputs").toArray())
        s.outputs << SceneOutput::fromJson(v.toObject());
    return s;
}

SceneOutput *Scene::find(const QString &nameOrKey)
{
    for (SceneOutput &o : outputs)
        if (o.key == nameOrKey || o.name.compare(nameOrKey, Qt::CaseInsensitive) == 0)
            return &o;
    return nullptr;
}

QString Scene::freeName(const QString &kind) const
{
    QString first, later;
    if (kind == QLatin1String("display")) {
        first = later = QStringLiteral("SCREEN");
    } else if (kind == QLatin1String("window")) {
        first = later = QStringLiteral("WINDOW");
    } else if (kind == QLatin1String("camera")) {
        first = QStringLiteral("TALKING HEAD");
        later = QStringLiteral("CAMERA");
    } else if (kind == QLatin1String("microphone")) {
        first = later = QStringLiteral("MIC");
    } else if (kind == QLatin1String("systemAudio")) {
        first = later = QStringLiteral("SYSTEM");
    } else {
        first = later = QStringLiteral("TEST");
    }
    auto taken = [this](const QString &n) {
        for (const SceneOutput &o : outputs)
            if (o.name.compare(n, Qt::CaseInsensitive) == 0)
                return true;
        return false;
    };
    int ofKind = 0;
    for (const SceneOutput &o : outputs)
        if (o.kind == kind)
            ++ofKind;
    if (ofKind == 0 && !taken(first))
        return first;
    for (int n = std::max(2, ofKind + 1);; ++n) {
        const QString candidate = QStringLiteral("%1 %2").arg(later).arg(n);
        if (!taken(candidate))
            return candidate;
    }
}

QString Scene::freeKey() const { return QUuid::createUuid().toString(QUuid::WithoutBraces).left(8); }

QStringList Scene::audioNames() const
{
    QStringList names;
    for (const SceneOutput &o : outputs)
        if (o.isAudio())
            names << o.name;
    return names;
}

QStringList Scene::audioFor(const SceneOutput &video) const
{
    const QStringList all = audioNames();
    if (video.audioAll)
        return all;
    QStringList kept;
    for (const QString &n : all)
        if (video.audio.contains(n, Qt::CaseInsensitive))
            kept << n;
    return kept;
}

int Scene::defaultMbps(const SceneOutput &o, int width, int height)
{
    if (o.mbps > 0)
        return o.mbps;
    const bool prores = o.codec.startsWith(QLatin1String("prores"));
    const double megapixels = double(width) * height / 1e6 * (o.fps > 30 ? 1.5 : 1.0);
    if (prores)
        return std::max(20, int(megapixels * (o.codec == QLatin1String("proresLT") ? 50 : 22)));
    if (o.kind == QLatin1String("camera"))
        return 45;
    // Screens are mostly still, so they need far fewer bits than a camera: about 30 Mb/s at 3840 × 2160.
    const double scale = o.codec == QLatin1String("h264") ? 1.5 : 1.0;
    return std::clamp(int(std::lround(megapixels * 3.6 * scale)), 6, 60);
}

double Scene::estimatedBytesPerSecond() const
{
    double bits = 0;
    for (const SceneOutput &o : outputs) {
        if (o.isVideo()) {
            const int w = o.area.isEmpty() ? std::min(3840, o.maxLongEdge > 0 ? o.maxLongEdge : 3840) : o.area.width();
            const int h = o.area.isEmpty() ? w * 9 / 16 : o.area.height();
            bits += defaultMbps(o, o.kind == QLatin1String("camera") ? 1920 : w, o.kind == QLatin1String("camera") ? 1080 : h) * 1e6;
            bits += audioFor(o).size() * 48000.0 * 24 * 2;
        } else {
            bits += 48000.0 * 24 * 2;
        }
    }
    return bits / 8;
}

// ---- takes ------------------------------------------------------------------------------------------------------

QJsonObject Take::manifest() const { return readJsonFile(folder + QStringLiteral("/take.json")); }

QJsonObject Take::summaryJson() const
{
    QJsonObject o{{"number", number}, {"folder", folder}, {"started", started.toString(Qt::ISODate)}, {"durationSeconds", duration},
                  {"status", status}, {"problems", problems}};
    if (!rating.isEmpty())
        o.insert("rating", rating);
    if (!note.isEmpty())
        o.insert("note", note);
    if (!title.isEmpty())
        o.insert("title", title);
    o.insert("transcribed", hasTranscript);
    return o;
}

// ---- the library ------------------------------------------------------------------------------------------------

Library::Library() : m_connection(QStringLiteral("latch-") + QUuid::createUuid().toString(QUuid::WithoutBraces)) {}

Library::~Library()
{
    if (m_db.isOpen())
        m_db.close();
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connection);
}

QString Library::home()
{
    const QString env = qEnvironmentVariable("LATCH_HOME");
    if (!env.isEmpty())
        return env;
    return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) + QStringLiteral("/latch-cam");
}

QString Library::projectsFolder() const
{
    const QString fallback = qEnvironmentVariableIsSet("LATCH_HOME")
        ? home() + QStringLiteral("/projects")
        : QStandardPaths::writableLocation(QStandardPaths::MoviesLocation) + QStringLiteral("/Latch Cam");
    return setting(QStringLiteral("projectsFolder"), fallback);
}

bool Library::open(QString *error)
{
    QDir().mkpath(home());
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connection);
    m_db.setDatabaseName(home() + QStringLiteral("/library.db"));
    m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=3000"));
    if (!m_db.open()) {
        if (error)
            *error = QStringLiteral("can't open the library: %1").arg(m_db.lastError().text());
        return false;
    }
    QSqlQuery q(m_db);
    q.exec(QStringLiteral("PRAGMA journal_mode = WAL"));
    q.exec(QStringLiteral("PRAGMA foreign_keys = ON"));
    return migrate(error);
}

bool Library::migrate(QString *error)
{
    const QStringList steps = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS projects (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE COLLATE NOCASE, "
                       "folder TEXT NOT NULL UNIQUE, scene TEXT NOT NULL, created REAL NOT NULL, last_used REAL);"
                       "CREATE TABLE IF NOT EXISTS takes (id INTEGER PRIMARY KEY, project_id INTEGER NOT NULL REFERENCES projects(id) ON DELETE CASCADE, "
                       "number INTEGER NOT NULL, folder TEXT NOT NULL UNIQUE, started REAL, duration REAL, status TEXT NOT NULL, rating TEXT, note TEXT, "
                       "problems INTEGER NOT NULL DEFAULT 0, files TEXT NOT NULL DEFAULT '[]', UNIQUE(project_id, number));"
                       "CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS transcripts (take_id INTEGER PRIMARY KEY REFERENCES takes(id) ON DELETE CASCADE, "
                       "provider TEXT, language TEXT, text TEXT NOT NULL, summary TEXT, updated REAL);"
                       "CREATE VIRTUAL TABLE IF NOT EXISTS transcripts_fts USING fts5(text, summary, take_id UNINDEXED, tokenize = 'porter unicode61')"),
    };
    QSqlQuery q(m_db);
    q.exec(QStringLiteral("PRAGMA user_version"));
    int version = q.next() ? q.value(0).toInt() : 0;
    q.finish();
    for (int i = version; i < steps.size(); ++i) {
        m_db.transaction();
        for (const QString &sql : steps[i].split(QLatin1Char(';'), Qt::SkipEmptyParts)) {
            if (!q.exec(sql)) {
                if (error)
                    *error = QStringLiteral("can't set up the library: %1").arg(q.lastError().text());
                m_db.rollback();
                return false;
            }
        }
        q.exec(QStringLiteral("PRAGMA user_version = %1").arg(i + 1));
        m_db.commit();
    }
    return true;
}

QString Library::setting(const QString &key, const QString &fallback) const
{
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT value FROM settings WHERE key = ?"));
    q.addBindValue(key);
    if (q.exec() && q.next() && !q.value(0).isNull())
        return q.value(0).toString();
    return fallback;
}

void Library::setSetting(const QString &key, const QString &value)
{
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("INSERT INTO settings (key, value) VALUES (?, ?) ON CONFLICT(key) DO UPDATE SET value = excluded.value"));
    q.addBindValue(key);
    q.addBindValue(value);
    q.exec();
}

QString Library::validProjectName(const QString &name, QString *error)
{
    const QString clean = name.trimmed().normalized(QString::NormalizationForm_C);
    static const QRegularExpression control(QStringLiteral("[\\x00-\\x1f\\x7f]"));
    if (clean.isEmpty()) {
        if (error)
            *error = QStringLiteral("a project needs a name");
        return {};
    }
    if (clean.startsWith(QLatin1Char('.')) || clean.contains(QLatin1Char('/')) || clean.contains(control)) {
        if (error)
            *error = QStringLiteral("invalid project name \"%1\": it can't start with a dot or contain /").arg(clean);
        return {};
    }
    return clean;
}

static Project projectFromRow(const QSqlQuery &q)
{
    Project p;
    p.id = q.value(0).toLongLong();
    p.name = q.value(1).toString();
    p.folder = q.value(2).toString();
    p.scene = Scene::fromJson(QJsonDocument::fromJson(q.value(3).toString().toUtf8()).object());
    p.created = QDateTime::fromMSecsSinceEpoch(qint64(q.value(4).toDouble() * 1000));
    p.lastUsed = QDateTime::fromMSecsSinceEpoch(qint64(q.value(5).toDouble() * 1000));
    return p;
}

QList<Project> Library::projects() const
{
    QList<Project> out;
    QSqlQuery q(m_db);
    q.exec(QStringLiteral("SELECT id, name, folder, scene, created, last_used FROM projects ORDER BY last_used DESC, id DESC"));
    while (q.next())
        out << projectFromRow(q);
    return out;
}

Project Library::project(qint64 id) const
{
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT id, name, folder, scene, created, last_used FROM projects WHERE id = ?"));
    q.addBindValue(id);
    if (q.exec() && q.next())
        return projectFromRow(q);
    return {};
}

Project Library::findProject(const QString &name, QString *error) const
{
    const QList<Project> all = projects();
    const QString want = name.trimmed();
    for (const Project &p : all)
        if (p.name.compare(want, Qt::CaseInsensitive) == 0)
            return p;
    for (int pass = 0; pass < 2; ++pass) {
        QList<Project> hits;
        for (const Project &p : all)
            if (pass == 0 ? p.name.startsWith(want, Qt::CaseInsensitive) : p.name.contains(want, Qt::CaseInsensitive))
                hits << p;
        if (hits.size() == 1)
            return hits.first();
        if (hits.size() > 1) {
            QStringList names;
            for (const Project &p : hits)
                names << p.name;
            if (error)
                *error = QStringLiteral("\"%1\" matches several projects: %2").arg(want, names.join(QStringLiteral(", ")));
            return {};
        }
    }
    if (error)
        *error = QStringLiteral("no project called \"%1\"").arg(want);
    return {};
}

Project Library::currentProject()
{
    const QList<Project> all = projects();
    return all.isEmpty() ? Project() : all.first();
}

bool Library::useProject(const Project &p)
{
    // Two switches inside one millisecond (a script, an agent) must still leave the later one in front.
    double stamp = QDateTime::currentMSecsSinceEpoch() / 1000.0;
    QSqlQuery newest(m_db);
    if (newest.exec(QStringLiteral("SELECT MAX(last_used) FROM projects")) && newest.next())
        stamp = std::max(stamp, newest.value(0).toDouble() + 0.001);
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("UPDATE projects SET last_used = ? WHERE id = ?"));
    q.addBindValue(stamp);
    q.addBindValue(p.id);
    return q.exec();
}

Project Library::createProject(const QString &name, const QString &folder, QString *error)
{
    const QString clean = validProjectName(name, error);
    if (clean.isEmpty())
        return {};
    const QString path = QDir::cleanPath(folder.isEmpty() ? projectsFolder() + QLatin1Char('/') + clean : folder);
    // A folder that is already a project is added back with its own scene and takes.
    if (QFile::exists(path + QStringLiteral("/project.json")))
        return openProjectFolder(path, error);
    for (const Project &p : projects()) {
        if (p.name.compare(clean, Qt::CaseInsensitive) == 0) {
            if (error)
                *error = QStringLiteral("there is already a project called \"%1\"").arg(p.name);
            return {};
        }
    }
    if (!QDir().mkpath(path + QStringLiteral("/takes"))) {
        if (error)
            *error = QStringLiteral("can't make the folder %1").arg(path);
        return {};
    }
    // A new project starts with the sources of the one you were just using.
    const Scene scene = currentProject().scene;
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("INSERT INTO projects (name, folder, scene, created, last_used) VALUES (?, ?, ?, ?, ?)"));
    const double now = QDateTime::currentMSecsSinceEpoch() / 1000.0;
    q.addBindValue(clean);
    q.addBindValue(path);
    q.addBindValue(QString::fromUtf8(QJsonDocument(scene.toJson()).toJson(QJsonDocument::Compact)));
    q.addBindValue(now);
    q.addBindValue(now);
    if (!q.exec()) {
        if (error)
            *error = QStringLiteral("can't add the project: %1").arg(q.lastError().text());
        return {};
    }
    Project p = project(q.lastInsertId().toLongLong());
    writeJsonFile(path + QStringLiteral("/project.json"), QJsonObject{{"version", 1}, {"name", clean}, {"scene", scene.toJson()}});
    return p;
}

Project Library::openProjectFolder(const QString &folder, QString *error)
{
    const QString path = QDir::cleanPath(QFileInfo(folder).absoluteFilePath());
    bool ok = false;
    const QJsonObject pj = readJsonFile(path + QStringLiteral("/project.json"), &ok);
    if (!ok) {
        if (error)
            *error = QStringLiteral("%1 is not a project folder: it has no project.json").arg(path);
        return {};
    }
    for (const Project &p : projects())
        if (QDir::cleanPath(p.folder) == path) {
            useProject(p);
            return p;
        }
    QString name = pj.value("name").toString(QFileInfo(path).fileName());
    QStringList taken;
    for (const Project &p : projects())
        taken << p.name.toLower();
    const QString base = name;
    for (int n = 2; taken.contains(name.toLower()); ++n)
        name = QStringLiteral("%1 %2").arg(base).arg(n);
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("INSERT INTO projects (name, folder, scene, created, last_used) VALUES (?, ?, ?, ?, ?)"));
    const double now = QDateTime::currentMSecsSinceEpoch() / 1000.0;
    q.addBindValue(name);
    q.addBindValue(path);
    q.addBindValue(QString::fromUtf8(QJsonDocument(pj.value("scene").toObject()).toJson(QJsonDocument::Compact)));
    q.addBindValue(now);
    q.addBindValue(now);
    if (!q.exec()) {
        if (error)
            *error = QStringLiteral("can't add the project: %1").arg(q.lastError().text());
        return {};
    }
    Project p = project(q.lastInsertId().toLongLong());
    rescan(p);
    return p;
}

bool Library::saveScene(Project &p, const Scene &scene)
{
    p.scene = scene;
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("UPDATE projects SET scene = ? WHERE id = ?"));
    q.addBindValue(QString::fromUtf8(QJsonDocument(scene.toJson()).toJson(QJsonDocument::Compact)));
    q.addBindValue(p.id);
    const bool ok = q.exec();
    writeJsonFile(p.folder + QStringLiteral("/project.json"), QJsonObject{{"version", 1}, {"name", p.name}, {"scene", scene.toJson()}});
    return ok;
}

static const char *kTakeColumns = "t.id, t.project_id, t.number, t.folder, t.started, t.duration, t.status, t.rating, t.note, t.problems, "
                                  "tr.summary, tr.take_id";

Take Library::takeFromRow(const QSqlQuery &q) const
{
    Take t;
    t.id = q.value(0).toLongLong();
    t.projectId = q.value(1).toLongLong();
    t.number = q.value(2).toInt();
    t.folder = q.value(3).toString();
    t.started = QDateTime::fromMSecsSinceEpoch(qint64(q.value(4).toDouble() * 1000));
    t.duration = q.value(5).toDouble();
    t.status = q.value(6).toString();
    t.rating = q.value(7).toString();
    t.note = q.value(8).toString();
    t.problems = q.value(9).toInt();
    t.title = q.value(10).toString();
    t.hasTranscript = !q.value(11).isNull();
    return t;
}

QList<Take> Library::takes(qint64 projectId, const QString &filter) const
{
    QString where = QStringLiteral("t.project_id = ?");
    if (filter == QLatin1String("good") || filter == QLatin1String("bad"))
        where += QStringLiteral(" AND t.rating = '%1'").arg(filter);
    else if (filter == QLatin1String("unrated"))
        where += QStringLiteral(" AND (t.rating IS NULL OR t.rating = '')");
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT %1 FROM takes t LEFT JOIN transcripts tr ON tr.take_id = t.id WHERE %2 ORDER BY t.number").arg(QLatin1String(kTakeColumns), where));
    q.addBindValue(projectId);
    QList<Take> out;
    if (q.exec())
        while (q.next())
            out << takeFromRow(q);
    return out;
}

Take Library::take(qint64 projectId, int number) const
{
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT %1 FROM takes t LEFT JOIN transcripts tr ON tr.take_id = t.id WHERE t.project_id = ? AND t.number = ?").arg(QLatin1String(kTakeColumns)));
    q.addBindValue(projectId);
    q.addBindValue(number);
    if (q.exec() && q.next())
        return takeFromRow(q);
    return {};
}

Take Library::takeById(qint64 id) const
{
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT %1 FROM takes t LEFT JOIN transcripts tr ON tr.take_id = t.id WHERE t.id = ?").arg(QLatin1String(kTakeColumns)));
    q.addBindValue(id);
    if (q.exec() && q.next())
        return takeFromRow(q);
    return {};
}

Take Library::createTake(const Project &p, const QDateTime &started, QJsonObject manifest, QString *error)
{
    // Numbers only go up, and never reuse a folder that is on disk but not in the list.
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("SELECT COALESCE(MAX(number), 0) FROM takes WHERE project_id = ?"));
    q.addBindValue(p.id);
    int number = (q.exec() && q.next() ? q.value(0).toInt() : 0) + 1;
    static const QRegularExpression numbered(QStringLiteral("^(\\d+) "));
    const QStringList onDisk = QDir(p.folder + QStringLiteral("/takes")).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
    for (const QString &name : onDisk) {
        const auto m = numbered.match(name);
        if (m.hasMatch())
            number = std::max(number, m.captured(1).toInt() + 1);
    }
    const QString folder = QStringLiteral("%1/takes/%2 %3").arg(p.folder).arg(number, 3, 10, QLatin1Char('0')).arg(started.toString(QStringLiteral("yyyy-MM-dd HH.mm.ss")));
    if (!QDir().mkpath(folder)) {
        if (error)
            *error = QStringLiteral("can't make the take's folder %1").arg(folder);
        return {};
    }
    manifest.insert("number", number);
    if (!writeJsonFile(folder + QStringLiteral("/take.json"), manifest)) {
        if (error)
            *error = QStringLiteral("can't write in %1").arg(folder);
        return {};
    }
    q.prepare(QStringLiteral("INSERT INTO takes (project_id, number, folder, started, duration, status, files) VALUES (?, ?, ?, ?, 0, ?, ?)"));
    q.addBindValue(p.id);
    q.addBindValue(number);
    q.addBindValue(folder);
    q.addBindValue(started.toMSecsSinceEpoch() / 1000.0);
    q.addBindValue(manifest.value("status").toString());
    q.addBindValue(QString::fromUtf8(QJsonDocument(manifest.value("files").toArray()).toJson(QJsonDocument::Compact)));
    if (!q.exec()) {
        if (error)
            *error = QStringLiteral("can't add the take: %1").arg(q.lastError().text());
        return {};
    }
    return takeById(q.lastInsertId().toLongLong());
}

bool Library::writeManifest(const Take &t, const QJsonObject &manifest)
{
    const bool ok = writeJsonFile(t.folder + QStringLiteral("/take.json"), manifest);
    Take copy = t;
    return refreshTake(copy) && ok;
}

bool Library::refreshTake(Take &t)
{
    bool ok = false;
    const QJsonObject m = readJsonFile(t.folder + QStringLiteral("/take.json"), &ok);
    if (!ok)
        return false;
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("UPDATE takes SET duration = ?, status = ?, rating = ?, note = ?, problems = ?, files = ? WHERE id = ?"));
    q.addBindValue(m.value("durationSeconds").toDouble());
    q.addBindValue(m.value("status").toString());
    q.addBindValue(m.value("rating").toString());
    q.addBindValue(m.value("note").toString());
    q.addBindValue(m.value("problems").toArray().size());
    q.addBindValue(QString::fromUtf8(QJsonDocument(m.value("files").toArray()).toJson(QJsonDocument::Compact)));
    q.addBindValue(t.id);
    if (!q.exec())
        return false;
    t = takeById(t.id);
    return true;
}

bool Library::rateTake(Take &t, const QString &rating, const QString &note, bool setNote)
{
    QJsonObject m = t.manifest();
    if (m.isEmpty())
        return false;
    if (rating.isEmpty() || rating == QLatin1String("clear"))
        m.remove("rating");
    else
        m.insert("rating", rating);
    if (setNote) {
        if (note.isEmpty())
            m.remove("note");
        else
            m.insert("note", note);
    }
    return writeJsonFile(t.folder + QStringLiteral("/take.json"), m) && refreshTake(t);
}

bool Library::moveToTrash(const QString &path, QString *error)
{
    QFile f(path);
    if (f.moveToTrash())
        return true;
    if (error)
        *error = QStringLiteral("can't move %1 to the Trash: %2").arg(path, f.errorString());
    return false;
}

bool Library::trashTake(const Take &t, QString *error)
{
    if (QFileInfo::exists(t.folder) && !moveToTrash(t.folder, error))
        return false;
    QSqlQuery q(m_db);
    q.prepare(QStringLiteral("DELETE FROM transcripts_fts WHERE take_id = ?"));
    q.addBindValue(t.id);
    q.exec();
    q.prepare(QStringLiteral("DELETE FROM takes WHERE id = ?"));
    q.addBindValue(t.id);
    return q.exec();
}

QStringList Library::rescan(const Project &p)
{
    QStringList skipped;
    static const QRegularExpression numbered(QStringLiteral("^(\\d+) "));
    const QDir dir(p.folder + QStringLiteral("/takes"));
    QSet<QString> seen;
    QMap<QString, Take> known;
    for (const Take &t : takes(p.id))
        known.insert(QDir::cleanPath(t.folder), t);
    QSet<int> usedNumbers;
    const QStringList names = dir.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
    for (const QString &name : names) {
        const QString folder = QDir::cleanPath(dir.filePath(name));
        bool ok = false;
        const QJsonObject m = readJsonFile(folder + QStringLiteral("/take.json"), &ok);
        if (!ok) {
            skipped << QStringLiteral("%1: no take.json").arg(name);
            continue;
        }
        int number = m.value("number").toInt();
        const auto match = numbered.match(name);
        if (number <= 0 && match.hasMatch())
            number = match.captured(1).toInt();
        if (number <= 0 || usedNumbers.contains(number)) {
            skipped << QStringLiteral("%1: its number is %2").arg(name, number <= 0 ? QStringLiteral("missing") : QStringLiteral("already used by another take"));
            continue;
        }
        usedNumbers.insert(number);
        seen.insert(folder);
        Take t = known.value(folder);
        if (!t.valid()) {
            QSqlQuery q(m_db);
            q.prepare(QStringLiteral("DELETE FROM takes WHERE project_id = ? AND number = ?"));
            q.addBindValue(p.id);
            q.addBindValue(number);
            q.exec();
            q.prepare(QStringLiteral("INSERT INTO takes (project_id, number, folder, started, duration, status) VALUES (?, ?, ?, ?, 0, 'complete')"));
            q.addBindValue(p.id);
            q.addBindValue(number);
            q.addBindValue(folder);
            q.addBindValue(QDateTime::fromString(m.value("startedAt").toString(), Qt::ISODateWithMs).toMSecsSinceEpoch() / 1000.0);
            if (!q.exec()) {
                skipped << QStringLiteral("%1: %2").arg(name, q.lastError().text());
                continue;
            }
            t = takeById(q.lastInsertId().toLongLong());
        } else if (t.number != number) {
            QSqlQuery q(m_db);
            q.prepare(QStringLiteral("UPDATE takes SET number = ? WHERE id = ?"));
            q.addBindValue(number);
            q.addBindValue(t.id);
            q.exec();
        }
        refreshTake(t);
        // The transcript's files are the truth for search, too.
        QFile text(folder + QStringLiteral("/transcript.txt"));
        if (text.open(QIODevice::ReadOnly)) {
            QFile summary(folder + QStringLiteral("/summary.md"));
            QString title;
            if (summary.open(QIODevice::ReadOnly))
                title = QString::fromUtf8(summary.readAll()).remove(QStringLiteral("## Title")).trimmed();
            setTranscript(t, QString(), QString(), QString::fromUtf8(text.readAll()), title);
        }
    }
    for (auto it = known.constBegin(); it != known.constEnd(); ++it) {
        if (seen.contains(it.key()))
            continue;
        QSqlQuery q(m_db);
        q.prepare(QStringLiteral("DELETE FROM transcripts_fts WHERE take_id = ?"));
        q.addBindValue(it.value().id);
        q.exec();
        q.prepare(QStringLiteral("DELETE FROM takes WHERE id = ?"));
        q.addBindValue(it.value().id);
        q.exec();
    }
    return skipped;
}

void Library::setTranscript(const Take &t, const QString &provider, const QString &language, const QString &text, const QString &title)
{
    QSqlQuery q(m_db);
    m_db.transaction();
    q.prepare(QStringLiteral("INSERT INTO transcripts (take_id, provider, language, text, summary, updated) VALUES (?, ?, ?, ?, ?, ?) "
                             "ON CONFLICT(take_id) DO UPDATE SET provider = excluded.provider, language = excluded.language, text = excluded.text, "
                             "summary = excluded.summary, updated = excluded.updated"));
    q.addBindValue(t.id);
    q.addBindValue(provider);
    q.addBindValue(language);
    q.addBindValue(text);
    q.addBindValue(title);
    q.addBindValue(QDateTime::currentMSecsSinceEpoch() / 1000.0);
    q.exec();
    q.prepare(QStringLiteral("DELETE FROM transcripts_fts WHERE take_id = ?"));
    q.addBindValue(t.id);
    q.exec();
    q.prepare(QStringLiteral("INSERT INTO transcripts_fts (text, summary, take_id) VALUES (?, ?, ?)"));
    q.addBindValue(text);
    q.addBindValue(title);
    q.addBindValue(t.id);
    q.exec();
    m_db.commit();
}

QString Library::ftsQuery(const QString &typed)
{
    // "exact phrase" stays a phrase, word* stays a prefix, and everything else is quoted so punctuation is harmless.
    QStringList parts;
    static const QRegularExpression token(QStringLiteral("\"([^\"]*)\"|(\\S+)"));
    auto it = token.globalMatch(typed);
    while (it.hasNext()) {
        const auto m = it.next();
        if (!m.captured(1).isNull() && m.capturedStart(1) >= 0 && m.captured(0).startsWith(QLatin1Char('"'))) {
            const QString phrase = m.captured(1).trimmed();
            if (!phrase.isEmpty())
                parts << QLatin1Char('"') + phrase + QLatin1Char('"');
            continue;
        }
        QString word = m.captured(2);
        const bool prefix = word.endsWith(QLatin1Char('*'));
        word.remove(QLatin1Char('"')).remove(QLatin1Char('*'));
        static const QRegularExpression letters(QStringLiteral("[\\p{L}\\p{N}]"));
        if (!word.contains(letters))
            continue;
        parts << QLatin1Char('"') + word + QLatin1Char('"') + (prefix ? QStringLiteral("*") : QString());
    }
    return parts.join(QLatin1Char(' '));
}

QList<Take> Library::search(const QString &query, qint64 projectId, bool raw, QString *error) const
{
    QList<Take> out;
    const QString fts = raw ? query : ftsQuery(query);
    if (fts.isEmpty())
        return out;
    QSqlQuery q(m_db);
    QString sql = QStringLiteral("SELECT %1 FROM transcripts_fts f JOIN takes t ON t.id = f.take_id LEFT JOIN transcripts tr ON tr.take_id = t.id "
                                 "WHERE transcripts_fts MATCH ?").arg(QLatin1String(kTakeColumns));
    if (projectId)
        sql += QStringLiteral(" AND t.project_id = %1").arg(projectId);
    sql += QStringLiteral(" ORDER BY t.project_id, t.number");
    q.prepare(sql);
    q.addBindValue(fts);
    if (!q.exec()) {
        if (error)
            *error = QStringLiteral("can't search for that: %1").arg(q.lastError().text());
        return out;
    }
    while (q.next())
        out << takeFromRow(q);
    return out;
}
