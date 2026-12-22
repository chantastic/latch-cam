#pragma once
// A 24-bit Broadcast WAV that is a valid file at every moment: its header is rewritten once a second, so a crash or a
// power cut loses at most the last second. Files past 4 GB become RF64, which is what the reserved chunk is for.
#include <QFile>
#include <QString>
#include <cstdint>

class WavWriter {
public:
    // `timeReference` is the start time in samples since midnight: the Broadcast WAV form of the take's timecode.
    bool open(const QString &path, int channels, int rate, quint64 timeReference, const QString &description, QString *error);
    // Interleaved floats in -1…1.
    bool write(const float *interleaved, int frames);
    void patchHeader();
    void close();
    bool isOpen() const { return m_file.isOpen(); }
    quint64 frames() const { return m_frames; }
    QString error() const { return m_error; }

    // Makes a file whose header was never finished playable again. Returns the number of frames it holds, or -1.
    static qint64 repair(const QString &path, QString *error);

private:
    QFile m_file;
    int m_channels = 2;
    int m_rate = 48000;
    quint64 m_frames = 0;
    quint64 m_lastPatchFrames = 0;
    qint64 m_dataStart = 0;
    QString m_error;
};
