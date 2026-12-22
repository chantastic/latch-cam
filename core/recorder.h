#pragma once
// The recording engine: one GStreamer pipeline, one clock.
//
// Every source (camera, screen, mic, system audio) runs from the moment the recorder is opened, so previews and meters
// are live and a take starts at once. A take hangs an encoder and a file off each source, and all of them share one
// origin on the pipeline's clock: the first frame of every movie and the first sample of every WAV are that instant.
#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QRect>
#include <QSize>
#include <QString>
#include <QStringList>
#include <QTime>
#include <memory>

struct VideoInput {
    QString key;
    bool camera = true;
    QString device;      // camera: /dev/videoN
    int pipewireFd = -1; // screen: the portal's PipeWire connection and node
    quint32 pipewireNode = 0;
    int width = 0, height = 0; // camera mode; 0 lets the camera choose
    int fpsN = 0, fpsD = 1;
    bool mjpeg = false;
    QString testPattern; // for tests: a generated picture instead of a device
};

struct AudioInput {
    QString key;
    QString device;     // PulseAudio/PipeWire source name
    int channels = 2;
    bool test = false;  // for tests: a generated tone
};

struct MovieOutput {
    QString source; // key of a VideoInput
    QString path;
    QString codec = QStringLiteral("hevc"); // hevc, h264, proresProxy, proresLT
    int bitrateKbps = 20000;
    int fpsN = 30, fpsD = 1;
    int maxLongEdge = 3840; // 0: never scale
    bool tenBit = false;
    QRect crop;        // empty: the whole picture
    QStringList audio; // keys of AudioInputs to carry in the movie
};

struct WavOutput {
    QString source; // key of an AudioInput
    QString path;
};

struct TakeStart {
    double origin = 0;      // seconds on the recorder's clock
    QDateTime startedAt;    // the wall clock at the origin
    QString timecode;       // HH:MM:SS:FF
    int fpsN = 30, fpsD = 1;
};

class Recorder : public QObject {
    Q_OBJECT
public:
    explicit Recorder(QObject *parent = nullptr);
    ~Recorder() override;

    static void initGStreamer();
    // The encoder element that will be used for a codec on this machine, or an empty string if there is none.
    static QString encoderFor(const QString &codec, bool tenBit = false);

    bool open(const QList<VideoInput> &videos, const QList<AudioInput> &audios, QString *error);
    void close();
    bool isOpen() const;
    // Waits until every source has delivered something. `missing` lists the ones that have not.
    bool waitReady(int timeoutMs, QStringList *missing = nullptr);

    bool startTake(const QList<MovieOutput> &movies, const QList<WavOutput> &wavs, TakeStart *start, QString *error);
    // Finishes every file. Returns the take's report: duration, and per file what was written and what went wrong.
    QJsonObject stopTake();
    bool isRecording() const;
    double elapsed() const;

    // Live numbers for each source: frame rate, encoder backlog, audio peak, measured drift.
    QJsonObject health();
    QStringList problems() const;

    QSize videoSize(const QString &key) const;
    // One JPEG of what a video source sees now.
    QByteArray previewJpeg(const QString &key, int maxHeight, QString *error);
    // Turns a stream of small RGBA frames for a source on or off; they arrive as previewFrame.
    void setPreview(const QString &key, bool on, int height = 360);

    double now() const; // seconds on the recorder's clock

signals:
    void previewFrame(const QString &key, const QByteArray &rgba, int width, int height);
    void sourceFailed(const QString &key, const QString &message);

public:
    struct Private;

private:
    std::unique_ptr<Private> d;
};
