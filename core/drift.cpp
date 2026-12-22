#include "drift.h"

#include <algorithm>
#include <cmath>

namespace {
// A windowed-sinc interpolator: 16 taps, 512 phases. The ratio is within a few hundred ppm of 1, so the kernel never
// has to be stretched to stop aliasing.
constexpr int kHalf = 8;
constexpr int kPhases = 512;
constexpr double kWindowSeconds = 1.0;  // one timing point per window
constexpr int kMaxPoints = 240;         // the rate is fitted over the last four minutes
constexpr int kMinPoints = 15;          // and not trusted before 15 seconds
constexpr double kHistorySeconds = 3.0; // input kept while no take is running

struct Table {
    float tap[kPhases + 1][2 * kHalf];
    Table()
    {
        for (int p = 0; p <= kPhases; ++p) {
            const double frac = double(p) / kPhases;
            double sum = 0;
            double row[2 * kHalf];
            for (int i = 0; i < 2 * kHalf; ++i) {
                const double x = (i - kHalf + 1) - frac;
                const double sinc = std::abs(x) < 1e-9 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
                // Blackman-Harris window over the kernel's width.
                const double w = (x + kHalf) / (2.0 * kHalf);
                const double win = (w <= 0 || w >= 1) ? 0
                    : 0.35875 - 0.48829 * std::cos(2 * M_PI * w) + 0.14128 * std::cos(4 * M_PI * w) - 0.01168 * std::cos(6 * M_PI * w);
                row[i] = sinc * win;
                sum += row[i];
            }
            for (int i = 0; i < 2 * kHalf; ++i)
                tap[p][i] = float(row[i] / sum);
        }
    }
};
const Table &table()
{
    static const Table t;
    return t;
}
}

DriftCorrector::DriftCorrector(int channels) : m_channels(std::max(1, channels)) { table(); }

void DriftCorrector::push(const float *in, int frames, double arrival)
{
    if (frames <= 0)
        return;
    for (int i = 0; i < frames * m_channels; ++i)
        m_peak = std::max(m_peak, std::abs(in[i]));
    m_buf.insert(m_buf.end(), in, in + size_t(frames) * m_channels);
    m_inFrames += frames;
    estimate(arrival);

    // Drop input nothing will read again.
    int64_t keepFrom = m_inFrames - int64_t(kHistorySeconds * kRate);
    if (m_active && m_readSet)
        keepFrom = std::min(keepFrom, int64_t(m_read) - 4 * kHalf);
    if (keepFrom > m_base) {
        const int64_t drop = std::min<int64_t>(keepFrom - m_base, int64_t(m_buf.size() / m_channels));
        m_buf.erase(m_buf.begin(), m_buf.begin() + drop * m_channels);
        m_base += drop;
    }
}

// Each arrival says "by clock time t the device had delivered n samples". Chunks arrive late by a varying amount, never
// early, so the least delayed arrival of each window is the trustworthy one; a line through those gives the device's
// true rate, and the line's height gives where the device is now.
void DriftCorrector::estimate(double arrival)
{
    if (!m_haveT0) {
        m_haveT0 = true;
        m_t0 = arrival;
        m_winStart = arrival;
    }
    const double t = arrival - m_t0;
    const double ahead = double(m_inFrames) - m_rate * t; // larger means less delayed
    if (ahead > m_winBest) {
        m_winBest = ahead;
        m_winBestT = t;
    }
    if (!m_haveOffset) {
        // Until the first window closes, follow the best arrival so far.
        m_offset = m_winBest;
        m_haveOffset = true;
    }
    if (arrival - m_winStart < kWindowSeconds)
        return;

    m_points.push_back({m_winBestT, m_winBest + m_rate * m_winBestT});
    if (int(m_points.size()) > kMaxPoints)
        m_points.pop_front();
    m_winStart = arrival;
    m_winBest = -1e300;

    double rate = m_rate;
    if (int(m_points.size()) >= kMinPoints) {
        double st = 0, sn = 0;
        for (const Point &p : m_points) {
            st += p.t;
            sn += p.n;
        }
        const double mt = st / m_points.size(), mn = sn / m_points.size();
        double num = 0, den = 0;
        for (const Point &p : m_points) {
            num += (p.t - mt) * (p.n - mn);
            den += (p.t - mt) * (p.t - mt);
        }
        if (den > 0) {
            const double fit = num / den;
            // No real device is more than 0.1 % off; a fit outside that is a glitch, not a measurement.
            if (std::abs(fit / kRate - 1.0) < 1e-3)
                rate = fit;
        }
    }
    // The line passes through the least delayed of the recent points.
    double offset = -1e300;
    const size_t from = m_points.size() > 20 ? m_points.size() - 20 : 0;
    for (size_t i = from; i < m_points.size(); ++i)
        offset = std::max(offset, m_points[i].n - rate * m_points[i].t);
    m_rate = rate;
    m_offset = offset;
}

double DriftCorrector::target(int64_t outFrame) const
{
    const double t = m_origin + double(outFrame) / kRate - m_t0;
    return m_offset + m_rate * t;
}

void DriftCorrector::setOrigin(double origin)
{
    m_active = true;
    m_origin = origin;
    m_endFrame = -1;
    m_outFrames = 0;
    m_missing = 0;
    m_readSet = false;
}

void DriftCorrector::setEnd(double end)
{
    m_endFrame = std::max<int64_t>(0, int64_t(std::llround((end - m_origin) * kRate)));
}

void DriftCorrector::clearOrigin()
{
    m_active = false;
    m_readSet = false;
    m_endFrame = -1;
}

float DriftCorrector::sample(int ch, double pos) const
{
    const int64_t whole = int64_t(std::floor(pos));
    const double frac = pos - double(whole);
    const double scaled = frac * kPhases;
    const int p = int(scaled);
    const float mix = float(scaled - p);
    const float *a = table().tap[p];
    const float *b = table().tap[p + 1];
    const int64_t first = whole - kHalf + 1 - m_base;
    const int64_t have = int64_t(m_buf.size() / m_channels);
    float acc = 0;
    for (int i = 0; i < 2 * kHalf; ++i) {
        const int64_t idx = first + i;
        if (idx < 0 || idx >= have)
            continue; // silence before the device started
        acc += m_buf[size_t(idx) * m_channels + ch] * (a[i] + (b[i] - a[i]) * mix);
    }
    return acc;
}

int DriftCorrector::pull(std::vector<float> &out)
{
    if (!m_active || !m_haveOffset)
        return 0;
    if (!m_readSet) {
        m_read = target(0);
        m_readSet = true;
    }
    int made = 0;
    while (m_endFrame < 0 || m_outFrames < m_endFrame) {
        // Follow the measured line: step at the device's rate, and close a fifty-thousandth of any gap each sample,
        // so a corrected estimate is reached smoothly rather than with a jump.
        const double want = target(m_outFrames);
        double gap = want - m_read;
        if (std::abs(gap) > 0.25 * kRate) { // a quarter second out: the device stalled or the clock jumped
            if (gap > 0)
                m_missing += int64_t(gap);
            m_read = want;
            gap = 0;
        }
        if (m_read + kHalf + 1 > double(m_inFrames))
            break; // the samples around this position haven't arrived yet
        if (m_read < double(m_base) - 2 * kRate) {
            m_read = want;
        }
        for (int c = 0; c < m_channels; ++c)
            out.push_back(sample(c, m_read));
        m_read += m_rate / kRate + gap * 2e-5;
        ++m_outFrames;
        ++made;
    }
    return made;
}

float DriftCorrector::takePeak()
{
    const float p = m_peak;
    m_peak = 0;
    return p;
}
