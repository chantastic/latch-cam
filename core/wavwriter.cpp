#include "wavwriter.h"

#include <QDate>
#include <QDateTime>
#include <QtEndian>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace {
constexpr int kBextSize = 602;
// RIFF(12) + JUNK(8+28) + bext(8+602) + fmt(8+16) + data(8)
constexpr qint64 kJunkAt = 12;
constexpr qint64 kDataHeaderAt = 12 + 36 + 8 + kBextSize + 24;
constexpr qint64 kDataStart = kDataHeaderAt + 8;

void put32(QByteArray &b, int at, quint32 v) { qToLittleEndian(v, b.data() + at); }
void put16(QByteArray &b, int at, quint16 v) { qToLittleEndian(v, b.data() + at); }
void put64(QByteArray &b, int at, quint64 v) { qToLittleEndian(v, b.data() + at); }
}

bool WavWriter::open(const QString &path, int channels, int rate, quint64 timeReference, const QString &description, QString *error)
{
    m_channels = channels;
    m_rate = rate;
    m_frames = 0;
    m_lastPatchFrames = 0;
    m_file.setFileName(path);
    if (!m_file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (error)
            *error = m_file.errorString();
        return false;
    }
    QByteArray h(int(kDataStart), '\0');
    std::memcpy(h.data(), "RIFF", 4);
    std::memcpy(h.data() + 8, "WAVE", 4);
    std::memcpy(h.data() + kJunkAt, "JUNK", 4);
    put32(h, kJunkAt + 4, 28);

    const int bext = int(kJunkAt) + 36;
    std::memcpy(h.data() + bext, "bext", 4);
    put32(h, bext + 4, kBextSize);
    const QByteArray desc = description.toUtf8().left(255);
    std::memcpy(h.data() + bext + 8, desc.constData(), size_t(desc.size()));
    std::memcpy(h.data() + bext + 8 + 256, "Latch Cam", 9); // originator
    const QDateTime now = QDateTime::currentDateTime();
    std::memcpy(h.data() + bext + 8 + 256 + 32 + 32, now.toString("yyyy-MM-dd").toLatin1().constData(), 10);
    std::memcpy(h.data() + bext + 8 + 256 + 32 + 32 + 10, now.toString("HH:mm:ss").toLatin1().constData(), 8);
    put64(h, bext + 8 + 256 + 32 + 32 + 10 + 8, timeReference);
    put16(h, bext + 8 + 256 + 32 + 32 + 10 + 8 + 8, 1); // version

    const int fmt = bext + 8 + kBextSize;
    std::memcpy(h.data() + fmt, "fmt ", 4);
    put32(h, fmt + 4, 16);
    put16(h, fmt + 8, 1); // PCM
    put16(h, fmt + 10, quint16(channels));
    put32(h, fmt + 12, quint32(rate));
    put32(h, fmt + 16, quint32(rate * channels * 3));
    put16(h, fmt + 20, quint16(channels * 3));
    put16(h, fmt + 22, 24);
    std::memcpy(h.data() + kDataHeaderAt, "data", 4);
    m_file.write(h);
    m_dataStart = kDataStart;
    patchHeader();
    return true;
}

bool WavWriter::write(const float *in, int frames)
{
    if (!m_file.isOpen() || frames <= 0)
        return false;
    std::vector<unsigned char> bytes(size_t(frames) * m_channels * 3);
    unsigned char *o = bytes.data();
    for (int i = 0; i < frames * m_channels; ++i) {
        const double clamped = std::clamp(double(in[i]), -1.0, 1.0);
        const qint32 v = qint32(std::lround(clamped * 8388607.0));
        *o++ = static_cast<unsigned char>(v & 0xff);
        *o++ = static_cast<unsigned char>((v >> 8) & 0xff);
        *o++ = static_cast<unsigned char>((v >> 16) & 0xff);
    }
    if (m_file.write(reinterpret_cast<const char *>(bytes.data()), qint64(bytes.size())) != qint64(bytes.size())) {
        m_error = m_file.errorString();
        return false;
    }
    m_frames += quint64(frames);
    if (m_frames - m_lastPatchFrames >= quint64(m_rate))
        patchHeader();
    return true;
}

void WavWriter::patchHeader()
{
    if (!m_file.isOpen())
        return;
    m_lastPatchFrames = m_frames;
    const quint64 dataBytes = m_frames * quint64(m_channels) * 3;
    const quint64 riffBytes = quint64(m_dataStart) - 8 + dataBytes;
    const qint64 end = m_file.pos();
    QByteArray four(4, '\0');
    if (riffBytes > 0xFFFFFFFFull) {
        // Too big for a 32-bit size: turn the reserved chunk into ds64, and the file into RF64.
        QByteArray ds(36, '\0');
        std::memcpy(ds.data(), "ds64", 4);
        put32(ds, 4, 28);
        put64(ds, 8, riffBytes);
        put64(ds, 16, dataBytes);
        put64(ds, 24, m_frames);
        m_file.seek(0);
        m_file.write("RF64", 4);
        put32(four, 0, 0xFFFFFFFFu);
        m_file.write(four);
        m_file.seek(kJunkAt);
        m_file.write(ds);
        m_file.seek(kDataHeaderAt + 4);
        m_file.write(four);
    } else {
        put32(four, 0, quint32(riffBytes));
        m_file.seek(4);
        m_file.write(four);
        put32(four, 0, quint32(dataBytes));
        m_file.seek(kDataHeaderAt + 4);
        m_file.write(four);
    }
    m_file.seek(end);
    m_file.flush();
}

void WavWriter::close()
{
    if (!m_file.isOpen())
        return;
    patchHeader();
    m_file.close();
}

qint64 WavWriter::repair(const QString &path, QString *error)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadWrite)) {
        if (error)
            *error = f.errorString();
        return -1;
    }
    const QByteArray head = f.read(kDataStart);
    if (head.size() < kDataStart || std::memcmp(head.constData() + kDataHeaderAt, "data", 4) != 0) {
        if (error)
            *error = QStringLiteral("not a Latch Cam WAV");
        return -1;
    }
    const int fmt = int(kJunkAt) + 36 + 8 + kBextSize;
    const int channels = qFromLittleEndian<quint16>(head.constData() + fmt + 10);
    if (channels < 1) {
        if (error)
            *error = QStringLiteral("damaged header");
        return -1;
    }
    const qint64 block = channels * 3;
    const qint64 dataBytes = ((f.size() - kDataStart) / block) * block;
    if (f.size() != kDataStart + dataBytes)
        f.resize(kDataStart + dataBytes); // a sample that was half written
    if (quint64(kDataStart - 8 + dataBytes) <= 0xFFFFFFFFull) {
        QByteArray four(4, '\0');
        put32(four, 0, quint32(kDataStart - 8 + dataBytes));
        f.seek(4);
        f.write(four);
        put32(four, 0, quint32(dataBytes));
        f.seek(kDataHeaderAt + 4);
        f.write(four);
    }
    f.close();
    return dataBytes / block;
}
