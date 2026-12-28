#pragma once

// The five-band EQ: one definition used by the matching, the graph and the sound.

#include <juce_audio_basics/juce_audio_basics.h>

#include <array>
#include <cmath>
#include <complex>
#include <limits>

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

    bool hasSameCoefficients (const Biquad& o) const { return b0 == o.b0 && b1 == o.b1 && b2 == o.b2 && a1 == o.a1 && a2 == o.a2; }

    double getDecibels (double hz, double rate) const
    {
        const std::complex<double> z = std::polar (1.0, -juce::MathConstants<double>::twoPi * hz / rate);
        return 20 * std::log10 (std::abs ((b0 + b1 * z + b2 * z * z) / (1.0 + a1 * z + a2 * z * z)) + 1e-12);
    }
};

/** The ideal analog filter: what the EQ should sound like at any sample rate.
    Cuts are 12 dB per octave; the bell has a Q of 1 unless told otherwise. */
inline std::complex<double> idealResponse (EqBand band, double centreHz, double gainDb, double q, double hz)
{
    const double A = std::pow (10.0, gainDb / 40), r = std::sqrt (A) / q;
    const std::complex<double> s (0, hz / centreHz), s2 = s * s;
    switch (band)
    {
        case highpass:  return s2 / (s2 + s / q + 1.0);
        case lowpass:   return 1.0 / (s2 + s / q + 1.0);
        case bell:      return (s2 + s * (A / q) + 1.0) / (s2 + s / (A * q) + 1.0);
        case lowShelf:  return A * (s2 + r * s + A) / (A * s2 + r * s + 1.0);
        case highShelf: return A * (A * s2 + r * s + 1.0) / (s2 + r * s + A);
        default:        return 1.0;
    }
}

inline double getQ (EqBand band, double bellQ) { return band == bell ? bellQ : 0.7071; }

inline double idealDecibels (EqBand band, double centreHz, double gainDb, double hz, double bellQ = 1.0)
{
    return 20 * std::log10 (std::abs (idealResponse (band, centreHz, gainDb, getQ (band, bellQ), hz)) + 1e-12);
}

/** Digital version of the ideal filter that does not bend out of shape towards half the sample rate, as the
    usual (bilinear) designs do. The poles are the analog ones. The zeros make the level exact at 0 Hz and at two
    more frequencies, chosen for the smallest error up to 20 kHz (after M. Vicanek, "Matched second order digital
    filters"). Not for the audio thread. */
inline Biquad designEq (EqBand band, double hz, double gainDb, double rate, double bellQ = 1.0)
{
    Biquad f;
    if (band != highpass && band != lowpass && std::abs (gainDb) < 1e-6)
        return f; // exactly transparent

    constexpr double pi = juce::MathConstants<double>::pi;
    hz = juce::jlimit (5.0, rate * 0.49, hz);
    const double A = std::pow (10.0, gainDb / 40), q = getQ (band, bellQ), w = 2 * pi * hz / rate;
    const double pole = juce::jmin (3.1, band == lowShelf ? w / std::sqrt (A) : band == highShelf ? w * std::sqrt (A) : w);
    const double damping = band == bell ? 1 / (2 * A * q) : 1 / (2 * q), radius = std::exp (-damping * pole);
    f.a1 = -2 * radius * (damping <= 1 ? std::cos (pole * std::sqrt (1 - damping * damping)) : std::cosh (pole * std::sqrt (damping * damping - 1)));
    f.a2 = radius * radius;

    // |numerator|^2 = B0 c + B1 s + B2 4 c s   with c = cos^2 (w/2), s = sin^2 (w/2); the same for the denominator
    const double A0 = juce::square (1 + f.a1 + f.a2), A1 = juce::square (1 - f.a1 + f.a2), A2 = -4 * f.a2;
    auto wanted = [&] (double x)
    {
        const double s = juce::square (std::sin (x / 2)), c = 1 - s;
        return std::norm (idealResponse (band, hz, gainDb, q, x * rate / (2 * pi))) * (A0 * c + A1 * s + A2 * 4 * c * s);
    };

    if (band == highpass) // both zeros stay at 0 Hz
    {
        const double x = juce::jmin (w, 2.6);
        f.b0 = f.b2 = std::sqrt (wanted (x)) / (4 * juce::square (std::sin (x / 2)));
        f.b1 = -2 * f.b0;
        return f;
    }

    const double top = juce::jmin (pi, 2 * pi * 20000 / rate), B0 = wanted (0);
    constexpr int numChecks = 40;
    std::array<double, numChecks> ideal;
    auto checkAt = [&] (int i) { return (0.02 + 0.98 * i / (numChecks - 1)) * top * rate / (2 * pi); };
    for (int i = 0; i < numChecks; ++i)
        ideal[(size_t) i] = 20 * std::log10 (std::abs (idealResponse (band, hz, gainDb, q, checkAt (i))) + 1e-12);

    double smallest = std::numeric_limits<double>::max();
    Biquad best = f;
    for (double x3 : { pi, top, 0.95 * top, 0.9 * top, 0.85 * top, 0.8 * top })
        for (double x2 : { juce::jmin (w, 0.75 * top), 0.35 * top, 0.5 * top, 0.65 * top })
        {
            const double s2 = juce::square (std::sin (x2 / 2)), s3 = juce::square (std::sin (x3 / 2)), c2 = 1 - s2, c3 = 1 - s3;
            const double y2 = wanted (x2) - B0 * c2, y3 = wanted (x3) - B0 * c3;
            const double determinant = s2 * 4 * c3 * s3 - s3 * 4 * c2 * s2;
            if (std::abs (determinant) < 1e-14)
                continue;
            const double B1 = (y2 * 4 * c3 * s3 - y3 * 4 * c2 * s2) / determinant, B2 = (s2 * y3 - s3 * y2) / determinant;
            if (B1 < 0)
                continue;
            const double sum = (std::sqrt (B0) + std::sqrt (B1)) / 2, root = sum * sum + B2;
            if (root < 0)
                continue;
            f.b0 = (sum + std::sqrt (root)) / 2;
            f.b1 = (std::sqrt (B0) - std::sqrt (B1)) / 2;
            f.b2 = -B2 / (4 * f.b0);

            double error = 0;
            for (int i = 0; i < numChecks; ++i) // what is more than 40 dB down does not count
                error = juce::jmax (error, std::abs (f.getDecibels (checkAt (i), rate) - ideal[(size_t) i]) * juce::jlimit (0.0, 1.0, (ideal[(size_t) i] + 40) / 20));
            if (error < smallest)
            {
                smallest = error;
                best = f;
            }
        }
    return best;
}

using EqFilters = std::array<Biquad, numEqBands>;

struct EqValues
{
    std::array<double, numEqBands> hz { 80, 200, 800, 4000, 10000 };
    std::array<double, numEqBands> gain {}; // in dB; not used by the two cuts
    double bellQ = 1.0;

    EqFilters designAll (double rate) const
    {
        EqFilters all;
        for (int band = 0; band < numEqBands; ++band)
            all[(size_t) band] = design (band, rate);
        return all;
    }

    Biquad design (int band, double rate) const { return designEq ((EqBand) band, hz[(size_t) band], gain[(size_t) band], rate, bellQ); }
};

/** Plays the EQ in double precision. Every change is a crossfade between two complete sets of filters, so nothing
    crackles while a control moves. Leaves the sound untouched while off. */
class EqPlayer
{
public:
    void prepare (double rate)
    {
        fadeLength = juce::jmax (1, (int) (rate * 0.06));
        rest();
    }

    /** Call instead of process() while this channel is not used. */
    void rest()
    {
        current = {};
        fadePosition = -1;
        fresh = true;
    }

    void process (float* data, int numSamples, const EqFilters& filters, bool on, bool withCuts)
    {
        for (int i = 0; i < numSamples; ++i)
        {
            if (fadePosition < 0)
            {
                if ((i == 0 || justFaded) && ! current.isSame (filters, on, withCuts))
                {
                    next.set (filters, on, withCuts);
                    if (fresh)
                        current = next;
                    else
                        fadePosition = 0;
                }
                fresh = justFaded = false;
                if (fadePosition < 0 && ! current.on)
                    return;
            }
            const double x = data[i];
            double y = current.process (x);
            if (fadePosition >= 0)
            {
                const double mix = 0.5 - 0.5 * std::cos (juce::MathConstants<double>::pi * ++fadePosition / fadeLength);
                y += mix * (next.process (x) - y);
                if (fadePosition >= fadeLength)
                {
                    current = next;
                    fadePosition = -1;
                    justFaded = true;
                }
            }
            data[i] = (float) y;
        }
    }

private:
    struct Bank
    {
        EqFilters filters;
        bool on = false, cuts = false;

        void set (const EqFilters& newFilters, bool shouldBeOn, bool withCuts)
        {
            filters = newFilters;
            on = shouldBeOn;
            cuts = withCuts;
        }

        bool isSame (const EqFilters& other, bool otherOn, bool otherCuts) const
        {
            if (on != otherOn || ! on)
                return on == otherOn;
            if (cuts != otherCuts)
                return false;
            for (size_t i = 0; i < numEqBands; ++i)
                if (! filters[i].hasSameCoefficients (other[i]))
                    return false;
            return true;
        }

        double process (double x)
        {
            if (! on)
                return x;
            for (int band : { lowShelf, bell, highShelf })
                x = filters[(size_t) band].process (x);
            return cuts ? filters[lowpass].process (filters[highpass].process (x)) : x;
        }
    };

    Bank current, next;
    int fadeLength = 1, fadePosition = -1;
    bool fresh = true, justFaded = false;
};
} // namespace tonematch
