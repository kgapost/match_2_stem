#pragma once

#include <juce_audio_basics/juce_audio_basics.h>

#include "NAM/get_dsp.h"

#include <cmath>
#include <vector>

/** One loaded NAM model, run at the sample rate it was trained at whatever the host uses. */
class NamPlayer
{
public:
    /** Throws std::exception when the file cannot be used. */
    explicit NamPlayer (const juce::File& file)
        : model (nam::get_dsp (std::filesystem::path (file.getFullPathName().toWideCharPointer())))
    {
        if (model == nullptr || model->NumInputChannels() != 1 || model->NumOutputChannels() < 1)
            throw std::runtime_error ("only models with a mono input are supported");
        modelRate = model->GetExpectedSampleRate() > 0 ? model->GetExpectedSampleRate() : 48000.0;
        if (model->HasLoudness()) // so that switching models does not jump in level
            level = (float) juce::jlimit (0.05, 20.0, std::pow (10.0, (-18.0 - model->GetLoudness()) / 20.0));
    }

    /** Not real-time safe. */
    void prepare (double hostRate, int maxBlock)
    {
        toModel = hostRate / modelRate;
        toHost = modelRate / hostRate;
        resampling = std::abs (hostRate - modelRate) > 0.5;
        blockSize = juce::jmax (1, maxBlock);
        modelBlock = resampling ? (int) std::ceil (blockSize * toHost) + 8 : blockSize;

        model->Reset (modelRate, modelBlock);
        outputs.assign ((size_t) model->NumOutputChannels(), std::vector<float> ((size_t) modelBlock, 0.0f));
        outputPointers.clear();
        for (auto& o : outputs)
            outputPointers.push_back (o.data());

        modelInput.assign ((size_t) modelBlock, 0.0f);
        down.reset();
        up.reset();
        waitingIn.assign ((size_t) (blockSize + modelBlock) * 4 + 64, 0.0f);
        waitingOut.assign ((size_t) (blockSize + modelBlock) * 4 + 64, 0.0f);
        numIn = 0;
        numOut = resampling ? headStart : 0; // silence that covers uneven block sizes
    }

    /** Delay added by sample-rate conversion, in host samples. */
    int getLatency() const
    {
        return resampling ? juce::roundToInt (down.getBaseLatency() + (up.getBaseLatency() + headStart) * toModel) : 0;
    }

    void process (float* data, int numSamples)
    {
        while (numSamples > 0)
        {
            const int n = juce::jmin (numSamples, blockSize);
            if (resampling)
                processResampled (data, n);
            else
                run (data, data, n);
            data += n;
            numSamples -= n;
        }
    }

private:
    void run (const float* in, float* out, int n)
    {
        std::copy_n (in, n, modelInput.data());
        float* inPointer = modelInput.data();
        model->process (&inPointer, outputPointers.data(), n);
        for (int i = 0; i < n; ++i)
            out[i] = outputs[0][(size_t) i] * level;
    }

    void processResampled (float* data, int n)
    {
        std::copy_n (data, n, waitingIn.data() + numIn);
        numIn += n;

        const int produce = juce::jlimit (0, modelBlock, (int) std::floor ((numIn - 2) / toModel));
        if (produce > 0)
        {
            const int used = down.process (toModel, waitingIn.data(), waitingOut.data() + numOut, produce);
            discard (waitingIn, numIn, used);
            run (waitingOut.data() + numOut, waitingOut.data() + numOut, produce);
            numOut += produce;
        }

        if (numOut >= (int) std::ceil (n * toHost) + 2)
            discard (waitingOut, numOut, up.process (toHost, waitingOut.data(), data, n));
        else
            std::fill_n (data, n, 0.0f);
    }

    static void discard (std::vector<float>& buffer, int& count, int used)
    {
        used = juce::jmin (used, count);
        std::copy (buffer.begin() + used, buffer.begin() + count, buffer.begin());
        count -= used;
    }

    static constexpr int headStart = 8;

    std::unique_ptr<nam::DSP> model;
    double modelRate = 48000, toModel = 1, toHost = 1;
    float level = 1.0f;
    bool resampling = false;
    int blockSize = 0, modelBlock = 0, numIn = 0, numOut = 0;
    std::vector<std::vector<float>> outputs;
    std::vector<float*> outputPointers;
    std::vector<float> modelInput, waitingIn, waitingOut;
    juce::Interpolators::WindowedSinc down, up;
};
