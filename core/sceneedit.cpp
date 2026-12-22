#include "sceneedit.h"

#include "controller.h"
#include "recorder.h"
#include "sources.h"

#include <QJsonArray>
#include <QRegularExpression>
#include <cmath>

const QList<SceneOptionSpec> &sceneOptionSpecs()
{
    static const QList<SceneOptionSpec> specs = {
        {"display", true, "Screens and windows to record: `pick` for one, a number for several, `none` for none. The desktop asks which the first time."},
        {"repick", false, "Forget which screens were chosen, so the desktop asks again."},
        {"camera", true, "Cameras, by name. Commas for several, `none` for none."},
        {"mic", true, "Microphones, by name. Commas for several, `none` for none."},
        {"system", false, "Record what the computer plays."},
        {"no-system", false, "Stop recording what the computer plays."},
        {"area", true, "Record part of the first screen: WxH+X+Y in its pixels, `NAME@WxH+X+Y` for another, `none` for all of it."},
        {"audio-in", true, "Which audio goes in a movie: \"VIDEO=AUDIO,AUDIO\". \"SCREEN=\" makes it silent, \"SCREEN=all\" gives it everything."},
        {"screen-fps", true, "Frame rate of screens: 30 or 60."},
        {"screen-long-edge", true, "Longest side of screen movies in pixels (3840, 2560…)."},
        {"screen-size", true, "`native` never scales screens down; `auto` limits them to 3840."},
        {"screen-codec", true, "hevc, h264, proresProxy or proresLT."},
        {"camera-codec", true, "hevc, h264, proresProxy or proresLT."},
        {"screen-mbps", true, "Megabits a second for screens. 0 chooses from the size."},
        {"camera-mbps", true, "Megabits a second for cameras. 0 is 45."},
        {"screen-8bit", false, "8-bit color for screens."},
        {"screen-10bit", false, "10-bit color for screens."},
        {"screen-name", true, "File name of the first screen."},
        {"camera-name", true, "File name of the first camera."},
        {"mic-name", true, "File name of the first mic."},
        {"test-video", false, "Add a generated picture (for trying things out without a camera)."},
        {"test-audio", false, "Add a generated tone."},
    };
    return specs;
}

bool parseArea(const QString &text, QString *output, QRect *area, QString *error)
{
    QString spec = text;
    output->clear();
    const int at = text.lastIndexOf(QLatin1Char('@'));
    if (at >= 0) {
        *output = text.left(at);
        spec = text.mid(at + 1);
    }
    static const QRegularExpression re(QStringLiteral("^(\\d+)[x×](\\d+)\\+(\\d+)\\+(\\d+)$"));
    const auto m = re.match(spec.trimmed());
    if (!m.hasMatch()) {
        if (error)
            *error = QStringLiteral("an area looks like 1920x1080+100+200 (width x height + left + top), not \"%1\"").arg(text);
        return false;
    }
    *area = QRect(m.captured(3).toInt(), m.captured(4).toInt(), m.captured(1).toInt() & ~1, m.captured(2).toInt() & ~1);
    if (area->width() < 128 || area->height() < 128) {
        if (error)
            *error = QStringLiteral("an area can't be smaller than 128 pixels a side");
        return false;
    }
    return true;
}

static bool validCodec(const QString &codec, QString *error)
{
    static const QStringList known{QStringLiteral("hevc"), QStringLiteral("h264"), QStringLiteral("proresProxy"), QStringLiteral("proresLT")};
    if (!known.contains(codec)) {
        if (error)
            *error = QStringLiteral("unknown codec \"%1\": use hevc, h264, proresProxy or proresLT").arg(codec);
        return false;
    }
    if (Recorder::encoderFor(codec).isEmpty()) {
        if (error)
            *error = QStringLiteral("this computer has no %1 encoder (see `latch doctor`)").arg(codec);
        return false;
    }
    return true;
}

static bool number(const QString &text, int min, int max, const char *what, int *out, QString *error)
{
    bool ok = false;
    const int v = text.toInt(&ok);
    if (!ok || v < min || v > max) {
        if (error)
            *error = QStringLiteral("%1 must be a number from %2 to %3, not \"%4\"").arg(QLatin1String(what)).arg(min).arg(max).arg(text);
        return false;
    }
    *out = v;
    return true;
}

static void removeKind(Scene &scene, const QString &kind)
{
    for (int i = scene.outputs.size() - 1; i >= 0; --i)
        if (scene.outputs[i].kind == kind)
            scene.outputs.removeAt(i);
}

static bool renameFirst(Scene &scene, const QStringList &kinds, const QString &name, QString *error)
{
    const QString clean = name.trimmed();
    if (clean.isEmpty() || clean.contains(QLatin1Char('/')) || clean.startsWith(QLatin1Char('.'))) {
        if (error)
            *error = QStringLiteral("\"%1\" can't be a file name").arg(name);
        return false;
    }
    for (SceneOutput &o : scene.outputs)
        if (kinds.contains(o.kind)) {
            for (const SceneOutput &other : scene.outputs)
                if (&other != &o && other.name.compare(clean, Qt::CaseInsensitive) == 0) {
                    if (error)
                        *error = QStringLiteral("another source is already called %1").arg(other.name);
                    return false;
                }
            // Movies that carried the old name keep carrying this source.
            for (SceneOutput &v : scene.outputs)
                for (QString &a : v.audio)
                    if (a.compare(o.name, Qt::CaseInsensitive) == 0)
                        a = clean;
            o.name = clean;
            return true;
        }
    return true;
}

bool applySceneOptions(Scene &scene, const SceneOptions &options, QString *error)
{
    auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    auto value = [&](const char *name) { return options.value(QLatin1String(name)).value(0); };
    auto has = [&](const char *name) { return options.contains(QLatin1String(name)); };

    if (has("display")) {
        const QString v = value("display").trimmed().toLower();
        int want = 0;
        if (v == QLatin1String("none") || v == QLatin1String("0")) {
            want = 0;
        } else if (v == QLatin1String("pick") || v.isEmpty()) {
            want = 1;
        } else if (v.contains(QLatin1String("pick"))) {
            want = v.split(QLatin1Char(','), Qt::SkipEmptyParts).size();
        } else if (!number(v, 0, 8, "--display", &want, nullptr)) {
            return fail(QStringLiteral("on Linux the desktop chooses the screen: use --display pick (or a number, or none), not a name. "
                                       "Its screen-sharing window opens the first time you record."));
        }
        QList<int> screens;
        for (int i = 0; i < scene.outputs.size(); ++i)
            if (scene.outputs[i].isScreen())
                screens << i;
        for (int i = screens.size() - 1; i >= want; --i)
            scene.outputs.removeAt(screens[i]);
        for (int i = screens.size(); i < want; ++i) {
            SceneOutput o;
            o.kind = QStringLiteral("display");
            o.key = scene.freeKey();
            o.name = scene.freeName(o.kind);
            o.sourceName = QStringLiteral("Chosen in the desktop's screen-sharing window");
            scene.outputs.insert(i, o); // screens first, as in the app's list
        }
    }
    if (has("repick"))
        for (SceneOutput &o : scene.outputs)
            if (o.isScreen())
                o.restoreToken.clear();

    if (has("camera")) {
        const QString v = value("camera");
        QList<SceneOutput> kept;
        if (v.trimmed().toLower() != QLatin1String("none")) {
            const QList<SourceEntry> cams = SourceCatalog::cameras();
            for (const QString &name : v.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                SourceEntry e;
                QString why;
                if (!SourceCatalog::match(cams, name, &e, &why))
                    return fail(QStringLiteral("camera: %1").arg(why));
                SceneOutput o;
                bool reused = false;
                for (const SceneOutput &old : scene.outputs)
                    if (old.kind == QLatin1String("camera") && old.sourceName == e.name) {
                        o = old; // keep its name and settings
                        reused = true;
                    }
                if (!reused) {
                    o.kind = QStringLiteral("camera");
                    o.key = scene.freeKey();
                }
                o.sourceId = e.id;
                o.sourceName = e.name;
                o.detail = e.detail;
                kept << o;
            }
        }
        removeKind(scene, QStringLiteral("camera"));
        for (SceneOutput o : kept) {
            if (o.name.isEmpty())
                o.name = scene.freeName(o.kind);
            scene.outputs << o;
        }
    }

    if (has("mic")) {
        const QString v = value("mic");
        QList<SceneOutput> kept;
        if (v.trimmed().toLower() != QLatin1String("none")) {
            const QList<SourceEntry> mics = SourceCatalog::microphones();
            for (const QString &name : v.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
                SourceEntry e;
                QString why;
                if (!SourceCatalog::match(mics, name, &e, &why))
                    return fail(QStringLiteral("mic: %1").arg(why));
                SceneOutput o;
                bool reused = false;
                for (const SceneOutput &old : scene.outputs)
                    if (old.kind == QLatin1String("microphone") && old.sourceId == e.id) {
                        o = old;
                        reused = true;
                    }
                if (!reused) {
                    o.kind = QStringLiteral("microphone");
                    o.key = scene.freeKey();
                }
                o.sourceId = e.id;
                o.sourceName = e.name;
                o.detail = e.detail;
                kept << o;
            }
        }
        removeKind(scene, QStringLiteral("microphone"));
        for (SceneOutput o : kept) {
            if (o.name.isEmpty())
                o.name = scene.freeName(o.kind);
            scene.outputs << o;
        }
    }

    if (has("system") && has("no-system"))
        return fail(QStringLiteral("--system and --no-system can't both be given"));
    if (has("no-system"))
        removeKind(scene, QStringLiteral("systemAudio"));
    if (has("system")) {
        bool have = false;
        for (const SceneOutput &o : scene.outputs)
            have = have || o.kind == QLatin1String("systemAudio");
        if (!have) {
            const SourceEntry e = SourceCatalog::systemAudio();
            SceneOutput o;
            o.kind = QStringLiteral("systemAudio");
            o.key = scene.freeKey();
            o.name = scene.freeName(o.kind);
            o.sourceId = e.id;
            o.sourceName = e.name;
            o.detail = e.detail;
            scene.outputs << o;
        }
    }
    if (has("test-video")) {
        SceneOutput o;
        o.kind = QStringLiteral("testVideo");
        o.key = scene.freeKey();
        o.name = scene.freeName(o.kind);
        o.sourceId = qEnvironmentVariable("LATCH_TEST_VIDEO", QStringLiteral("ball"));
        o.sourceName = QStringLiteral("Generated picture");
        scene.outputs << o;
    }
    if (has("test-audio")) {
        SceneOutput o;
        o.kind = QStringLiteral("testAudio");
        o.key = scene.freeKey();
        o.name = scene.outputs.isEmpty() || !scene.find(QStringLiteral("TONE")) ? QStringLiteral("TONE") : scene.freeName(o.kind);
        o.sourceName = QStringLiteral("Generated tone");
        scene.outputs << o;
    }

    if (has("screen-name") && !renameFirst(scene, {QStringLiteral("display"), QStringLiteral("window")}, value("screen-name"), error))
        return false;
    if (has("camera-name") && !renameFirst(scene, {QStringLiteral("camera")}, value("camera-name"), error))
        return false;
    if (has("mic-name") && !renameFirst(scene, {QStringLiteral("microphone")}, value("mic-name"), error))
        return false;

    if (has("area")) {
        const QString v = value("area").trimmed();
        SceneOutput *target = nullptr;
        if (v.toLower() == QLatin1String("none")) {
            for (SceneOutput &o : scene.outputs)
                if (o.isScreen())
                    o.area = QRect();
        } else {
            QString name;
            QRect area;
            if (!parseArea(v, &name, &area, error))
                return false;
            for (SceneOutput &o : scene.outputs)
                if ((o.isScreen() || o.kind == QLatin1String("testVideo")) && !target && (name.isEmpty() || o.name.compare(name, Qt::CaseInsensitive) == 0))
                    target = &o;
            if (!target)
                return fail(name.isEmpty() ? QStringLiteral("--area needs a screen in the scene: add one with --display pick")
                                           : QStringLiteral("no screen called \"%1\" in the scene").arg(name));
            target->area = area;
        }
    }

    for (SceneOutput &o : scene.outputs) {
        const bool screen = o.isScreen() || o.kind == QLatin1String("testVideo");
        const bool camera = o.kind == QLatin1String("camera");
        if (screen) {
            if (has("screen-fps")) {
                const QString v = value("screen-fps");
                if (v != QLatin1String("30") && v != QLatin1String("60"))
                    return fail(QStringLiteral("--screen-fps is 30 or 60, not \"%1\"").arg(v));
                o.fps = v.toInt();
            }
            if (has("screen-long-edge") && !number(value("screen-long-edge"), 320, 16384, "--screen-long-edge", &o.maxLongEdge, error))
                return false;
            if (has("screen-size")) {
                const QString v = value("screen-size").toLower();
                if (v == QLatin1String("native"))
                    o.maxLongEdge = 0;
                else if (v == QLatin1String("auto"))
                    o.maxLongEdge = 3840;
                else
                    return fail(QStringLiteral("--screen-size is native or auto; for a size in between use --screen-long-edge 2560"));
            }
            if (has("screen-codec")) {
                if (!validCodec(value("screen-codec"), error))
                    return false;
                o.codec = value("screen-codec");
            }
            if (has("screen-mbps") && !number(value("screen-mbps"), 0, 2000, "--screen-mbps", &o.mbps, error))
                return false;
            if (has("screen-8bit"))
                o.tenBit = false;
            if (has("screen-10bit"))
                o.tenBit = true;
        }
        if (camera) {
            if (has("camera-codec")) {
                if (!validCodec(value("camera-codec"), error))
                    return false;
                o.codec = value("camera-codec");
            }
            if (has("camera-mbps") && !number(value("camera-mbps"), 0, 2000, "--camera-mbps", &o.mbps, error))
                return false;
        }
    }

    for (const QString &rule : options.value(QStringLiteral("audio-in"))) {
        const int eq = rule.indexOf(QLatin1Char('='));
        if (eq < 0)
            return fail(QStringLiteral("--audio-in looks like \"SCREEN=MIC,SYSTEM\", not \"%1\"").arg(rule));
        SceneOutput *video = scene.find(rule.left(eq).trimmed());
        if (!video || !video->isVideo())
            return fail(QStringLiteral("--audio-in: no movie called \"%1\" in the scene").arg(rule.left(eq).trimmed()));
        const QString list = rule.mid(eq + 1).trimmed();
        if (list.toLower() == QLatin1String("all")) {
            video->audioAll = true;
            video->audio.clear();
            continue;
        }
        QStringList names;
        for (const QString &n : list.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
            SceneOutput *a = scene.find(n.trimmed());
            if (!a || !a->isAudio())
                return fail(QStringLiteral("--audio-in: no audio called \"%1\" in the scene (there is: %2)").arg(n.trimmed(), scene.audioNames().join(QStringLiteral(", "))));
            names << a->name;
        }
        video->audioAll = false;
        video->audio = names;
    }
    return true;
}

bool sceneOptionsFromJson(const QJsonObject &args, SceneOptions *options, QString *error)
{
    auto list = [](const QJsonValue &v) {
        if (v.isArray()) {
            QStringList parts;
            for (const QJsonValue &e : v.toArray())
                parts << e.toString();
            return parts.isEmpty() ? QStringLiteral("none") : parts.join(QLatin1Char(','));
        }
        return v.isDouble() ? QString::number(v.toInt()) : v.toString();
    };
    static const QMap<QString, QString> names = {
        {"displays", "display"}, {"display", "display"}, {"screens", "display"}, {"cameras", "camera"}, {"camera", "camera"},
        {"mics", "mic"}, {"mic", "mic"}, {"microphones", "mic"}, {"area", "area"}, {"screen_fps", "screen-fps"},
        {"screen_long_edge", "screen-long-edge"}, {"screen_size", "screen-size"}, {"screen_codec", "screen-codec"},
        {"camera_codec", "camera-codec"}, {"screen_mbps", "screen-mbps"}, {"camera_mbps", "camera-mbps"},
        {"screen_name", "screen-name"}, {"camera_name", "camera-name"}, {"mic_name", "mic-name"},
    };
    for (auto it = args.constBegin(); it != args.constEnd(); ++it) {
        const QString key = it.key();
        if (key == QLatin1String("project"))
            continue;
        if (key == QLatin1String("system")) {
            options->insert(it.value().toBool() ? QStringLiteral("system") : QStringLiteral("no-system"), {QString()});
        } else if (key == QLatin1String("repick")) {
            if (it.value().toBool())
                options->insert(QStringLiteral("repick"), {QString()});
        } else if (key == QLatin1String("screen_10bit")) {
            options->insert(it.value().toBool() ? QStringLiteral("screen-10bit") : QStringLiteral("screen-8bit"), {QString()});
        } else if (key == QLatin1String("audio_in")) {
            QStringList rules;
            const QJsonObject map = it.value().toObject();
            for (auto a = map.constBegin(); a != map.constEnd(); ++a)
                rules << a.key() + QLatin1Char('=') + (a.value().isArray() ? list(a.value()).replace(QStringLiteral("none"), QString()) : a.value().toString());
            options->insert(QStringLiteral("audio-in"), rules);
        } else if (names.contains(key)) {
            options->insert(names.value(key), {list(it.value())});
        } else {
            if (error)
                *error = QStringLiteral("unknown setting \"%1\"").arg(key);
            return false;
        }
    }
    return true;
}

QJsonObject describeScene(const Scene &scene, const QString &projectFolder)
{
    QJsonArray outputs;
    for (const SceneOutput &o : scene.outputs) {
        QJsonObject j{{"name", o.name}, {"file", o.fileName()}, {"kind", o.kind}, {"source", o.sourceName}};
        if (!o.detail.isEmpty())
            j.insert("detail", o.detail);
        if (o.isVideo()) {
            j.insert("codec", o.codec);
            j.insert("mbps", o.mbps > 0 ? QJsonValue(o.mbps) : QJsonValue(QStringLiteral("auto")));
            if (o.kind != QLatin1String("camera")) {
                j.insert("fps", o.fps);
                j.insert("longEdge", o.maxLongEdge > 0 ? QJsonValue(o.maxLongEdge) : QJsonValue(QStringLiteral("native")));
                j.insert("tenBit", o.tenBit);
            }
            if (!o.area.isEmpty())
                j.insert("area", QStringLiteral("%1x%2+%3+%4").arg(o.area.width()).arg(o.area.height()).arg(o.area.x()).arg(o.area.y()));
            if (o.isScreen())
                j.insert("chosen", !o.restoreToken.isEmpty());
            j.insert("audio", QJsonArray::fromStringList(scene.audioFor(o)));
        }
        outputs << j;
    }
    const double bps = scene.estimatedBytesPerSecond();
    QJsonObject out{{"outputs", outputs}, {"tenMinutesGB", std::round(bps * 600 / 1e9 * 10) / 10}};
    const double left = Controller::hoursLeft(projectFolder, bps);
    if (left >= 0)
        out.insert("diskHoursLeft", std::round(left * 10) / 10);
    return out;
}

QString sceneText(const Scene &scene, const QString &projectFolder)
{
    if (scene.outputs.isEmpty())
        return QStringLiteral("Nothing chosen yet. Add sources with: latch scene set --display pick --camera NAME --mic NAME --system\n");
    QString text;
    for (const SceneOutput &o : scene.outputs) {
        QString line = QStringLiteral("  %1  %2").arg(o.fileName(), -18).arg(o.sourceName);
        QStringList notes;
        if (o.isVideo()) {
            notes << o.codec;
            if (o.kind != QLatin1String("camera")) {
                notes << QStringLiteral("%1 fps").arg(o.fps);
                notes << (o.maxLongEdge > 0 ? QStringLiteral("up to %1 wide").arg(o.maxLongEdge) : QStringLiteral("native size"));
            } else if (!o.detail.isEmpty()) {
                notes << o.detail;
            }
            if (o.mbps > 0)
                notes << QStringLiteral("%1 Mb/s").arg(o.mbps);
            if (!o.area.isEmpty())
                notes << QStringLiteral("area %1×%2 at %3, %4").arg(o.area.width()).arg(o.area.height()).arg(o.area.x()).arg(o.area.y());
            if (o.isScreen() && o.restoreToken.isEmpty())
                notes << QStringLiteral("the desktop will ask which");
            const QStringList audio = scene.audioFor(o);
            notes << (audio.isEmpty() ? QStringLiteral("no audio") : QStringLiteral("♪ ") + audio.join(QStringLiteral(" + ")));
        } else if (!o.detail.isEmpty()) {
            notes << o.detail;
        }
        text += line + QStringLiteral("  (") + notes.join(QStringLiteral(", ")) + QStringLiteral(")\n");
    }
    const double bps = scene.estimatedBytesPerSecond();
    text += QStringLiteral("10 minutes is about %1 GB").arg(bps * 600 / 1e9, 0, 'f', 1);
    const double left = Controller::hoursLeft(projectFolder, bps);
    if (left >= 0)
        text += QStringLiteral("; %1 hours fit on the disk").arg(left, 0, 'f', 1);
    return text + QLatin1Char('\n');
}
