#pragma once
// Projects, takes and settings. The folders on disk are the truth (project.json, take.json); the SQLite database
// beside them is an index, rebuilt from the folders by rescan().
#include <QDateTime>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QSet>
#include <QRect>
#include <QSqlDatabase>
#include <QString>
#include <QStringList>
#include <QVariant>

// One thing a project records.
struct SceneOutput {
    QString key;        // stable within the scene
    QString kind;       // display, window, camera, microphone, systemAudio (and testVideo, testAudio for self-tests)
    QString name;       // the file's name, without extension: SCREEN, TALKING HEAD, MIC…
    QString sourceId;   // camera: /dev/videoN; mic: PipeWire source name
    QString sourceName; // what the device calls itself
    QString detail;
    QString restoreToken; // screens: lets the portal reopen the same screen without asking
    QRect area;           // screens: a part of the picture
    QString codec = QStringLiteral("hevc");
    int mbps = 0; // 0: chosen from the picture's size
    int fps = 30;
    int maxLongEdge = 3840;
    bool tenBit = false;
    bool audioAll = true; // movies: carry every audio source…
    QStringList audio;    // …or only these

    bool isScreen() const { return kind == QLatin1String("display") || kind == QLatin1String("window"); }
    bool isVideo() const { return isScreen() || kind == QLatin1String("camera") || kind == QLatin1String("testVideo"); }
    bool isAudio() const { return !isVideo(); }
    QString fileName() const { return name + (isVideo() ? QStringLiteral(".mov") : QStringLiteral(".wav")); }
    QJsonObject toJson() const;
    static SceneOutput fromJson(const QJsonObject &o);
};

struct Scene {
    QList<SceneOutput> outputs;

    QJsonObject toJson() const;
    static Scene fromJson(const QJsonObject &o);
    SceneOutput *find(const QString &nameOrKey);
    // The next free file name of a kind: SCREEN, SCREEN 2; TALKING HEAD, CAMERA 2; MIC, MIC 2.
    QString freeName(const QString &kind) const;
    QString freeKey() const;
    QStringList audioNames() const;
    // The audio a movie carries, by name.
    QStringList audioFor(const SceneOutput &video) const;
    // Megabits a second for a movie of this size, when the scene doesn't say.
    static int defaultMbps(const SceneOutput &o, int width, int height);
    double estimatedBytesPerSecond() const;
};

struct Project {
    qint64 id = 0;
    QString name;
    QString folder;
    Scene scene;
    QDateTime created, lastUsed;
    bool valid() const { return id != 0; }
};

struct Take {
    qint64 id = 0;
    qint64 projectId = 0;
    int number = 0;
    QString folder;
    QDateTime started;
    double duration = 0;
    QString status; // recording, complete, interrupted, recovered
    QString rating; // good, bad or empty
    QString note;
    int problems = 0;
    QString title;
    bool hasTranscript = false;
    bool valid() const { return id != 0; }
    QJsonObject manifest() const; // take.json, read from the folder
    QJsonObject summaryJson() const;
};

class Library {
public:
    Library();
    ~Library();
    bool open(QString *error);

    static QString home();           // where the database and settings live
    QString projectsFolder() const;  // where new projects go
    static QString validProjectName(const QString &name, QString *error);

    // Settings shared by the app and the command.
    QString setting(const QString &key, const QString &fallback = QString()) const;
    void setSetting(const QString &key, const QString &value);

    QList<Project> projects() const;
    Project project(qint64 id) const;
    // By name: exact, then a unique start of the name, then a unique part of it.
    Project findProject(const QString &name, QString *error) const;
    Project currentProject();
    Project createProject(const QString &name, const QString &folder, QString *error);
    Project openProjectFolder(const QString &folder, QString *error);
    bool useProject(const Project &p);
    bool saveScene(Project &p, const Scene &scene);

    QList<Take> takes(qint64 projectId, const QString &filter = QString()) const;
    Take take(qint64 projectId, int number) const;
    Take takeById(qint64 id) const;
    // Makes the take's folder and its row. `manifest` is written as take.json.
    Take createTake(const Project &p, const QDateTime &started, QJsonObject manifest, QString *error);
    bool writeManifest(const Take &t, const QJsonObject &manifest);
    // Reads take.json again and brings the row in line with it.
    bool refreshTake(Take &t);
    bool rateTake(Take &t, const QString &rating, const QString &note, bool setNote);
    bool trashTake(const Take &t, QString *error);
    // Rebuilds a project's takes from the folders on disk. Returns the folders that were skipped, with why.
    QStringList rescan(const Project &p);

    void setTranscript(const Take &t, const QString &provider, const QString &language, const QString &text, const QString &title);
    QList<Take> search(const QString &query, qint64 projectId, bool raw, QString *error) const;
    // Turns what a person typed ("screen capture" intro*) into an FTS5 query that can't fail on punctuation.
    static QString ftsQuery(const QString &typed);

    static bool moveToTrash(const QString &path, QString *error);

private:
    bool migrate(QString *error);
    Take takeFromRow(const class QSqlQuery &q) const;
    QSqlDatabase m_db;
    QString m_connection;
};

bool writeJsonFile(const QString &path, const QJsonObject &o);
QJsonObject readJsonFile(const QString &path, bool *ok = nullptr);
