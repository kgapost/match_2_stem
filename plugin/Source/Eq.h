#pragma once

// The five-band EQ: one definition used by the matching, the graph and the sound.

#include <juce_audio_basics/juce_audio_basics.h>

#include <array>
#include <cmath>
#include <complex>

namespace tonematch
{
enum EqBand { highpass, lowShelf, bell, highShelf, lowpass, numEqBands };

struct Biquad
{
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;

    double process (double x)
    {
        const double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    void setCoefficients (const Biquad& other)
    {
        b0 = other.b0;
        b1 = other.b1;
        b2 = other.b2;
        a1 = other.a1;
        a2 = other.a2;
    }

    double getDecibels (double hz, double rate) const
    {
        const std::complex<double> z = std::polar (1.0, -juce::MathConstants<double>::twoPi * hz / rate);
        return 20 * std::log10 (std::abs ((b0 + b1 * z + b2 * z * z) / (1.0 + a1 * z + a2 * z * z)) + 1e-12);
    }
};

/** Standard (RBJ cookbook) filters. Cuts are 12 dB per octave; the bell has a Q of 1 unless told otherwise. */
inline Biquad designEq (EqBand band, double hz, double gainDb, double rate, double bellQ = 1.0)
{
    const double A = std::pow (10.0, gainDb / 40), q = band == bell ? bellQ : 0.7071;
    const double w0 = juce::MathConstants<double>::twoPi * juce::jlimit (5.0, rate * 0.49, hz) / rate;
    const double cs = std::cos (w0), alpha = std::sin (w0) / (2 * q);
    double b[3], a[3] = { 1 + alpha, -2 * cs, 1 - alpha };
    if (band == highpass || band == lowpass)
    {
        const double s = band == highpass ? 1 : -1;
        b[0] = b[2] = (1 + s * cs) / 2;
        b[1] = -s * (1 + s * cs);
    }
    else if (band == bell)
    {
        b[0] = 1 + alpha * A;  b[1] = -2 * cs;  b[2] = 1 - alpha * A;
        a[0] = 1 + alpha / A;  a[2] = 1 - alpha / A;
    }
    else
    {
        const double s = band == lowShelf ? 1 : -1, r = 2 * std::sqrt (A) * alpha;
        b[0] = A * ((A + 1) - s * (A - 1) * cs + r);  b[1] = s * 2 * A * ((A - 1) - s * (A + 1) * cs);  b[2] = A * ((A + 1) - s * (A - 1) * cs - r);
        a[0] = (A + 1) + s * (A - 1) * cs + r;        a[1] = -s * 2 * ((A - 1) + s * (A + 1) * cs);     a[2] = (A + 1) + s * (A - 1) * cs - r;
    }
    Biquad f;
    f.b0 = b[0] / a[0];
    f.b1 = b[1] / a[0];
    f.b2 = b[2] / a[0];
    f.a1 = a[1] / a[0];
    f.a2 = a[2] / a[0];
    return f;
}

struct EqValues
{
    std::array<double, numEqBands> hz { 80, 200, 800, 4000, 10000 };
    std::array<double, numEqBands> gain {}; // in dB; not used by the two cuts
    double bellQ = 1.0;

    Biquad design (int band, double rate) const { return designEq ((EqBand) band, hz[(size_t) band], gain[(size_t) band], rate, bellQ); }
};

/** Plays an EqValues without clicks when anything changes. Leaves the sound untouched while off. */
class EqPlayer
{
public:
    void prepare (double newRate)
    {
        rate = newRate;
        for (auto& s : pitch)
            s.reset (rate, 0.05);
        for (auto& s : gain)
            s.reset (rate, 0.05);
        cuts.reset (rate, 0.05);
        width.reset (rate, 0.05);
        idle = true;
    }

    /** Call instead of process() while this channel is not used. */
    void rest() { idle = true; }

    void process (float* data, int numSamples, const EqValues& values, bool on, bool withCuts)
    {
        bool silent = true;
        for (size_t i = 0; i < numEqBands; ++i)
        {
            const auto target = on ? (float) values.gain[i] : 0.0f;
            gain[i].setTargetValue (target);
            pitch[i].setTargetValue ((float) std::log2 (values.hz[i]));
            silent = silent && target == 0.0f && ! gain[i].isSmoothing();
        }
        width.setTargetValue ((float) values.bellQ);
        cuts.setTargetValue (on && withCuts ? 1.0f : 0.0f);
        silent = silent && cuts.getTargetValue() == 0.0f && ! cuts.isSmoothing();
        if (silent)
        {
            idle = true;
            return;
        }
        if (idle)
        {
            idle = false;
            width.setCurrentAndTargetValue (width.getTargetValue());
            for (size_t i = 0; i < numEqBands; ++i)
            {
                pitch[i].setCurrentAndTargetValue (pitch[i].getTargetValue());
                filters[i] = {};
            }
        }

        for (int start = 0; start < numSamples; start += step)
        {
            const int n = juce::jmin (step, numSamples - start);
            const double q = width.skip (n);
            for (size_t i = 0; i < numEqBands; ++i)
                filters[i].setCoefficients (designEq ((EqBand) i, std::exp2 ((double) pitch[i].skip (n)), gain[i].skip (n), rate, q));
            for (int k = start; k < start + n; ++k)
            {
                double x = data[k];
                for (int band : { lowShelf, bell, highShelf })
                    x = filters[(size_t) band].process (x);
                const double cut = filters[lowpass].process (filters[highpass].process (x));
                data[k] = (float) (x + cuts.getNextValue() * (cut - x));
            }
        }
    }

private:
    static constexpr int step = 32;
    double rate = 48000;
    bool idle = true;
    std::array<Biquad, numEqBands> filters;
    std::array<juce::SmoothedValue<float>, numEqBands> pitch, gain;
    juce::SmoothedValue<float> cuts, width;
};
} // namespace tonematch
