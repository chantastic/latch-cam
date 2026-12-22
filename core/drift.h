#pragma once
// Puts one audio device onto the recorder's clock.
//
// Every sound card counts samples with its own crystal, so "48 kHz" from a USB mic is 48 000 samples per second of
// *its* time, not of the computer's. Left alone, an hour of audio ends up a few hundred milliseconds away from the
// picture. The corrector watches when each chunk of samples arrives, works out how fast the device really runs, and
// resamples by that tiny ratio, so output sample n is the sound at exactly origin + n / 48000 on the recorder's clock.
#include <cstdint>
#include <deque>
#include <vector>

class DriftCorrector {
public:
    static constexpr int kRate = 48000;

    explicit DriftCorrector(int channels);

    // Interleaved float samples as they arrive, and the recorder-clock time (seconds) at which they arrived.
    void push(const float *interleaved, int frames, double arrivalSeconds);

    // Start producing output: sample 0 is the sound at `originSeconds`. Output stops after `setEnd`.
    void setOrigin(double originSeconds);
    void setEnd(double endSeconds);
    void clearOrigin();

    // Takes whatever output is ready, appended to `out` (interleaved). Returns the number of frames added.
    int pull(std::vector<float> &out);

    // True once every frame up to the end has been produced.
    bool finished() const { return m_active && m_endFrame >= 0 && m_outFrames >= m_endFrame; }
    int64_t framesWritten() const { return m_outFrames; }
    int channels() const { return m_channels; }

    // How fast the device runs against the recorder's clock, in parts per million. 0 until it has been measured.
    double ppm() const { return (m_rate / kRate - 1.0) * 1e6; }
    // Frames the device should have delivered by now but hasn't (a dropout), since the origin.
    int64_t missingFrames() const { return m_missing; }
    float takePeak();

private:
    void estimate(double arrivalSeconds);
    float sample(int channel, double position) const;
    double target(int64_t outFrame) const;

    int m_channels;
    // Input history. m_base is the device sample index of m_buf[0].
    std::deque<float> m_buf;
    int64_t m_base = 0;
    int64_t m_inFrames = 0;

    // The device's sample position at clock time t is m_offset + m_rate * (t - m_t0).
    double m_t0 = 0;
    bool m_haveT0 = false;
    double m_rate = kRate;
    double m_offset = 0;
    bool m_haveOffset = false;
    // The best (least delayed) arrival of the current window, and of each earlier one, for the rate fit.
    double m_winStart = 0;
    double m_winBest = -1e300;
    double m_winBestT = 0;
    struct Point { double t, n; };
    std::deque<Point> m_points;

    bool m_active = false;
    double m_origin = 0;
    int64_t m_endFrame = -1;
    int64_t m_outFrames = 0;
    double m_read = 0; // device sample position of the next output frame
    bool m_readSet = false;
    int64_t m_missing = 0;
    float m_peak = 0;
};
