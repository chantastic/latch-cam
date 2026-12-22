#include "sources.h"

#include "recorder.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <cmath>

#include <gst/gst.h>

QJsonObject SourceEntry::toJson() const
{
    QJsonObject o{{"kind", kind}, {"name", name}, {"id", id}};
    if (!detail.isEmpty())
        o.insert("detail", detail);
    return o;
}

static QByteArray run(const QString &program, const QStringList &args, int timeoutMs = 3000)
{
    QProcess p;
    p.start(program, args);
    if (!p.waitForStarted(1000))
        return {};
    p.closeWriteChannel();
    if (!p.waitForFinished(timeoutMs)) {
        p.kill();
        p.waitForFinished(500);
        return {};
    }
    return p.exitCode() == 0 ? p.readAllStandardOutput() : QByteArray();
}

// The largest picture a camera offers, at its fastest rate up to 60 fps. Uncompressed is preferred over Motion JPEG
// at the same size and rate.
static bool bestMode(GstCaps *caps, CameraMode *best)
{
    bool found = false;
    double bestScore = -1;
    for (guint i = 0; i < gst_caps_get_size(caps); ++i) {
        const GstStructure *s = gst_caps_get_structure(caps, i);
        const bool raw = gst_structure_has_name(s, "video/x-raw");
        const bool jpeg = gst_structure_has_name(s, "image/jpeg");
        if (!raw && !jpeg)
            continue;
        int w = 0, h = 0;
        if (!gst_structure_get_int(s, "width", &w) || !gst_structure_get_int(s, "height", &h))
            continue;
        QList<QPair<int, int>> rates;
        const GValue *fr = gst_structure_get_value(s, "framerate");
        auto add = [&rates](const GValue *v) {
            if (v && GST_VALUE_HOLDS_FRACTION(v))
                rates << qMakePair(gst_value_get_fraction_numerator(v), gst_value_get_fraction_denominator(v));
            else if (v && GST_VALUE_HOLDS_FRACTION_RANGE(v)) {
                const GValue *max = gst_value_get_fraction_range_max(v);
                rates << qMakePair(gst_value_get_fraction_numerator(max), gst_value_get_fraction_denominator(max));
                rates << qMakePair(60, 1) << qMakePair(30, 1);
            }
        };
        if (fr && GST_VALUE_HOLDS_LIST(fr)) {
            for (guint k = 0; k < gst_value_list_get_size(fr); ++k)
                add(gst_value_list_get_value(fr, k));
        } else {
            add(fr);
        }
        if (rates.isEmpty())
            rates << qMakePair(30, 1);
        for (const auto &r : rates) {
            if (r.second <= 0)
                continue;
            const double fps = double(r.first) / r.second;
            if (fps > 60.5 || fps < 1)
                continue;
            // Size first, then rate, then uncompressed, then a whole-number rate (60 before 59.94).
            const double score = double(w) * h * 1000 + fps * 10 + (raw ? 2 : 0) + (r.second == 1 ? 1 : 0);
            if (score > bestScore) {
                bestScore = score;
                best->width = w;
                best->height = h;
                best->fpsN = r.first;
                best->fpsD = r.second;
                best->mjpeg = jpeg;
                found = true;
            }
        }
    }
    return found;
}

QList<SourceEntry> SourceCatalog::cameras()
{
    Recorder::initGStreamer();
    QList<SourceEntry> out;
    GstDeviceProvider *provider = gst_device_provider_factory_get_by_name("v4l2deviceprovider");
    if (!provider)
        return out;
    GList *devices = gst_device_provider_get_devices(provider);
    for (GList *l = devices; l; l = l->next) {
        GstDevice *dev = GST_DEVICE(l->data);
        if (!gst_device_has_classes(dev, "Video/Source"))
            continue;
        GstStructure *props = gst_device_get_properties(dev);
        const char *path = props ? gst_structure_get_string(props, "device.path") : nullptr;
        if (!path)
            path = props ? gst_structure_get_string(props, "api.v4l2.path") : nullptr;
        SourceEntry e;
        e.kind = QStringLiteral("camera");
        e.id = QString::fromUtf8(path ? path : "");
        gchar *name = gst_device_get_display_name(dev);
        e.name = QString::fromUtf8(name);
        g_free(name);
        GstCaps *caps = gst_device_get_caps(dev);
        const bool ok = caps && bestMode(caps, &e.mode);
        if (caps)
            gst_caps_unref(caps);
        if (props)
            gst_structure_free(props);
        if (e.id.isEmpty() || !ok)
            continue; // a metadata node, or one that offers no picture
        const double fps = e.mode.fps();
        e.detail = QStringLiteral("%1×%2 at %3 fps").arg(e.mode.width).arg(e.mode.height).arg(std::abs(fps - std::round(fps)) < 0.005 ? QString::number(int(std::round(fps))) : QString::number(fps, 'f', 2));
        out << e;
    }
    g_list_free_full(devices, gst_object_unref);
    gst_object_unref(provider);
    return out;
}

QList<SourceEntry> SourceCatalog::microphones()
{
    QList<SourceEntry> out;
    const QJsonDocument doc = QJsonDocument::fromJson(run(QStringLiteral("pactl"), {QStringLiteral("-f"), QStringLiteral("json"), QStringLiteral("list"), QStringLiteral("sources")}));
    const QString fallback = QString::fromUtf8(run(QStringLiteral("pactl"), {QStringLiteral("get-default-source")})).trimmed();
    for (const QJsonValue &v : doc.array()) {
        const QJsonObject o = v.toObject();
        const QString id = o.value("name").toString();
        // A monitor is a copy of what a speaker plays: that is system audio, not a microphone.
        if (id.isEmpty() || !o.value("monitor_source").toString().isEmpty() || id.endsWith(QLatin1String(".monitor")))
            continue;
        SourceEntry e;
        e.kind = QStringLiteral("microphone");
        e.id = id;
        e.name = o.value("description").toString(id);
        e.channels = std::clamp(o.value("channel_map").toString().split(QLatin1Char(','), Qt::SkipEmptyParts).size(), qsizetype(1), qsizetype(2));
        e.detail = e.channels == 1 ? QStringLiteral("mono") : QStringLiteral("stereo");
        if (id == fallback)
            out.prepend(e); // the system's chosen input comes first
        else
            out << e;
    }
    return out;
}

SourceEntry SourceCatalog::systemAudio()
{
    SourceEntry e;
    e.kind = QStringLiteral("systemAudio");
    // Whatever the default output is when recording starts.
    e.id = QStringLiteral("@DEFAULT_MONITOR@");
    e.name = QStringLiteral("System audio");
    const QString sink = QString::fromUtf8(run(QStringLiteral("pactl"), {QStringLiteral("get-default-sink")})).trimmed();
    if (!sink.isEmpty())
        e.detail = QStringLiteral("what %1 plays").arg(sink);
    return e;
}

static QJsonDocument hyprctl(const QString &what)
{
    if (qEnvironmentVariableIsEmpty("HYPRLAND_INSTANCE_SIGNATURE"))
        return {};
    return QJsonDocument::fromJson(run(QStringLiteral("hyprctl"), {QStringLiteral("-j"), what}));
}

QList<SourceEntry> SourceCatalog::displays()
{
    QList<SourceEntry> out;
    for (const QJsonValue &v : hyprctl(QStringLiteral("monitors")).array()) {
        const QJsonObject o = v.toObject();
        SourceEntry e;
        e.kind = QStringLiteral("display");
        e.id = o.value("name").toString();
        const QString model = o.value("description").toString();
        e.name = model.isEmpty() ? e.id : QStringLiteral("%1 (%2)").arg(model, e.id);
        e.detail = QStringLiteral("%1×%2 at %3 Hz").arg(o.value("width").toInt()).arg(o.value("height").toInt()).arg(int(std::round(o.value("refreshRate").toDouble())));
        out << e;
    }
    return out;
}

QList<SourceEntry> SourceCatalog::windows()
{
    QList<SourceEntry> out;
    for (const QJsonValue &v : hyprctl(QStringLiteral("clients")).array()) {
        const QJsonObject o = v.toObject();
        if (!o.value("mapped").toBool(true) || o.value("title").toString().isEmpty())
            continue;
        SourceEntry e;
        e.kind = QStringLiteral("window");
        e.id = o.value("address").toString();
        e.name = o.value("class").toString();
        e.detail = o.value("title").toString();
        out << e;
    }
    return out;
}

QList<SourceEntry> SourceCatalog::all()
{
    QList<SourceEntry> out = displays();
    out << cameras() << microphones() << systemAudio() << windows();
    return out;
}

bool SourceCatalog::match(const QList<SourceEntry> &entries, const QString &name, SourceEntry *found, QString *error)
{
    const QString want = name.trimmed();
    for (const SourceEntry &e : entries)
        if (e.name.compare(want, Qt::CaseInsensitive) == 0 || e.id == want) {
            *found = e;
            return true;
        }
    QList<SourceEntry> hits;
    for (const SourceEntry &e : entries)
        if (e.name.contains(want, Qt::CaseInsensitive) || e.id.contains(want, Qt::CaseInsensitive))
            hits << e;
    if (hits.size() == 1) {
        *found = hits.first();
        return true;
    }
    if (error) {
        QStringList names;
        for (const SourceEntry &e : hits.isEmpty() ? entries : hits)
            names << e.name;
        *error = hits.isEmpty()
            ? QStringLiteral("nothing called \"%1\". There is: %2").arg(want, names.isEmpty() ? QStringLiteral("nothing connected") : names.join(QStringLiteral(", ")))
            : QStringLiteral("\"%1\" matches several: %2").arg(want, names.join(QStringLiteral(", ")));
    }
    return false;
}

bool SourceCatalog::resolveCamera(const QString &id, const QString &name, SourceEntry *found)
{
    const QList<SourceEntry> list = cameras();
    // The name is the better witness: /dev/videoN changes when cameras are plugged in a different order.
    for (const SourceEntry &e : list)
        if (e.name == name && e.id == id) {
            *found = e;
            return true;
        }
    for (const SourceEntry &e : list)
        if (!name.isEmpty() && e.name == name) {
            *found = e;
            return true;
        }
    for (const SourceEntry &e : list)
        if (name.isEmpty() && e.id == id) {
            *found = e;
            return true;
        }
    return false;
}

bool SourceCatalog::resolveMicrophone(const QString &id, const QString &name, SourceEntry *found)
{
    const QList<SourceEntry> list = microphones();
    for (const SourceEntry &e : list)
        if (e.id == id) {
            *found = e;
            return true;
        }
    for (const SourceEntry &e : list)
        if (!name.isEmpty() && e.name == name) {
            *found = e;
            return true;
        }
    return false;
}
