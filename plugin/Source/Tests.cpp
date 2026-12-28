// Command-line access to the plugin's own code, for checking it without a DAW.
//   tone_match_tests match library.tmlib stem.wav [filter]            ranks, one line per result
//   tone_match_tests render in.wav out.wav rate block nam|- ir|-      plays a file through the plugin
//   tone_match_tests window library.tmlib stem.wav out.png [tonex|played.wav]    picture of the window after a match
//   tone_match_tests quality                                          sound quality of the EQ
#include "PluginEditor.h"

#include <iostream>

static void pumpMessages (int ms) { juce::MessageManager::getInstance()->runDispatchLoopUntil (ms); }

static int match (const juce::StringArray& a)
{
    tonematch::Settings s;
    s.top = 20;
    s.filter = a[3];
    const auto start = juce::Time::getMillisecondCounterHiRes();
    const auto r = ToneMatchProcessor::runMatch (nullptr, juce::File (a[1]), juce::File (a[2]), s, 0, 1);
    std::cerr << r.message << "  " << (int) (juce::Time::getMillisecondCounterHiRes() - start) << " ms\n";
    if (r.failed)
        return 1;
    auto print = [&] (const char* name, const tonematch::MatchList& list)
    {
        for (const auto& m : list.rows)
            std::cout << name << "\t" << juce::String (m.score, 4) << "\t" << m.twins << "\t" << juce::String (m.gains[0], 3) << "\t"
                      << juce::String (m.gains[1], 3) << "\t" << juce::String (m.gains[2], 3) << "\t"
                      << r.library->entries[(size_t) m.entry].path.toStdString() << "\n";
    };
    print ("cab", r.cabs);
    print ("amp", r.amps);
    print ("rig", r.rigs);
    return 0;
}

static int render (const juce::StringArray& a)
{
    juce::AudioFormatManager formats;
    formats.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (juce::File (a[1])));
    if (reader == nullptr)
        return 1;
    const double rate = a[3].getDoubleValue();
    const int block = a[4].getIntValue(), length = (int) reader->lengthInSamples;
    juce::AudioBuffer<float> audio (2, length);
    reader->read (&audio, 0, length, 0, true, true);

    ToneMatchProcessor p;
    p.setPlayConfigDetails (2, 2, rate, block);
    p.prepareToPlay (rate, block);
    for (auto error : { a[5] == "-" ? juce::String() : p.loadNam (juce::File (a[5])), a[6] == "-" ? juce::String() : p.loadIr (juce::File (a[6])) })
        if (error.isNotEmpty())
        {
            std::cerr << error << "\n";
            return 1;
        }

    juce::MidiBuffer midi;
    juce::AudioBuffer<float> warmUp (2, block);
    for (int i = 0; i < 50; ++i) // the cab is swapped in by a background thread
    {
        warmUp.clear();
        p.processBlock (warmUp, midi);
        juce::Thread::sleep (10);
    }

    const auto start = juce::Time::getMillisecondCounterHiRes();
    std::vector<double> times;
    for (int pos = 0; pos < length; pos += block)
    {
        const auto t = juce::Time::getMillisecondCounterHiRes();
        juce::AudioBuffer<float> part (audio.getArrayOfWritePointers(), 2, pos, juce::jmin (block, length - pos));
        p.processBlock (part, midi);
        times.push_back ((juce::Time::getMillisecondCounterHiRes() - t) / (block / rate * 1000) * 100);
    }
    const double took = juce::Time::getMillisecondCounterHiRes() - start;
    const auto over = std::count_if (times.begin(), times.end(), [] (double t) { return t > 100; });
    const auto slowest = (int) (std::max_element (times.begin(), times.end()) - times.begin());
    std::sort (times.begin(), times.end());
    std::cout << "latency " << p.getLatencySamples() << "  cpu " << juce::String (took / (length / rate * 1000) * 100, 1)
              << "%  block time: median " << juce::roundToInt (times[times.size() / 2]) << "%, 99.9% of blocks under "
              << juce::roundToInt (times[(size_t) ((double) (times.size() - 1) * 0.999)]) << "%, slowest " << juce::roundToInt (times.back())
              << "% (block " << slowest << "), " << over << " of " << times.size() << " too late\n";
    juce::File out (a[2]);
    out.deleteFile();
    juce::WavAudioFormat wav;
    std::unique_ptr<juce::OutputStream> stream = out.createOutputStream();
    if (stream == nullptr)
        return 1;
    auto writer = wav.createWriterFor (stream, juce::AudioFormatWriterOptions().withSampleRate (rate).withNumChannels (2).withBitsPerSample (32));
    return writer != nullptr && writer->writeFromAudioSampleBuffer (audio, 0, length) ? 0 : 1;
}

static int window (const juce::StringArray& a)
{
    ToneMatchProcessor p;
    p.setPlayConfigDetails (2, 2, 48000, 512);
    p.prepareToPlay (48000, 512);
    p.setLibraryFile (juce::File (a[1]));
    p.setStemFile (juce::File (a[2]));
    std::unique_ptr<juce::AudioProcessorEditor> editor (p.createEditor());
    p.startMatch();
    for (int i = 0; i < 600 && p.isMatching(); ++i)
        pumpMessages (50);
    pumpMessages (300);
    std::cout << p.getStatus() << "\nnam " << p.getNamFile().getFileName() << "\nir " << p.getIrFile().getFileName() << "\n";

    if (a.size() == 5 && a[4] != "tonex") // play a recording into the plugin and let it design the EQ
    {
        p.parameters.getParameter ("design")->setValueNotifyingHost (1.0f);
        pumpMessages (250);
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (juce::File (a[4])));
        juce::AudioBuffer<float> block (2, 512);
        juce::MidiBuffer midi;
        block.clear();
        for (int i = 0; i < 300; ++i) // three silent seconds must not count
            p.processBlock (block, midi);
        pumpMessages (250);
        std::cout << "after silence: " << juce::String (p.getSecondsHeard(), 1) << " s heard\n";
        for (juce::int64 pos = 0; p.isListening() && pos + 512 <= reader->lengthInSamples; pos += 512)
        {
            reader->read (&block, 0, 512, pos, true, true);
            p.processBlock (block, midi);
            if (pos % 48128 == 0)
                pumpMessages (110);
        }
        pumpMessages (300);
        std::cout << "still listening: " << (p.isListening() ? "yes" : "no") << ", frequencies";
        for (double hz : p.getEq().values.hz)
            std::cout << " " << hz;
        std::cout << "\n";
    }
    if (a.size() == 5 && a[4] == "tonex") // choose the best TONEX preset
        for (const auto& m : p.getResults().rigs.rows)
            if (p.getResults().library->entries[(size_t) m.entry].kind == tonematch::Entry::Kind::tonex)
            {
                p.useTonex (m.entry);
                pumpMessages (300);
                break;
            }

    // Saving and restoring must bring back the same amp and cab.
    juce::MemoryBlock state;
    p.getStateInformation (state);
    juce::File (a[3]).withFileExtension ("state").replaceWithData (state.getData(), state.getSize());
    ToneMatchProcessor q;
    q.prepareToPlay (48000, 512);
    q.setStateInformation (state.getData(), (int) state.getSize());
    std::cout << "restored " << (q.getNamFile() == p.getNamFile() && q.getIrFile() == p.getIrFile() && q.getStemFile() == p.getStemFile() ? "yes" : "NO") << "\n";

    // The sound of the EQ must follow the graph: same amp and cab, with and without it.
    std::cout << "eq " << (p.getEq().valid ? "valid" : "none") << " '" << p.getEq().title << "' gains";
    for (double g : p.getEq().values.gain)
        std::cout << " " << juce::String (g, 3);
    std::cout << "\n";
    if (p.getEq().valid)
        for (double rate : { 44100.0, 48000.0, 96000.0 })
            for (bool cuts : { false, true })
            {
                constexpr int order = 17, size = 1 << order;
                std::vector<float> spectra[2];
                for (int on = 0; on < 2; ++on)
                {
                    ToneMatchProcessor r;
                    r.setPlayConfigDetails (2, 2, rate, 512);
                    r.prepareToPlay (rate, 512);
                    r.setStateInformation (state.getData(), (int) state.getSize());
                    r.parameters.getParameter ("eq")->setValueNotifyingHost ((float) on);
                    r.parameters.getParameter ("cuts")->setValueNotifyingHost (cuts ? 1.0f : 0.0f);
                    juce::MidiBuffer midi;
                    juce::AudioBuffer<float> block (2, 512);
                    for (int i = 0; i < 60; ++i)
                    {
                        block.clear();
                        r.processBlock (block, midi);
                        juce::Thread::sleep (5);
                    }
                    juce::Random random (1);
                    std::vector<float> sound ((size_t) size * 2, 0.0f);
                    for (int pos = 0; pos < size; pos += 512)
                    {
                        for (int i = 0; i < 512; ++i)
                            for (int c = 0; c < 2; ++c)
                                block.setSample (c, i, c > 0 ? block.getSample (0, i) : pos + i < size / 2 ? random.nextFloat() * 0.2f - 0.1f : 0.0f);
                        r.processBlock (block, midi);
                        std::copy_n (block.getReadPointer (0), 512, sound.begin() + pos);
                    }
                    juce::dsp::FFT (order).performFrequencyOnlyForwardTransform (sound.data(), true);
                    spectra[on] = sound;
                }
                double worst = 0, at = 0;
                for (int i = 0; i < size / 2; ++i)
                {
                    const double hz = i * rate / size;
                    if (hz < 40 || hz > 15000)
                        continue;
                    double expected = 0;
                    for (int band = 0; band < tonematch::numEqBands; ++band)
                        if (cuts || (band != tonematch::highpass && band != tonematch::lowpass))
                            expected += q.getEq().values.design (band, rate).getDecibels (hz, rate);
                    const double heard = 20 * std::log10 (spectra[1][(size_t) i] / (double) spectra[0][(size_t) i]);
                    if (std::abs (heard - expected) > worst)
                    {
                        worst = std::abs (heard - expected);
                        at = hz;
                    }
                }
                std::cout << "eq at " << rate << " Hz" << (cuts ? " with cuts" : "") << ": largest difference between graph and sound " << juce::String (worst, 4)
                          << " dB (at " << (int) at << " Hz)\n";
            }

    juce::File out (a[3]);
    out.deleteFile();
    juce::FileOutputStream stream (out);
    juce::PNGImageFormat png;
    return png.writeImageToStream (editor->createComponentSnapshot (editor->getLocalBounds()), stream) ? 0 : 1;
}

/** Sound quality of the EQ by itself. */
static int quality()
{
    using namespace tonematch;
    std::cout << "largest difference to the ideal analog EQ, 20 Hz - 20 kHz, where that is above -30 dB\n";
    for (double rate : { 44100.0, 48000.0, 88200.0, 96000.0, 192000.0 })
    {
        std::cout << "  " << (int) rate << " Hz:";
        const char* names[] = { "highpass", "low shelf", "bell", "high shelf", "lowpass" };
        const std::vector<double> centres[] = { { 20, 80, 400, 2000 }, { 40, 80, 200, 320, 1000 }, { 100, 350, 800, 2800, 6000 },
                                                { 1000, 2000, 4000, 8000, 12000 }, { 1000, 3000, 5000, 7000, 10000, 13000, 16000, 20000 } };
        for (int band = 0; band < numEqBands; ++band)
            for (double limit : { 2.0, 12.0 })
            {
                double worst = 0;
                for (double hz : centres[band])
                    for (double gain : { -limit, limit })
                        for (double q : { 0.7, 1.0 })
                        {
                            const auto f = designEq ((EqBand) band, hz, gain, rate, q);
                            for (double x = 20; x < juce::jmin (20000.0, rate * 0.4999); x *= 1.01)
                                if (const double ideal = idealDecibels ((EqBand) band, hz, gain, x, q); ideal > -30)
                                    worst = juce::jmax (worst, std::abs (f.getDecibels (x, rate) - ideal));
                        }
                if (limit < 3 || (band != highpass && band != lowpass))
                    std::cout << "  " << names[band] << (band == highpass || band == lowpass ? "" : limit < 3 ? " 2dB" : " 12dB") << " " << juce::String (worst, 3);
            }
        std::cout << "\n";
    }

    // A pure tone: everything else that comes out is noise, distortion or crackle.
    auto stray = [] (bool moving, double rate)
    {
        constexpr int order = 15, size = 1 << order;
        EqValues v;
        v.gain = { 0, 2, -2, 2, 0 };
        EqPlayer player;
        player.prepare (rate);
        const double tone = std::round (200 * size / rate) * rate / size;
        std::vector<float> sound ((size_t) size * 2);
        std::vector<double> spectrum;
        double worst = -400;
        auto filters = v.designAll (rate);
        for (int start = -size; start < size * (moving ? 8 : 1); start += 64)
        {
            if (moving && start >= 0 && start % 512 == 0) // like dragging a slider, with the switches flicked as well
            {
                const double phase = start / rate * 6;
                v.gain[bell] = 2 * std::sin (phase);
                v.hz[bell] = 800 * std::exp2 (std::sin (phase * 0.7));
                filters = v.designAll (rate);
            }
            float block[64];
            for (int i = 0; i < 64; ++i)
                block[i] = (float) (0.5 * std::sin (juce::MathConstants<double>::twoPi * tone * (start + size + i) / rate));
            const bool flick = moving && (start / 16384) % 2 == 1;
            player.process (block, 64, filters, ! (moving && (start / 32768) % 4 == 3), ! flick);
            const int at = ((start % size) + size) % size;
            std::copy_n (block, 64, sound.begin() + at);
            if (start < 0 || at + 64 < size)
                continue;
            for (int i = 0; i < size; ++i) // Blackman-Harris window
            {
                const double x = juce::MathConstants<double>::twoPi * i / size;
                sound[(size_t) i] *= (float) (0.35875 - 0.48829 * std::cos (x) + 0.14128 * std::cos (2 * x) - 0.01168 * std::cos (3 * x));
            }
            std::fill (sound.begin() + size, sound.end(), 0.0f);
            juce::dsp::FFT (order).performFrequencyOnlyForwardTransform (sound.data(), true);
            double peak = 0, other = 0;
            for (int i = 0; i < size / 2; ++i)
                (i * rate / size > (moving ? 1000 : 300) ? other : peak) = juce::jmax (i * rate / size > (moving ? 1000 : 300) ? other : peak, (double) sound[(size_t) i]);
            worst = juce::jmax (worst, 20 * std::log10 (other / peak + 1e-20));
        }
        return worst;
    };
    for (double rate : { 44100.0, 96000.0 })
        std::cout << "  " << (int) rate << " Hz: strongest unwanted sound at rest " << (int) stray (false, rate) << " dB, while controls move and switches flick "
                  << (int) stray (true, rate) << " dB\n";

    EqValues v;
    v.gain = { 0, 2, -2, 2, 0 };
    const auto filters = v.designAll (48000);
    EqPlayer player;
    player.prepare (48000);
    std::vector<float> noise (48000 * 20);
    juce::Random random (1);
    for (auto& x : noise)
        x = random.nextFloat() - 0.5f;
    auto t = juce::Time::getMillisecondCounterHiRes();
    for (size_t i = 0; i < noise.size(); i += 64)
        player.process (noise.data() + i, 64, filters, true, true);
    std::cout << "  cpu " << juce::String ((juce::Time::getMillisecondCounterHiRes() - t) / 200, 2) << "% per channel; ";
    t = juce::Time::getMillisecondCounterHiRes();
    for (int i = 0; i < 100; ++i)
        v.designAll (44100.0 + i);
    std::cout << juce::String ((juce::Time::getMillisecondCounterHiRes() - t) / 100, 2) << " ms to design all filters\n";
    return 0;
}

int wmain (int argc, wchar_t** argv)
{
    juce::ScopedJuceInitialiser_GUI gui;
    juce::StringArray a;
    for (int i = 1; i < argc; ++i)
        a.add (juce::String (argv[i]));
    if (a.size() == 1 && a[0] == "quality") return quality();
    if (a.size() >= 3 && a[0] == "match")  return match (a);
    if (a.size() == 7 && a[0] == "render") return render (a);
    if ((a.size() == 4 || a.size() == 5) && a[0] == "window") return window (a);
    std::cerr << "usage: match | render | window | quality (see Tests.cpp)\n";
    return 2;
}
