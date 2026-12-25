#pragma once

#include "Analysis.h"

#include <atomic>

/** Measures the average spectrum of the signal that enters the cab while the guitar is being played.
    push() belongs to the audio thread, everything else to the message thread. */
class InputListener
{
public:
    static constexpr double secondsNeeded = 10.0;

    void start()
    {
        frames.clear();
        waiting.clear();
        waitingRaw.clear();
        fifo.finishedRead (fifo.getNumReady());
        measuredRate = 0;
        listening = true;
    }

    void stop() { listening = false; }
    bool isListening() const { return listening; }
    double getSecondsHeard() const { return secondsHeard(); }

    /** `raw` is the guitar as it comes in: a noisy amp must not count as playing. */
    void push (const float* signal, const float* raw, int numSamples, double sampleRate)
    {
        if (! listening)
            return;
        rate = sampleRate;
        const auto scope = fifo.write (numSamples);
        auto copy = [&] (int from, int start, int size)
        {
            std::copy_n (signal + from, size, signalBuffer.begin() + start);
            std::copy_n (raw + from, size, rawBuffer.begin() + start);
        };
        copy (0, scope.startIndex1, scope.blockSize1);
        copy (scope.blockSize1, scope.startIndex2, scope.blockSize2);
    }

    /** Call regularly. Returns true once, when enough has been heard. */
    bool poll()
    {
        if (! listening)
            return false;
        if (const double now = rate; now != measuredRate) // also discards a change of sample rate half way
        {
            frames.clear();
            waiting.clear();
            waitingRaw.clear();
            measuredRate = now;
        }
        {
            const auto scope = fifo.read (fifo.getNumReady());
            auto take = [&] (int start, int size)
            {
                waiting.insert (waiting.end(), signalBuffer.begin() + start, signalBuffer.begin() + start + size);
                waitingRaw.insert (waitingRaw.end(), rawBuffer.begin() + start, rawBuffer.begin() + start + size);
            };
            take (scope.startIndex1, scope.blockSize1);
            take (scope.startIndex2, scope.blockSize2);
        }
        if (measuredRate <= 0)
            return false;

        const auto size = (size_t) tonematch::getFrameSize (measuredRate), hop = size / 2;
        size_t pos = 0;
        for (; pos + size <= waiting.size(); pos += hop)
        {
            const double raw = power (waitingRaw.data() + pos, size);
            if (raw > 1.0e-5) // -50 dB: below that nobody is playing
                frames.push_back ({ raw, tonematch::measureFrame (waiting.data() + pos, (int) size, measuredRate) });
        }
        waiting.erase (waiting.begin(), waiting.begin() + (std::ptrdiff_t) pos);
        waitingRaw.erase (waitingRaw.begin(), waitingRaw.begin() + (std::ptrdiff_t) pos);

        if (secondsHeard() < secondsNeeded)
            return false;
        listening = false;
        return true;
    }

    Eigen::VectorXf getSpectrum() const
    {
        Eigen::VectorXd sum = Eigen::VectorXd::Zero (tonematch::numBands);
        for (const auto& f : frames)
            sum += f.bands;
        return (sum / juce::jmax (1.0, (double) frames.size())).cast<float>();
    }

private:
    struct Frame
    {
        double level;
        Eigen::VectorXd bands;
    };

    static double power (const float* x, size_t n)
    {
        double sum = 0;
        for (size_t i = 0; i < n; ++i)
            sum += juce::square ((double) x[i]);
        return sum / (double) n;
    }

    double secondsHeard() const
    {
        return measuredRate > 0 ? (double) frames.size() * tonematch::getFrameSize (measuredRate) / 2 / measuredRate : 0.0;
    }

    static constexpr int capacity = 1 << 19;
    juce::AbstractFifo fifo { capacity };
    std::vector<float> signalBuffer = std::vector<float> (capacity), rawBuffer = std::vector<float> (capacity);
    std::atomic<bool> listening { false };
    std::atomic<double> rate { 0 };

    double measuredRate = 0;
    std::vector<float> waiting, waitingRaw;
    std::vector<Frame> frames;
};
