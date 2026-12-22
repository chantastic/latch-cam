#include "recorder.h"

#include "drift.h"
#include "wavwriter.h"

#include <QDateTime>
#include <QFileInfo>
#include <QJsonArray>
#include <QMap>
#include <QThread>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <vector>

#include <gst/app/gstappsink.h>
#include <gst/app/gstappsrc.h>
#include <gst/gst.h>
#include <gst/video/video.h>

namespace {

constexpr double kLeadSeconds = 0.5; // a take's origin is this far in the future, so no source misses it

bool hasProperty(GstElement *e, const char *name) { return g_object_class_find_property(G_OBJECT_GET_CLASS(e), name) != nullptr; }

void setArg(GstElement *e, const char *name, const QString &value)
{
    if (e && hasProperty(e, name))
        gst_util_set_object_arg(G_OBJECT(e), name, value.toUtf8().constData());
}

GstElement *make(const char *factory, const QString &name = QString())
{
    return gst_element_factory_make(factory, name.isEmpty() ? nullptr : name.toUtf8().constData());
}

bool exists(const char *factory)
{
    GstElementFactory *f = gst_element_factory_find(factory);
    if (!f)
        return false;
    gst_object_unref(f);
    return true;
}

struct VSrc {
    QString key;
    bool camera = true;
    GstElement *tee = nullptr;
    std::atomic<gint64> lastRt{-1};
    std::atomic<qint64> frames{0};
    std::atomic<int> width{0}, height{0};
    // The preview branch, when on.
    GstElement *previewBin = nullptr;
    GstPad *previewTeePad = nullptr;
    // A one-shot grab of the next frame, for previewJpeg.
    std::mutex grabMutex;
    std::condition_variable grabCv;
    bool grabWanted = false;
    GstSample *grabbed = nullptr;
    // For the frame rate in health().
    qint64 healthFrames = 0;
    double healthAt = 0;
    Recorder *owner = nullptr;
    // A shared screen's frames carry PipeWire's time, not ours: they are stamped with the recorder's clock as they
    // arrive. A camera's frames keep the driver's capture time, which is closer to when the light hit the sensor.
    bool restamp = false;
    Recorder::Private *p = nullptr;
};

struct ASrc {
    QString key;
    Recorder::Private *p = nullptr;
    std::mutex m;
    std::condition_variable cv;
    std::unique_ptr<DriftCorrector> corr;
    int channels = 0;
    std::atomic<gint64> lastRt{-1};
    WavWriter wav;
    bool wavOn = false;
    QString wavPath;
    QList<GstElement *> appsrcs;
    qint64 pushed = 0;
    bool taking = false;
    bool finished = false;
    float peak = 0;     // since the last health()
    float takePeak = 0; // loudest sample of the take
    std::vector<float> scratch;
};

struct Movie {
    MovieOutput spec;
    VSrc *src = nullptr;
    GstElement *bin = nullptr, *queue = nullptr, *rate = nullptr;
    GstPad *teePad = nullptr, *sinkPad = nullptr;
    GstSegment seg;
    bool haveSeg = false;
    std::atomic<gint64> t0{0}, t1{-1};
    std::atomic<qint64> framesIn{0}, framesOut{0};
    int outW = 0, outH = 0;
    GstVideoTimeCode *tc = nullptr;
    std::mutex m;
    std::condition_variable cv;
    bool eos = false;
    bool eosSent = false;
    QMap<QString, GstElement *> audio;
    QString encoder;
};

} // namespace

struct Recorder::Private {
    Recorder *q = nullptr;
    GstElement *pipeline = nullptr;
    GstClock *clock = nullptr;
    QList<VSrc *> videos;
    QList<ASrc *> audios;
    QList<Movie *> movies;
    bool recording = false;
    double origin = 0;
    int fpsN = 30, fpsD = 1;
    mutable std::mutex problemsMutex;
    QStringList problemList;

    double now() const
    {
        if (!pipeline || !clock)
            return 0;
        const GstClockTime t = gst_clock_get_time(clock);
        const GstClockTime base = gst_element_get_base_time(pipeline);
        return t > base ? double(t - base) / GST_SECOND : 0;
    }
    gint64 nowNs() const { return gint64(now() * GST_SECOND); }

    void problem(const QString &text)
    {
        std::lock_guard<std::mutex> lock(problemsMutex);
        if (!problemList.contains(text))
            problemList << text;
    }
    VSrc *video(const QString &key) const
    {
        for (VSrc *v : videos)
            if (v->key == key)
                return v;
        return nullptr;
    }
    ASrc *audio(const QString &key) const
    {
        for (ASrc *a : audios)
            if (a->key == key)
                return a;
        return nullptr;
    }
    void finishAudio(ASrc *a);
    bool buildMovie(Movie *m, QString *error);
    void removeMovie(Movie *m);
};

namespace {

// ---- sources ----------------------------------------------------------------------------------------------------

GstPadProbeReturn onSourceData(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *v = static_cast<VSrc *>(user);
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
        if (GST_EVENT_TYPE(ev) == GST_EVENT_CAPS) {
            GstCaps *caps = nullptr;
            gst_event_parse_caps(ev, &caps);
            GstVideoInfo vi;
            if (caps && gst_video_info_from_caps(&vi, caps)) {
                v->width = GST_VIDEO_INFO_WIDTH(&vi);
                v->height = GST_VIDEO_INFO_HEIGHT(&vi);
            }
        }
        return GST_PAD_PROBE_OK;
    }
    v->frames++;
    if (v->restamp) {
        GstBuffer *stamped = gst_buffer_make_writable(GST_PAD_PROBE_INFO_BUFFER(info));
        GST_BUFFER_PTS(stamped) = guint64(v->p->nowNs());
        GST_BUFFER_DTS(stamped) = GST_CLOCK_TIME_NONE;
        GST_PAD_PROBE_INFO_DATA(info) = stamped;
    }
    v->lastRt = GST_BUFFER_PTS_IS_VALID(GST_PAD_PROBE_INFO_BUFFER(info)) ? gint64(GST_BUFFER_PTS(GST_PAD_PROBE_INFO_BUFFER(info))) : 0;
    std::unique_lock<std::mutex> lock(v->grabMutex);
    if (v->grabWanted) {
        v->grabWanted = false;
        GstPad *sink = gst_element_get_static_pad(v->tee, "sink");
        GstCaps *caps = gst_pad_get_current_caps(sink);
        gst_object_unref(sink);
        v->grabbed = gst_sample_new(GST_PAD_PROBE_INFO_BUFFER(info), caps, nullptr, nullptr);
        if (caps)
            gst_caps_unref(caps);
        v->grabCv.notify_all();
    }
    return GST_PAD_PROBE_OK;
}

// A branch joining or leaving the tee asks upstream to renegotiate. Every branch converts for itself, so the source
// never needs to change format, and a shared screen that is asked to stalls: the request stops here.
GstPadProbeReturn onSourceUpstream(GstPad *, GstPadProbeInfo *info, gpointer)
{
    return GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_RECONFIGURE ? GST_PAD_PROBE_DROP : GST_PAD_PROBE_OK;
}

GstFlowReturn onAudioSample(GstAppSink *sink, gpointer user)
{
    auto *a = static_cast<ASrc *>(user);
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample)
        return GST_FLOW_OK;
    const double arrival = a->p->now();
    GstBuffer *buf = gst_sample_get_buffer(sample);
    GstCaps *caps = gst_sample_get_caps(sample);
    int channels = 2;
    if (caps)
        gst_structure_get_int(gst_caps_get_structure(caps, 0), "channels", &channels);
    GstMapInfo map;
    if (buf && gst_buffer_map(buf, &map, GST_MAP_READ)) {
        const int frames = int(map.size / (sizeof(float) * size_t(channels)));
        std::unique_lock<std::mutex> lock(a->m);
        if (!a->corr || a->channels != channels) {
            a->corr = std::make_unique<DriftCorrector>(channels);
            a->channels = channels;
        }
        a->corr->push(reinterpret_cast<const float *>(map.data), frames, arrival);
        const float peak = a->corr->takePeak();
        a->peak = std::max(a->peak, peak);
        a->lastRt = gint64(arrival * GST_SECOND);
        if (a->taking && !a->finished) {
            a->takePeak = std::max(a->takePeak, peak);
            a->scratch.clear();
            const int made = a->corr->pull(a->scratch);
            if (made > 0) {
                if (a->wavOn && !a->wav.write(a->scratch.data(), made))
                    a->p->problem(QStringLiteral("%1: can't write %2: %3").arg(a->key, QFileInfo(a->wavPath).fileName(), a->wav.error()));
                for (GstElement *src : a->appsrcs) {
                    const gsize bytes = size_t(made) * size_t(channels) * sizeof(float);
                    GstBuffer *out = gst_buffer_new_allocate(nullptr, bytes, nullptr);
                    gst_buffer_fill(out, 0, a->scratch.data(), bytes);
                    GST_BUFFER_PTS(out) = gst_util_uint64_scale(guint64(a->pushed), GST_SECOND, DriftCorrector::kRate);
                    GST_BUFFER_DURATION(out) = gst_util_uint64_scale(guint64(made), GST_SECOND, DriftCorrector::kRate);
                    gst_app_src_push_buffer(GST_APP_SRC(src), out);
                }
                a->pushed += made;
            }
            if (a->corr->finished())
                a->p->finishAudio(a);
        }
        gst_buffer_unmap(buf, &map);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

// ---- a movie's branch -------------------------------------------------------------------------------------------

// Everything before the take's origin is dropped, and what follows is stamped from zero, so the movie's first frame
// is the origin whatever the source's own clock says.
GstPadProbeReturn onMovieInput(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *m = static_cast<Movie *>(user);
    if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) {
        GstEvent *ev = GST_PAD_PROBE_INFO_EVENT(info);
        if (GST_EVENT_TYPE(ev) == GST_EVENT_SEGMENT) {
            gst_event_copy_segment(ev, &m->seg);
            m->haveSeg = true;
            GstSegment plain;
            gst_segment_init(&plain, GST_FORMAT_TIME);
            GstEvent *fresh = gst_event_new_segment(&plain);
            gst_event_set_seqnum(fresh, gst_event_get_seqnum(ev));
            gst_event_unref(ev);
            GST_PAD_PROBE_INFO_DATA(info) = fresh;
        }
        return GST_PAD_PROBE_OK;
    }
    GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
    if (!GST_BUFFER_PTS_IS_VALID(buf))
        return GST_PAD_PROBE_DROP;
    gint64 rt = gint64(GST_BUFFER_PTS(buf));
    if (!m->src->restamp && m->haveSeg && m->seg.format == GST_FORMAT_TIME) {
        const guint64 r = gst_segment_to_running_time(&m->seg, GST_FORMAT_TIME, GST_BUFFER_PTS(buf));
        if (r == GST_CLOCK_TIME_NONE)
            return GST_PAD_PROBE_DROP;
        rt = gint64(r);
    }
    const gint64 t0 = m->t0, t1 = m->t1;
    if (rt < t0 || (t1 >= 0 && rt >= t1))
        return GST_PAD_PROBE_DROP;
    buf = gst_buffer_make_writable(buf);
    GST_BUFFER_PTS(buf) = guint64(rt - t0);
    GST_BUFFER_DTS(buf) = GST_CLOCK_TIME_NONE;
    GST_PAD_PROBE_INFO_DATA(info) = buf;
    m->framesIn++;
    return GST_PAD_PROBE_OK;
}

// Frames leave the pacer on exact 1/fps slots. Each gets its timecode here, counted from the take's start timecode.
GstPadProbeReturn onPacedFrame(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    auto *m = static_cast<Movie *>(user);
    GstBuffer *buf = gst_buffer_make_writable(GST_PAD_PROBE_INFO_BUFFER(info));
    GST_PAD_PROBE_INFO_DATA(info) = buf;
    if (m->tc) {
        GstVideoTimeCode *tc = gst_video_time_code_copy(m->tc);
        gst_video_time_code_add_frames(tc, m->framesOut);
        gst_buffer_add_video_time_code_meta(buf, tc);
        gst_video_time_code_free(tc);
    }
    m->framesOut++;
    return GST_PAD_PROBE_OK;
}

GstPadProbeReturn onMovieEnd(GstPad *, GstPadProbeInfo *info, gpointer user)
{
    if (GST_EVENT_TYPE(GST_PAD_PROBE_INFO_EVENT(info)) == GST_EVENT_EOS) {
        auto *m = static_cast<Movie *>(user);
        std::lock_guard<std::mutex> lock(m->m);
        m->eos = true;
        m->cv.notify_all();
    }
    return GST_PAD_PROBE_OK;
}

// Runs when no buffer is passing: the one safe moment to end a branch that hangs off a live tee.
GstPadProbeReturn onDetachMovie(GstPad *pad, GstPadProbeInfo *, gpointer user)
{
    auto *m = static_cast<Movie *>(user);
    if (!m->eosSent) {
        m->eosSent = true;
        gst_pad_unlink(pad, m->sinkPad);
        gst_pad_send_event(m->sinkPad, gst_event_new_eos());
    }
    return GST_PAD_PROBE_REMOVE;
}

GstPadProbeReturn onDetachPreview(GstPad *pad, GstPadProbeInfo *, gpointer user)
{
    GstPad *peer = gst_pad_get_peer(pad);
    if (peer) {
        gst_pad_unlink(pad, peer);
        gst_object_unref(peer);
    }
    auto *done = static_cast<std::atomic<bool> *>(user);
    *done = true;
    return GST_PAD_PROBE_REMOVE;
}

GstFlowReturn onPreviewSample(GstAppSink *sink, gpointer user)
{
    auto *v = static_cast<VSrc *>(user);
    GstSample *sample = gst_app_sink_pull_sample(sink);
    if (!sample)
        return GST_FLOW_OK;
    GstVideoInfo vi;
    GstCaps *caps = gst_sample_get_caps(sample);
    GstVideoFrame frame;
    if (caps && gst_video_info_from_caps(&vi, caps) && gst_video_frame_map(&frame, &vi, gst_sample_get_buffer(sample), GST_MAP_READ)) {
        const int w = GST_VIDEO_FRAME_WIDTH(&frame), h = GST_VIDEO_FRAME_HEIGHT(&frame);
        const int stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
        QByteArray rgba(w * h * 4, Qt::Uninitialized);
        const auto *srcp = static_cast<const char *>(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0));
        for (int y = 0; y < h; ++y)
            memcpy(rgba.data() + y * w * 4, srcp + y * stride, size_t(w) * 4);
        gst_video_frame_unmap(&frame);
        emit v->owner->previewFrame(v->key, rgba, w, h);
    }
    gst_sample_unref(sample);
    return GST_FLOW_OK;
}

struct EncoderChoice {
    const char *factory;
    const char *parser;
    const char *caps;
};

QList<EncoderChoice> encodersFor(const QString &codec)
{
    if (codec == QLatin1String("h264"))
        return {{"nvh264enc", "h264parse", "video/x-h264,stream-format=avc,alignment=au"},
                {"vah264enc", "h264parse", "video/x-h264,stream-format=avc,alignment=au"},
                {"vaapih264enc", "h264parse", "video/x-h264,stream-format=avc,alignment=au"},
                {"x264enc", "h264parse", "video/x-h264,stream-format=avc,alignment=au"},
                {"openh264enc", "h264parse", "video/x-h264,stream-format=avc,alignment=au"}};
    if (codec.startsWith(QLatin1String("prores")))
        return {{"avenc_prores_ks", nullptr, nullptr}};
    return {{"nvh265enc", "h265parse", "video/x-h265,stream-format=hvc1,alignment=au"},
            {"vah265enc", "h265parse", "video/x-h265,stream-format=hvc1,alignment=au"},
            {"vaapih265enc", "h265parse", "video/x-h265,stream-format=hvc1,alignment=au"},
            {"x265enc", "h265parse", "video/x-h265,stream-format=hvc1,alignment=au"}};
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------

void Recorder::initGStreamer()
{
    static bool done = false;
    if (!done) {
        gst_init(nullptr, nullptr);
        done = true;
    }
}

QString Recorder::encoderFor(const QString &codec, bool)
{
    initGStreamer();
    for (const EncoderChoice &c : encodersFor(codec))
        if (exists(c.factory))
            return QString::fromLatin1(c.factory);
    return QString();
}

Recorder::Recorder(QObject *parent) : QObject(parent), d(new Private)
{
    d->q = this;
    initGStreamer();
}

Recorder::~Recorder() { close(); }

bool Recorder::isOpen() const { return d->pipeline != nullptr; }
bool Recorder::isRecording() const { return d->recording; }
double Recorder::now() const { return d->now(); }
double Recorder::elapsed() const { return d->recording ? std::max(0.0, d->now() - d->origin) : 0; }

QStringList Recorder::problems() const
{
    std::lock_guard<std::mutex> lock(d->problemsMutex);
    return d->problemList;
}

static GstBusSyncReply onBusMessage(GstBus *, GstMessage *msg, gpointer user)
{
    auto *p = static_cast<Recorder::Private *>(user);
    if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR || GST_MESSAGE_TYPE(msg) == GST_MESSAGE_WARNING) {
        GError *err = nullptr;
        gchar *debug = nullptr;
        const bool isError = GST_MESSAGE_TYPE(msg) == GST_MESSAGE_ERROR;
        if (isError)
            gst_message_parse_error(msg, &err, &debug);
        else
            gst_message_parse_warning(msg, &err, &debug);
        // Which source or movie it came from: walk up to the element named after it.
        QString owner;
        for (GstObject *o = GST_MESSAGE_SRC(msg); o; o = GST_OBJECT_PARENT(o)) {
            const QString name = QString::fromUtf8(GST_OBJECT_NAME(o));
            if (name.contains(QLatin1Char(':'))) {
                owner = name.section(QLatin1Char(':'), 1);
                break;
            }
        }
        const QString text = QString::fromUtf8(err ? err->message : "unknown error");
        if (isError) {
            p->problem(owner.isEmpty() ? text : QStringLiteral("%1: %2").arg(owner, text));
            QMetaObject::invokeMethod(p->q, [p, owner, text] { emit p->q->sourceFailed(owner, text); }, Qt::QueuedConnection);
        }
        if (qEnvironmentVariableIsSet("LATCH_DEBUG"))
            qWarning("gstreamer %s from %s: %s (%s)", isError ? "error" : "warning", qPrintable(owner), qPrintable(text), debug ? debug : "");
        g_clear_error(&err);
        g_free(debug);
    }
    gst_message_unref(msg);
    return GST_BUS_DROP;
}

bool Recorder::open(const QList<VideoInput> &videos, const QList<AudioInput> &audios, QString *error)
{
    close();
    d->pipeline = gst_pipeline_new("latch");
    d->clock = gst_system_clock_obtain();
    // One clock for everything: the system's monotonic clock, never a sound card's.
    gst_pipeline_use_clock(GST_PIPELINE(d->pipeline), d->clock);
    GstBus *bus = gst_element_get_bus(d->pipeline);
    gst_bus_set_sync_handler(bus, onBusMessage, d.get(), nullptr);
    gst_object_unref(bus);
    {
        std::lock_guard<std::mutex> lock(d->problemsMutex);
        d->problemList.clear();
    }

    auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        close();
        return false;
    };

    for (const VideoInput &in : videos) {
        auto *v = new VSrc;
        v->key = in.key;
        v->camera = in.camera;
        v->owner = this;
        v->p = d.get();
        v->restamp = !in.camera && in.testPattern.isEmpty();
        d->videos << v;
        const QString tag = QStringLiteral(":") + in.key;
        GstElement *src = nullptr, *decode = nullptr;
        GstCaps *caps = nullptr;
        if (!in.testPattern.isEmpty()) {
            src = make("videotestsrc", "vsrc" + tag);
            g_object_set(src, "is-live", TRUE, nullptr);
            setArg(src, "pattern", in.testPattern);
            caps = gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT, in.width ? in.width : 1280, "height", G_TYPE_INT, in.height ? in.height : 720,
                                       "framerate", GST_TYPE_FRACTION, in.fpsN ? in.fpsN : 30, in.fpsD, nullptr);
        } else if (in.camera) {
            src = make("v4l2src", "vsrc" + tag);
            if (!src)
                return fail(QStringLiteral("GStreamer's v4l2src is missing (install gst-plugins-good)"));
            g_object_set(src, "device", in.device.toUtf8().constData(), nullptr);
            if (in.width > 0) {
                caps = gst_caps_new_simple(in.mjpeg ? "image/jpeg" : "video/x-raw", "width", G_TYPE_INT, in.width, "height", G_TYPE_INT, in.height, nullptr);
                if (in.fpsN > 0)
                    gst_caps_set_simple(caps, "framerate", GST_TYPE_FRACTION, in.fpsN, in.fpsD, nullptr);
            }
            if (in.mjpeg)
                decode = make("jpegdec");
        } else {
            src = make("pipewiresrc", "vsrc" + tag);
            if (!src)
                return fail(QStringLiteral("GStreamer's pipewiresrc is missing (install gst-plugin-pipewire)"));
            g_object_set(src, "path", QString::number(in.pipewireNode).toUtf8().constData(), "do-timestamp", TRUE, nullptr);
            if (in.pipewireFd >= 0) // the portal's own connection; without one, the session's PipeWire
                g_object_set(src, "fd", in.pipewireFd, nullptr);
            // A screen that doesn't change sends nothing; ask for the last frame again so every 1/30 s has one.
            if (hasProperty(src, "keepalive-time"))
                g_object_set(src, "keepalive-time", 33, nullptr);
            if (hasProperty(src, "always-copy"))
                g_object_set(src, "always-copy", TRUE, nullptr);
        }
        GstElement *filter = make("capsfilter");
        if (caps) {
            g_object_set(filter, "caps", caps, nullptr);
            gst_caps_unref(caps);
        }
        GstElement *convert = make("videoconvert");
        v->tee = make("tee", "vtee" + tag);
        g_object_set(v->tee, "allow-not-linked", TRUE, nullptr);
        gst_bin_add_many(GST_BIN(d->pipeline), src, filter, convert, v->tee, nullptr);
        bool ok = gst_element_link(src, filter);
        if (decode) {
            gst_bin_add(GST_BIN(d->pipeline), decode);
            ok = ok && gst_element_link_many(filter, decode, convert, v->tee, nullptr);
        } else {
            ok = ok && gst_element_link_many(filter, convert, v->tee, nullptr);
        }
        if (!ok)
            return fail(QStringLiteral("can't set up %1").arg(in.key));
        GstPad *sink = gst_element_get_static_pad(v->tee, "sink");
        gst_pad_add_probe(sink, GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM), onSourceData, v, nullptr);
        gst_pad_add_probe(sink, GST_PAD_PROBE_TYPE_EVENT_UPSTREAM, onSourceUpstream, nullptr, nullptr);
        gst_object_unref(sink);
    }

    for (const AudioInput &in : audios) {
        auto *a = new ASrc;
        a->key = in.key;
        a->p = d.get();
        d->audios << a;
        const QString tag = QStringLiteral(":") + in.key;
        GstElement *src = nullptr;
        if (in.test) {
            src = make("audiotestsrc", "asrc" + tag);
            g_object_set(src, "is-live", TRUE, "samplesperbuffer", 480, nullptr);
            setArg(src, "wave", QStringLiteral("ticks"));
        } else {
            src = make("pulsesrc", "asrc" + tag);
            if (!src)
                return fail(QStringLiteral("GStreamer's pulsesrc is missing (install gst-plugins-good)"));
            g_object_set(src, "device", in.device.toUtf8().constData(), "provide-clock", FALSE, "client-name", "Latch Cam",
                         "latency-time", gint64(10000), "buffer-time", gint64(200000), nullptr);
            // The sound card's own sample count, untouched: the drift corrector does the slaving.
            setArg(src, "slave-method", QStringLiteral("none"));
        }
        GstElement *convert = make("audioconvert");
        GstElement *resample = make("audioresample");
        GstElement *filter = make("capsfilter");
        GstCaps *caps = gst_caps_from_string(in.channels == 1
                ? "audio/x-raw,format=F32LE,rate=48000,layout=interleaved,channels=1"
                : "audio/x-raw,format=F32LE,rate=48000,layout=interleaved,channels=2");
        g_object_set(filter, "caps", caps, nullptr);
        gst_caps_unref(caps);
        GstElement *sink = make("appsink", "asink" + tag);
        g_object_set(sink, "sync", FALSE, "async", FALSE, "max-buffers", 200, nullptr);
        GstAppSinkCallbacks cb = {};
        cb.new_sample = onAudioSample;
        gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cb, a, nullptr);
        gst_bin_add_many(GST_BIN(d->pipeline), src, convert, resample, filter, sink, nullptr);
        if (!gst_element_link_many(src, convert, resample, filter, sink, nullptr))
            return fail(QStringLiteral("can't set up %1").arg(in.key));
    }

    if (gst_element_set_state(d->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE) {
        QThread::msleep(100);
        const QStringList p = problems();
        return fail(p.isEmpty() ? QStringLiteral("the sources would not start") : p.join(QStringLiteral("; ")));
    }
    return true;
}

void Recorder::close()
{
    if (!d->pipeline)
        return;
    if (d->recording)
        stopTake();
    gst_element_set_state(d->pipeline, GST_STATE_NULL);
    GstBus *bus = gst_element_get_bus(d->pipeline);
    gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
    gst_object_unref(bus);
    for (VSrc *v : d->videos) {
        if (v->grabbed)
            gst_sample_unref(v->grabbed);
        delete v;
    }
    qDeleteAll(d->audios);
    d->videos.clear();
    d->audios.clear();
    gst_object_unref(d->pipeline);
    gst_object_unref(d->clock);
    d->pipeline = nullptr;
    d->clock = nullptr;
}

bool Recorder::waitReady(int timeoutMs, QStringList *missing)
{
    QStringList waiting;
    for (int waited = 0;; waited += 20) {
        waiting.clear();
        for (VSrc *v : d->videos)
            if (v->lastRt < 0 || v->width == 0)
                waiting << v->key;
        for (ASrc *a : d->audios)
            if (a->lastRt < 0)
                waiting << a->key;
        if (waiting.isEmpty() || waited >= timeoutMs)
            break;
        QThread::msleep(20);
    }
    if (missing)
        *missing = waiting;
    return waiting.isEmpty();
}

QSize Recorder::videoSize(const QString &key) const
{
    VSrc *v = d->video(key);
    return v ? QSize(v->width, v->height) : QSize();
}

// ---- takes ------------------------------------------------------------------------------------------------------

bool Recorder::Private::buildMovie(Movie *m, QString *error)
{
    const MovieOutput &s = m->spec;
    const QString tag = QStringLiteral(":") + QFileInfo(s.path).fileName();
    auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        return false;
    };

    // The picture: the source, cropped to its area, no wider than the long edge asked for, with even sides.
    const int srcW = m->src->width, srcH = m->src->height;
    QRect crop = s.crop.isEmpty() ? QRect(0, 0, srcW, srcH) : s.crop.intersected(QRect(0, 0, srcW, srcH));
    if (crop.width() < 16 || crop.height() < 16)
        return fail(QStringLiteral("%1: the area is outside the picture").arg(s.source));
    double scale = 1.0;
    const int longEdge = std::max(crop.width(), crop.height());
    if (s.maxLongEdge > 0 && longEdge > s.maxLongEdge)
        scale = double(s.maxLongEdge) / longEdge;
    m->outW = std::max(16, int(std::lround(crop.width() * scale)) & ~1);
    m->outH = std::max(16, int(std::lround(crop.height() * scale)) & ~1);

    const bool prores = s.codec.startsWith(QLatin1String("prores"));
    const EncoderChoice *choice = nullptr;
    const QList<EncoderChoice> choices = encodersFor(s.codec);
    for (const EncoderChoice &c : choices)
        if (exists(c.factory)) {
            choice = &c;
            break;
        }
    if (!choice)
        return fail(QStringLiteral("no %1 encoder is installed").arg(s.codec));
    m->encoder = QString::fromLatin1(choice->factory);

    m->bin = gst_bin_new(("movie" + tag).toUtf8().constData());
    m->queue = make("queue");
    g_object_set(m->queue, "max-size-buffers", 0, "max-size-bytes", 0, "max-size-time", guint64(3 * GST_SECOND), nullptr);
    m->rate = make("videorate");
    // Cropping wants a plain format, so a camera's 10-bit picture is converted first. With no area there is no crop.
    const bool cropping = crop != QRect(0, 0, srcW, srcH);
    GstElement *preCrop = make(cropping ? "videoconvert" : "identity");
    GstElement *cropEl = make(cropping ? "videocrop" : "identity");
    if (cropping) {
        GstElement *plain = make("capsfilter");
        GstCaps *pc = gst_caps_from_string("video/x-raw,format={BGRx,BGRA,RGBx,RGBA,NV12,I420}");
        g_object_set(plain, "caps", pc, nullptr);
        gst_caps_unref(pc);
        gst_bin_add(GST_BIN(m->bin), plain);
        g_object_set(cropEl, "left", crop.left(), "top", crop.top(), "right", std::max(0, srcW - crop.right() - 1),
                     "bottom", std::max(0, srcH - crop.bottom() - 1), nullptr);
        gst_bin_add_many(GST_BIN(m->bin), preCrop, cropEl, nullptr);
        gst_element_link_many(preCrop, plain, cropEl, nullptr);
    } else {
        gst_bin_add_many(GST_BIN(m->bin), preCrop, cropEl, nullptr);
        gst_element_link(preCrop, cropEl);
    }
    GstElement *convert = make("videoconvertscale");
    if (!convert)
        return fail(QStringLiteral("GStreamer's videoconvertscale is missing (install gst-plugins-base)"));
    GstElement *raw = make("capsfilter");
    const char *format = prores ? "I422_10LE" : (s.tenBit ? "P010_10LE" : "NV12");
    GstCaps *rawCaps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, format, "width", G_TYPE_INT, m->outW, "height", G_TYPE_INT, m->outH,
                                           "framerate", GST_TYPE_FRACTION, s.fpsN, s.fpsD, "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1,
                                           "colorimetry", G_TYPE_STRING, "bt709", nullptr);
    g_object_set(raw, "caps", rawCaps, nullptr);
    gst_caps_unref(rawCaps);

    GstElement *enc = make(choice->factory);
    const int gop = std::max(1, int(std::lround(2.0 * s.fpsN / s.fpsD))); // a key frame every 2 s, one per file fragment
    const QString name = m->encoder;
    if (name.startsWith(QLatin1String("nv"))) {
        g_object_set(enc, "bitrate", guint(s.bitrateKbps), "gop-size", gop, nullptr);
        setArg(enc, "rc-mode", QStringLiteral("vbr"));
        if (hasProperty(enc, "max-bitrate"))
            g_object_set(enc, "max-bitrate", guint(s.bitrateKbps * 3 / 2), nullptr);
        setArg(enc, "bframes", QStringLiteral("0"));
    } else if (name.startsWith(QLatin1String("va"))) {
        setArg(enc, "bitrate", QString::number(s.bitrateKbps));
        setArg(enc, "key-int-max", QString::number(gop));
        setArg(enc, "keyframe-period", QString::number(gop));
    } else if (name == QLatin1String("x264enc") || name == QLatin1String("x265enc")) {
        setArg(enc, "bitrate", QString::number(s.bitrateKbps));
        setArg(enc, "key-int-max", QString::number(gop));
        setArg(enc, "speed-preset", QStringLiteral("superfast"));
        setArg(enc, "tune", QStringLiteral("zerolatency"));
    } else if (name == QLatin1String("openh264enc")) {
        setArg(enc, "bitrate", QString::number(s.bitrateKbps * 1000));
        setArg(enc, "gop-size", QString::number(gop));
    } else if (prores) {
        setArg(enc, "profile", s.codec == QLatin1String("proresLT") ? QStringLiteral("1") : QStringLiteral("0"));
    }

    GstElement *mux = make("qtmux");
    // Written in 2 s fragments, so the file plays at every moment, even after a crash; turned into an ordinary movie
    // when the take ends.
    g_object_set(mux, "fragment-duration", 2000, nullptr);
    setArg(mux, "fragment-mode", QStringLiteral("first-moov-then-finalise"));
    GstElement *sink = make("filesink");
    g_object_set(sink, "location", s.path.toUtf8().constData(), "async", FALSE, "sync", FALSE, nullptr);

    gst_bin_add_many(GST_BIN(m->bin), m->queue, m->rate, convert, raw, enc, mux, sink, nullptr);
    bool ok = gst_element_link_many(m->queue, m->rate, preCrop, nullptr) && gst_element_link_many(cropEl, convert, raw, enc, nullptr);
    if (choice->parser) {
        GstElement *parser = make(choice->parser);
        GstElement *encoded = make("capsfilter");
        GstCaps *c = gst_caps_from_string(choice->caps);
        g_object_set(encoded, "caps", c, nullptr);
        gst_caps_unref(c);
        gst_bin_add_many(GST_BIN(m->bin), parser, encoded, nullptr);
        ok = ok && gst_element_link_many(enc, parser, encoded, nullptr);
        ok = ok && gst_element_link_pads(encoded, "src", mux, "video_%u");
    } else {
        ok = ok && gst_element_link_pads(enc, "src", mux, "video_%u");
    }
    ok = ok && gst_element_link(mux, sink);
    if (!ok)
        return fail(QStringLiteral("%1: can't connect the %2 encoder").arg(s.source, m->encoder));

    for (const QString &key : s.audio) {
        ASrc *a = audio(key);
        if (!a || a->channels == 0)
            continue;
        GstElement *src = make("appsrc");
        GstCaps *c = gst_caps_new_simple("audio/x-raw", "format", G_TYPE_STRING, "F32LE", "rate", G_TYPE_INT, DriftCorrector::kRate,
                                         "channels", G_TYPE_INT, a->channels, "layout", G_TYPE_STRING, "interleaved", nullptr);
        if (a->channels == 2)
            gst_caps_set_simple(c, "channel-mask", GST_TYPE_BITMASK, guint64(3), nullptr);
        g_object_set(src, "caps", c, "format", GST_FORMAT_TIME, "is-live", TRUE, "max-bytes", guint64(64 * 1024 * 1024), nullptr);
        gst_caps_unref(c);
        GstElement *aconv = make("audioconvert");
        GstElement *afilter = make("capsfilter");
        GstCaps *pcm = gst_caps_from_string("audio/x-raw,format=S24LE");
        g_object_set(afilter, "caps", pcm, nullptr);
        gst_caps_unref(pcm);
        GstElement *aq = make("queue");
        g_object_set(aq, "max-size-buffers", 0, "max-size-bytes", 0, "max-size-time", guint64(5 * GST_SECOND), nullptr);
        gst_bin_add_many(GST_BIN(m->bin), src, aconv, afilter, aq, nullptr);
        if (!gst_element_link_many(src, aconv, afilter, aq, nullptr) || !gst_element_link_pads(aq, "src", mux, "audio_%u"))
            return fail(QStringLiteral("%1: can't add %2's audio").arg(s.source, key));
        m->audio.insert(key, src);
    }

    GstPad *qsink = gst_element_get_static_pad(m->queue, "sink");
    gst_pad_add_probe(qsink, GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM), onMovieInput, m, nullptr);
    m->sinkPad = gst_ghost_pad_new("sink", qsink);
    gst_element_add_pad(m->bin, m->sinkPad);
    gst_object_unref(qsink);
    GstPad *paced = gst_element_get_static_pad(raw, "src");
    gst_pad_add_probe(paced, GST_PAD_PROBE_TYPE_BUFFER, onPacedFrame, m, nullptr);
    gst_object_unref(paced);
    GstPad *end = gst_element_get_static_pad(sink, "sink");
    gst_pad_add_probe(end, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, onMovieEnd, m, nullptr);
    gst_object_unref(end);
    return true;
}

void Recorder::Private::removeMovie(Movie *m)
{
    if (m->bin) {
        gst_element_set_state(m->bin, GST_STATE_NULL);
        if (GST_OBJECT_PARENT(m->bin))
            gst_bin_remove(GST_BIN(pipeline), m->bin);
        else
            gst_object_unref(m->bin);
    }
    if (m->teePad) {
        gst_element_release_request_pad(m->src->tee, m->teePad);
        gst_object_unref(m->teePad);
    }
    if (m->tc)
        gst_video_time_code_free(m->tc);
    delete m;
}

// Called with the source's lock held.
void Recorder::Private::finishAudio(ASrc *a)
{
    if (a->finished)
        return;
    a->finished = true;
    if (a->wavOn)
        a->wav.close();
    for (GstElement *src : a->appsrcs)
        gst_app_src_end_of_stream(GST_APP_SRC(src));
    a->cv.notify_all();
}

bool Recorder::startTake(const QList<MovieOutput> &movies, const QList<WavOutput> &wavs, TakeStart *start, QString *error)
{
    auto fail = [&](const QString &why) {
        if (error)
            *error = why;
        return false;
    };
    if (!d->pipeline)
        return fail(QStringLiteral("the recorder is not open"));
    if (d->recording)
        return fail(QStringLiteral("a take is already being recorded"));
    if (movies.isEmpty() && wavs.isEmpty())
        return fail(QStringLiteral("nothing to record: choose a source first"));
    QStringList missing;
    if (!waitReady(5000, &missing))
        return fail(QStringLiteral("no signal from %1").arg(missing.join(QStringLiteral(", "))));

    // The take's frame rate is its first movie's; the timecode counts in it.
    d->fpsN = movies.isEmpty() ? 30 : movies.first().fpsN;
    d->fpsD = movies.isEmpty() ? 1 : movies.first().fpsD;
    const int nominal = std::max(1, int(std::lround(double(d->fpsN) / d->fpsD)));

    // The origin: half a second from now, moved onto a frame of the time of day, so the timecode in the movies and
    // the time reference in the WAVs name the very same instant.
    double origin = d->now() + kLeadSeconds;
    QDateTime wall = QDateTime::currentDateTime().addMSecs(qint64(kLeadSeconds * 1000));
    const double msOfSecond = wall.time().msec();
    const double frameMs = 1000.0 / nominal;
    const double nextFrame = std::ceil(msOfSecond / frameMs) * frameMs;
    origin += (nextFrame - msOfSecond) / 1000.0;
    wall = wall.addMSecs(qint64(std::llround(nextFrame - msOfSecond)));
    int frame = int(std::lround(nextFrame / frameMs));
    if (frame >= nominal) {
        frame = 0; // rolled into the next second, which addMSecs has already done
    }
    const QTime tod = wall.time();
    const QString timecode = QStringLiteral("%1:%2:%3:%4").arg(tod.hour(), 2, 10, QLatin1Char('0')).arg(tod.minute(), 2, 10, QLatin1Char('0'))
                                 .arg(tod.second(), 2, 10, QLatin1Char('0')).arg(frame, 2, 10, QLatin1Char('0'));
    const quint64 framesSinceMidnight = quint64(tod.hour() * 3600 + tod.minute() * 60 + tod.second()) * quint64(nominal) + quint64(frame);
    const quint64 timeReference = framesSinceMidnight * quint64(DriftCorrector::kRate) * quint64(d->fpsD) / quint64(d->fpsN);
    const gint64 t0 = gint64(origin * GST_SECOND);

    QList<Movie *> built;
    auto undo = [&] {
        for (Movie *m : built)
            d->removeMovie(m);
    };
    for (const MovieOutput &spec : movies) {
        VSrc *v = d->video(spec.source);
        if (!v)
            return undo(), fail(QStringLiteral("no source called %1").arg(spec.source));
        auto *m = new Movie;
        built << m;
        m->spec = spec;
        m->src = v;
        m->t0 = t0;
        // The same instant, counted in this movie's own frames: frame 32 of 60 is frame 16 of 30.
        const int movieNominal = std::max(1, int(std::lround(double(spec.fpsN) / spec.fpsD)));
        const int movieFrame = std::min(movieNominal - 1, frame * movieNominal / nominal);
        m->tc = gst_video_time_code_new(guint(spec.fpsN), guint(spec.fpsD), nullptr, GST_VIDEO_TIME_CODE_FLAGS_NONE, guint(tod.hour()),
                                        guint(tod.minute()), guint(tod.second()), guint(movieFrame), 0);
        QString why;
        if (!d->buildMovie(m, &why))
            return undo(), fail(why);
    }

    // Audio first: its files are ready before any picture reaches the encoders.
    for (ASrc *a : d->audios) {
        std::lock_guard<std::mutex> lock(a->m);
        a->appsrcs.clear();
        a->wavOn = false;
        for (const WavOutput &w : wavs) {
            if (w.source != a->key)
                continue;
            QString why;
            if (!a->wav.open(w.path, a->channels, DriftCorrector::kRate, timeReference, a->key, &why))
                return undo(), fail(QStringLiteral("can't write %1: %2").arg(QFileInfo(w.path).fileName(), why));
            a->wavOn = true;
            a->wavPath = w.path;
        }
        for (Movie *m : built)
            if (m->audio.contains(a->key))
                a->appsrcs << m->audio.value(a->key);
        a->taking = a->wavOn || !a->appsrcs.isEmpty();
        a->finished = false;
        a->pushed = 0;
        a->takePeak = 0;
        if (a->taking)
            a->corr->setOrigin(origin);
    }

    for (Movie *m : built) {
        gst_bin_add(GST_BIN(d->pipeline), m->bin);
        gst_element_sync_state_with_parent(m->bin);
        m->teePad = gst_element_request_pad_simple(m->src->tee, "src_%u");
        if (!m->teePad || gst_pad_link(m->teePad, m->sinkPad) != GST_PAD_LINK_OK) {
            undo();
            return fail(QStringLiteral("%1: can't start its movie").arg(m->spec.source));
        }
    }
    d->movies = built;
    d->origin = origin;
    d->recording = true;
    if (start) {
        start->origin = origin;
        start->startedAt = wall;
        start->timecode = timecode;
        start->fpsN = d->fpsN;
        start->fpsD = d->fpsD;
    }
    return true;
}

QJsonObject Recorder::stopTake()
{
    QJsonObject report;
    if (!d->recording)
        return report;

    // End on a whole frame, and never before the origin.
    const double fps = double(d->fpsN) / d->fpsD;
    const double ran = std::max(d->now() - d->origin, 1.0 / fps);
    const double duration = std::ceil(ran * fps - 1e-6) / fps;
    const double end = d->origin + duration;
    const gint64 t1 = gint64(end * GST_SECOND);
    for (Movie *m : d->movies)
        m->t1 = t1;
    for (ASrc *a : d->audios) {
        std::lock_guard<std::mutex> lock(a->m);
        if (a->taking)
            a->corr->setEnd(end);
    }
    // Let the last frames and samples before the end arrive.
    while (d->now() < end + 0.12)
        QThread::msleep(5);

    for (Movie *m : d->movies)
        gst_pad_add_probe(m->teePad, GST_PAD_PROBE_TYPE_IDLE, onDetachMovie, m, nullptr);

    QJsonArray files;
    for (ASrc *a : d->audios) {
        std::unique_lock<std::mutex> lock(a->m);
        if (!a->taking)
            continue;
        if (!a->cv.wait_for(lock, std::chrono::seconds(2), [a] { return a->finished; })) {
            d->problem(QStringLiteral("%1 stopped sending sound before the take ended").arg(a->key));
            d->finishAudio(a);
        }
        const double wanted = duration * DriftCorrector::kRate;
        QJsonObject f{{"source", a->key}, {"kind", "audio"}, {"frames", qint64(a->pushed)}, {"seconds", double(a->pushed) / DriftCorrector::kRate},
                      {"driftPPM", std::round(a->corr->ppm() * 10) / 10}, {"peakDb", a->takePeak > 0 ? std::round(200 * std::log10(a->takePeak)) / 10 : -120.0}};
        if (a->wavOn)
            f.insert("name", QFileInfo(a->wavPath).fileName());
        if (a->corr->missingFrames() > 0) {
            f.insert("missingFrames", qint64(a->corr->missingFrames()));
            d->problem(QStringLiteral("%1 dropped out for %2 ms").arg(a->key).arg(a->corr->missingFrames() * 1000 / DriftCorrector::kRate));
        }
        if (double(a->pushed) < wanted - DriftCorrector::kRate / 10.0)
            d->problem(QStringLiteral("%1 is %2 s shorter than the take").arg(a->key).arg((wanted - a->pushed) / DriftCorrector::kRate, 0, 'f', 2));
        files << f;
        a->corr->clearOrigin();
        a->taking = false;
        a->appsrcs.clear();
    }

    for (Movie *m : d->movies) {
        {
            std::unique_lock<std::mutex> lock(m->m);
            // A movie that never got a frame has nothing to finish; don't wait long for it.
            if (!m->cv.wait_for(lock, std::chrono::seconds(m->framesOut > 0 ? 20 : 3), [m] { return m->eos; }))
                d->problem(QStringLiteral("%1 could not be finished cleanly").arg(QFileInfo(m->spec.path).fileName()));
        }
        guint64 dup = 0, drop = 0;
        g_object_get(m->rate, "duplicate", &dup, "drop", &drop, nullptr);
        const qint64 expected = qint64(std::llround(duration * m->spec.fpsN / m->spec.fpsD));
        QJsonObject f{{"source", m->spec.source}, {"kind", "video"}, {"name", QFileInfo(m->spec.path).fileName()},
                      {"frames", qint64(m->framesOut)}, {"captured", qint64(m->framesIn)}, {"repeated", qint64(dup)}, {"dropped", qint64(drop)},
                      {"width", m->outW}, {"height", m->outH}, {"encoder", m->encoder}, {"codec", m->spec.codec},
                      {"fps", double(m->spec.fpsN) / m->spec.fpsD}};
        if (m->framesOut == 0)
            d->problem(QStringLiteral("%1 has no picture: its source sent nothing").arg(QFileInfo(m->spec.path).fileName()));
        else if (std::llabs(m->framesOut - expected) > 2)
            d->problem(QStringLiteral("%1 has %2 frames, not the %3 the take should have").arg(QFileInfo(m->spec.path).fileName()).arg(qint64(m->framesOut)).arg(expected));
        files << f;
        d->removeMovie(m);
    }
    d->movies.clear();
    d->recording = false;

    report.insert("durationSeconds", duration);
    report.insert("files", files);
    report.insert("problems", QJsonArray::fromStringList(problems()));
    return report;
}

QJsonObject Recorder::health()
{
    QJsonObject out;
    const double t = d->now();
    QJsonArray videos;
    for (VSrc *v : d->videos) {
        const qint64 frames = v->frames;
        const double fps = v->healthAt > 0 && t > v->healthAt ? (frames - v->healthFrames) / (t - v->healthAt) : 0;
        v->healthFrames = frames;
        v->healthAt = t;
        QJsonObject o{{"source", v->key}, {"fps", std::round(fps * 10) / 10}, {"width", int(v->width)}, {"height", int(v->height)}};
        for (Movie *m : d->movies) {
            if (m->src != v)
                continue;
            guint64 level = 0;
            g_object_get(m->queue, "current-level-time", &level, nullptr);
            o.insert("backlogMs", qint64(level / GST_MSECOND));
            o.insert("frames", qint64(m->framesOut));
        }
        videos << o;
    }
    QJsonArray audios;
    for (ASrc *a : d->audios) {
        std::lock_guard<std::mutex> lock(a->m);
        const float peak = a->peak;
        a->peak = 0;
        audios << QJsonObject{{"source", a->key}, {"peakDb", peak > 0 ? std::round(200 * std::log10(peak)) / 10 : -120.0},
                              {"driftPPM", a->corr ? std::round(a->corr->ppm() * 10) / 10 : 0.0},
                              {"silent", a->lastRt < 0 || t - double(a->lastRt) / GST_SECOND > 1.0}};
    }
    out.insert("videos", videos);
    out.insert("audios", audios);
    out.insert("recording", d->recording);
    out.insert("seconds", elapsed());
    return out;
}

// ---- previews ---------------------------------------------------------------------------------------------------

QByteArray Recorder::previewJpeg(const QString &key, int maxHeight, QString *error)
{
    VSrc *v = d->video(key);
    if (!v) {
        if (error)
            *error = QStringLiteral("no source called %1").arg(key);
        return {};
    }
    GstSample *sample = nullptr;
    {
        std::unique_lock<std::mutex> lock(v->grabMutex);
        if (v->grabbed) {
            gst_sample_unref(v->grabbed);
            v->grabbed = nullptr;
        }
        v->grabWanted = true;
        v->grabCv.wait_for(lock, std::chrono::seconds(4), [v] { return v->grabbed != nullptr; });
        sample = v->grabbed;
        v->grabbed = nullptr;
        v->grabWanted = false;
    }
    if (!sample) {
        if (error)
            *error = QStringLiteral("no picture from %1").arg(key);
        return {};
    }
    GstCaps *to = gst_caps_new_empty_simple("image/jpeg");
    if (maxHeight > 0 && v->height > maxHeight) {
        const int w = (int(std::lround(double(v->width) * maxHeight / v->height))) & ~1;
        gst_caps_set_simple(to, "width", G_TYPE_INT, w, "height", G_TYPE_INT, maxHeight, nullptr);
    }
    GError *err = nullptr;
    GstSample *jpeg = gst_video_convert_sample(sample, to, 5 * GST_SECOND, &err);
    gst_caps_unref(to);
    gst_sample_unref(sample);
    QByteArray bytes;
    if (jpeg) {
        GstMapInfo map;
        GstBuffer *b = gst_sample_get_buffer(jpeg);
        if (gst_buffer_map(b, &map, GST_MAP_READ)) {
            bytes = QByteArray(reinterpret_cast<const char *>(map.data), int(map.size));
            gst_buffer_unmap(b, &map);
        }
        gst_sample_unref(jpeg);
    } else if (error) {
        *error = QString::fromUtf8(err ? err->message : "can't make a JPEG");
    }
    g_clear_error(&err);
    return bytes;
}

void Recorder::setPreview(const QString &key, bool on, int height)
{
    VSrc *v = d->video(key);
    if (!v || !d->pipeline || on == (v->previewBin != nullptr))
        return;
    if (!on) {
        std::atomic<bool> done{false};
        gst_pad_add_probe(v->previewTeePad, GST_PAD_PROBE_TYPE_IDLE, onDetachPreview, &done, nullptr);
        for (int i = 0; i < 200 && !done; ++i)
            QThread::msleep(5);
        gst_element_set_state(v->previewBin, GST_STATE_NULL);
        gst_bin_remove(GST_BIN(d->pipeline), v->previewBin);
        gst_element_release_request_pad(v->tee, v->previewTeePad);
        gst_object_unref(v->previewTeePad);
        v->previewBin = nullptr;
        v->previewTeePad = nullptr;
        return;
    }
    GstElement *bin = gst_bin_new(nullptr);
    GstElement *queue = make("queue");
    g_object_set(queue, "max-size-buffers", 1, nullptr);
    setArg(queue, "leaky", QStringLiteral("downstream"));
    GstElement *rate = make("videorate");
    g_object_set(rate, "drop-only", TRUE, "max-rate", 15, nullptr);
    GstElement *convert = make("videoconvertscale");
    GstElement *filter = make("capsfilter");
    GstCaps *caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGBA", "height", G_TYPE_INT, height,
                                        "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, nullptr);
    g_object_set(filter, "caps", caps, nullptr);
    gst_caps_unref(caps);
    GstElement *sink = make("appsink");
    g_object_set(sink, "sync", FALSE, "async", FALSE, "max-buffers", 1, "drop", TRUE, nullptr);
    GstAppSinkCallbacks cb = {};
    cb.new_sample = onPreviewSample;
    gst_app_sink_set_callbacks(GST_APP_SINK(sink), &cb, v, nullptr);
    gst_bin_add_many(GST_BIN(bin), queue, rate, convert, filter, sink, nullptr);
    gst_element_link_many(queue, rate, convert, filter, sink, nullptr);
    GstPad *qsink = gst_element_get_static_pad(queue, "sink");
    GstPad *ghost = gst_ghost_pad_new("sink", qsink);
    gst_element_add_pad(bin, ghost);
    gst_object_unref(qsink);
    gst_bin_add(GST_BIN(d->pipeline), bin);
    gst_element_sync_state_with_parent(bin);
    v->previewTeePad = gst_element_request_pad_simple(v->tee, "src_%u");
    gst_pad_link(v->previewTeePad, ghost);
    v->previewBin = bin;
}
